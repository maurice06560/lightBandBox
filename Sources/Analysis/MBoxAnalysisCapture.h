#pragma once

#include "MBoxAnalysisTypes.h"
#include "../Audio/MBoxClickSynth.h"
#include "../Model/MBoxTypes.h"

#include <juce_core/juce_core.h>

#include <array>
#include <atomic>

//==============================================================================
// Audio capture for the analysis (spec §3, §7.5–7.7): the audio thread copies the samples of
// each capture point into a preallocated single-producer single-consumer ring buffer; the
// analysis worker reads them. Nothing here allocates, locks or waits on the audio thread.
//==============================================================================

// The metadata of one captured block
struct MBoxCaptureBlock
{
    std::int64_t m_songSample { 0 };           // song frame of the first sample (latency compensated)
    std::uint64_t m_absoluteSample { 0 };      // the engine's frame counter when rendered
    std::uint32_t m_transportGeneration { 0 }; // changes on every jump of the playhead
    int m_numFrames { 0 };
    int m_bank { 0 }, m_slot { 0 };            // the bank slot playing (physical taps), 0: none
    bool m_discontinuity { false };            // samples were lost just before this block
};

//==============================================================================
// A bounded SPSC ring of captured blocks: one audio-thread producer, one worker consumer.
// A push that doesn't fit is dropped whole (never overwriting unread data) and counted; the
// next block that fits carries m_discontinuity, so missing samples are never taken for silence.
//==============================================================================
class MBoxCaptureBuffer
{
public:
    static constexpr int maxBlockFrames = 256;   // the renderer's largest chunk

    MBoxCaptureBuffer() = default;

    // Message thread, before capturing: room for capacityFrames frames of numChannels
    void prepare (int numChannels, int capacityFrames);

    // Audio thread. channels[ch] + offset holds numFrames samples (numFrames <= maxBlockFrames).
    bool tryPush (const float* const* channels, int offset, int numFrames, const MBoxCaptureBlock& block) noexcept;

    // Worker thread. Pops the oldest block into destination (numChannels arrays of at least
    // maxBlockFrames). False when empty.
    bool tryPop (MBoxCaptureBlock& block, float* const* destination) noexcept;

    int getNumChannels() const noexcept       { return m_numChannels; }
    int getCapacity() const noexcept          { return m_capacity; }
    int getAvailableFrames() const noexcept   { return m_pcm.getNumReady(); }
    std::uint64_t getDroppedBlocks() const noexcept   { return m_droppedBlocks.load (std::memory_order_relaxed); }
    std::uint64_t getDroppedSamples() const noexcept  { return m_droppedSamples.load (std::memory_order_relaxed); }

private:
    int m_numChannels { 1 }, m_capacity { 0 };
    juce::AbstractFifo m_pcm { 1 }, m_blocks { 1 };
    std::vector<std::vector<float>> m_samples;
    std::vector<MBoxCaptureBlock> m_blockQueue;
    std::atomic<std::uint64_t> m_droppedBlocks { 0 }, m_droppedSamples { 0 };
    bool m_lostSomething { false };   // producer only

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxCaptureBuffer)
};

//==============================================================================
// One capture point of one session: it keeps only the samples whose song frame is in
// [start, end), after subtracting its latency offset (Docs/AnalysisEnginePlan.md §4.3), and
// pushes them to its buffer. It never measures anything, nor touches SQLite, TCP or the UI.
//==============================================================================
class MBoxAnalysisTap
{
public:
    MBoxAnalysisTap (const MBoxAnalysisTapConfiguration& configuration, int numChannels, std::int64_t latencyOffset,
                     std::int64_t start, std::int64_t end, int capacityFrames);

    // Audio thread: a block rendered at renderPosition (the renderer's frame position)
    void capture (const float* const* channels, int numFrames, std::int64_t renderPosition, std::uint64_t absoluteSample,
                  std::uint32_t transportGeneration, int bank, int slot) noexcept;

    const MBoxAnalysisTapConfiguration& getConfiguration() const noexcept  { return m_configuration; }
    int getNumChannels() const noexcept                 { return m_numChannels; }
    std::int64_t getLatencyOffset() const noexcept      { return m_latencyOffset; }
    std::int64_t getStart() const noexcept              { return m_start; }
    std::int64_t getEnd() const noexcept                { return m_end; }
    MBoxCaptureBuffer& getBuffer() noexcept             { return m_buffer; }
    std::uint64_t getCapturedSamples() const noexcept   { return m_captured.load (std::memory_order_relaxed); }

private:
    MBoxAnalysisTapConfiguration m_configuration;
    int m_numChannels;
    std::int64_t m_latencyOffset, m_start, m_end;
    MBoxCaptureBuffer m_buffer;
    std::atomic<std::uint64_t> m_captured { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalysisTap)
};

//==============================================================================
// What the renderer needs for an analysis playback, built on the message thread and handed
// over with MBoxRenderer::setCapturePlan(). It is valid for one published player and one song;
// the audio thread checks both. The tap pointers are owned by the session.
//==============================================================================
struct MBoxAnalysisCapturePlan
{
    struct TrackTaps
    {
        MBoxAnalysisTap* m_diInput { nullptr };
        MBoxAnalysisTap* m_postBankSlot { nullptr };
        MBoxAnalysisTap* m_wavSource { nullptr };
        std::array<MBoxAnalysisTap*, numberOfMixBus> m_postInserts {};
    };

    // Why the audio thread gave up a capture
    enum Interruption { None = 0, Transport = 1, PlayerChanged = 2, InvalidPlan = 3 };

    std::uint64_t m_playerGeneration { 0 };
    int m_songIndex { 0 };
    std::vector<TrackTaps> m_tracks;                         // indexed like the song player's tracks
    std::array<MBoxAnalysisTap*, numberOfMixBus> m_masters {};

    std::int64_t m_playStartFrame { 0 };   // render frame where playback starts (count-in and pre-roll included)
    std::int64_t m_stopFrame { 0 };        // render frame where capture ends and playback stops
    std::int64_t m_returnFrame { 0 };      // where the playhead waits afterwards (paused): the analysis start
    std::vector<MBoxClickEvent> m_countInClicks;   // in render frames, played instead of the song's count-in

    // Written by the audio thread
    std::atomic<bool> m_started { false };
    std::atomic<bool> m_finished { false };   // set after the last captured block was pushed (release)
    std::atomic<std::int64_t> m_stoppedAt { -1 };   // a Stop ended the capture early at this render frame (set before m_finished)
    std::atomic<int> m_interruption { None };
    std::atomic<std::int64_t> m_position { 0 };
};
