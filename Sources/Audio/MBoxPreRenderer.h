#pragma once

#include "MBoxClickSynth.h"
#include "MBoxSongPlayer.h"
#include "../MBoxRealtime.h"

#include <array>
#include <atomic>
#include <memory>
#include <vector>

//==============================================================================
// Pre-rendering (see MBoxRenderer.h, "Pre-rendering"): worker threads render each recorded
// audio track (WAV, info clicks) through each bus's inserts, ahead of the playhead, into
// lock-free rings. The audio thread only reads the rings (then applies the fader, pan, mute,
// solo and the transport fade itself, so mix moves stay instant).
//
// - MBoxStemRings: the rings of one playlist player (allocated at publish on the message
//   thread, freed with the player).
// - MBoxPreRenderer: the workers, and what the audio thread tells them (Control): the target
//   it plays (a song from a frame, with a generation number changed by every jump), the next
//   song a Continue goes to (rendered ahead too), how far it has read, and the flush after a
//   stop. Each slot (recorded track) belongs to one worker: each ring has one producer.
//==============================================================================

//==============================================================================
// The rings of one playlist player: per lane set (two: songIndex % 2, so a song and the next
// one, rendered ahead for a Continue, never share one) and per slot (a recorded audio track of
// a song: Track::m_stemSlot), a header and numLanes single-producer single-consumer rings of
// capacity frames, two channels each: the track after each bus's inserts (one lane per bus),
// then its source (the WAV as read, for the analysis WAV source tap).
//
// Addressing: rings hold song frames. The post-insert lanes hold [begin, end), the source lane
// [begin, sourceEnd) (sourceEnd = end + R once past the start: the source is read R frames
// ahead of what the padded inserts output). Frame f sits at index (f - begin) % capacity. The
// producer never writes more than capacity frames ahead of what the consumer has read (the
// consumed frame of MBoxPreRenderer::Control), so nothing it reads is overwritten.
//==============================================================================
class MBoxStemRings
{
public:
    static constexpr int numLaneSets = 2;
    static constexpr int numLanes = numberOfMixBus + 1;
    static constexpr int sourceLane = numberOfMixBus;

    // What a slot holds: its identity (generation, stem id, begin) is only valid when view()
    // says so; end and sourceEnd only grow until the next reset
    struct View
    {
        bool m_valid { false };
        std::uint32_t m_generation { 0 };
        std::uint64_t m_stemId { 0 };
        std::int64_t m_begin { 0 }, m_end { 0 }, m_sourceEnd { 0 };
    };

    // Message thread. capacity is rounded up to a power of two.
    MBoxStemRings (int numSlots, int capacity);

    int getNumSlots() const noexcept   { return m_numSlots; }
    int getCapacity() const noexcept   { return m_capacity; }
    std::uint64_t getSerial() const noexcept  { return m_serial; }
    std::size_t getSizeInBytes() const noexcept  { return m_samples.size() * sizeof (float); }

    // The slot's producer (a worker). reset() gives the slot a new identity, empty from begin;
    // write() stores frames [frame, frame + numFrames) of a lane (numChannels of 1 or 2; frame
    // at or after the slot's begin); publish() then makes them readable.
    void reset (int laneSet, int slot, std::uint32_t generation, std::uint64_t stemId, std::int64_t begin) noexcept;
    void write (int laneSet, int slot, int lane, int numChannels, const float* const* channels, int sourceOffset,
                std::int64_t begin, std::int64_t frame, int numFrames) noexcept;
    void publish (int laneSet, int slot, std::int64_t end, std::int64_t sourceEnd) noexcept;

    // The consumer (the audio thread). Never waits: a view taken while the identity changes is
    // invalid. read() copies [frame, frame + numFrames) of a lane, which must lie inside what
    // the view reported, to channels[ch] + destinationOffset.
    View view (int laneSet, int slot) const noexcept;
    void read (int laneSet, int slot, int lane, int numChannels, float* const* channels, int destinationOffset,
               std::int64_t begin, std::int64_t frame, int numFrames) const noexcept;

private:
    struct Header
    {
        std::atomic<std::uint32_t> m_sequence { 0 };   // odd while the identity changes
        std::atomic<std::uint32_t> m_generation { 0 };
        std::atomic<std::uint64_t> m_stemId { 0 };
        std::atomic<std::int64_t> m_begin { 0 };
        std::atomic<std::int64_t> m_end { 0 };
        std::atomic<std::int64_t> m_sourceEnd { 0 };
    };

    std::size_t channelIndex (int laneSet, int slot, int lane, int channel) const noexcept
    {
        return ((((std::size_t) laneSet * (std::size_t) m_numSlots + (std::size_t) slot) * numLanes + (std::size_t) lane) * 2
                + (std::size_t) channel) * (std::size_t) m_capacity;
    }

    const int m_numSlots, m_capacity;
    const std::uint64_t m_serial;
    std::unique_ptr<Header[]> m_headers;
    std::vector<float> m_samples;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxStemRings)
};

//==============================================================================
// Wakes a thread from any thread, the audio thread included: no lock and no allocation, a
// platform semaphore post (dispatch_semaphore on Apple, a POSIX semaphore on Linux, a Win32
// semaphore on Windows), at most one pending (signals while one is pending are merged).
//==============================================================================
class MBoxWakeSignal
{
public:
    MBoxWakeSignal();
    ~MBoxWakeSignal();

    // Any thread, real-time safe
    void signal() noexcept;
    // The waiting thread: returns after a signal or the timeout
    void wait (int timeoutMs) noexcept;

private:
    struct Native;
    std::unique_ptr<Native> m_native;
    std::atomic<bool> m_pending { false };

    JUCE_DECLARE_NON_COPYABLE (MBoxWakeSignal)
};

//==============================================================================
// The pre-render workers. Modes:
// - Threads: numWorkers threads (high, not real-time, priority) keep each stem of the target
//   rendered aheadFrames past the read position, and the next song's start (for a Continue).
//   They wake on a signal from the audio thread (MBoxWakeSignal), or after a short timed wait
//   (20 ms while there is work, 100 ms when idle), so they never spin.
// - Manual (tests, measurements): no thread; pump() does the workers' work on the calling thread.
// - OnDemand (tests): no thread; the audio thread renders exactly what it is about to read,
//   just before reading it (renderOnDemand). The plugins then see the same audio in the same
//   blocks as the inline path: the output is bit-identical to it.
//
// Lifetime: the workers use the player named by the control. A player is released by every
// worker once getReleasedGeneration() is above its generation (MBoxRenderer::collectGarbage).
// The destructor stops and joins the threads.
//==============================================================================
class MBoxPreRenderer
{
public:
    enum class Mode { Threads, Manual, OnDemand };

    // The workers render (and the stems join) in blocks of at most this many frames (the
    // renderer's chunk: the plugins are prepared for it)
    static constexpr int blockFrames = 256;
    static constexpr int maxWorkers = 8;

    // A song to render from a frame: the first frame that sounds (the inserts' stale output
    // before it is discarded). Generation 0: none.
    struct Target
    {
        std::uint32_t m_generation { 0 };
        int m_songIndex { 0 };
        std::int64_t m_start { 0 };

        bool operator== (const Target& other) const noexcept
        {
            return m_generation == other.m_generation && m_songIndex == other.m_songIndex && m_start == other.m_start;
        }
    };

    // What the audio thread tells the workers, published as one unit (a sequence lock)
    struct Control
    {
        MBoxPlaylistPlayer* m_player { nullptr };   // the audio thread's player (null: none)
        std::uint64_t m_playerGeneration { 0 };
        Target m_current, m_next;
        std::int64_t m_consumed { 0 };              // the current target's next frame to be read
        std::uint32_t m_flushId { 0 };              // a stop: the flush (0: none)
        std::array<int, 2> m_flushSongs { -1, -1 }; // the songs whose recorded inserts it runs on silence
        std::int64_t m_flushedFrames { 0 };         // how long so far (the audio thread's own flush)
    };

    // Message thread (the renderer's setPreRender). aheadFrames: how far past the read position
    // the Threads and Manual modes render.
    MBoxPreRenderer (Mode mode, int numWorkers, int aheadFrames, double sampleRate);
    ~MBoxPreRenderer();

    Mode getMode() const noexcept          { return m_mode; }
    int getNumWorkers() const noexcept     { return (int) m_workers.size(); }
    int getAheadFrames() const noexcept    { return m_aheadFrames; }
    // Where a stem joining a running target (a track added by a rebuild, a new player while
    // playing) starts, after the read position
    int getJoinLead() const noexcept       { return m_mode == Mode::OnDemand ? 0 : blockFrames; }

    //==========================================================================
    // Message thread

    // Before publishing a player: gives each recorded audio track its stem slot and id (a track
    // of a single-song rebuild keeps those of the track it was built from, found by its shared
    // mix state in previous), and the player its rings (previous's when they are the same and
    // large enough, otherwise new ones).
    void prepareToPublish (MBoxPlaylistPlayer& player, const MBoxPlaylistPlayer* previous) const;

    // The generation below which no worker uses a player any more (see the class comment)
    std::uint64_t getReleasedGeneration() const noexcept;

    // Manual mode: one round of every worker's work (everything up to its limits), on the
    // calling thread. Returns how many workers rendered something.
    int pump();

    // The CPU time the workers spent rendering, in seconds (measurements). Any thread.
    double getWorkerSeconds() const noexcept  { return (double) m_workerNanos.load (std::memory_order_relaxed) * 1.0e-9; }

    //==========================================================================
    // Audio thread (any thread: wakeWorkers)

    void publish (const Control& control) noexcept MBOX_NONBLOCKING;
    void wakeWorkers() noexcept MBOX_NONBLOCKING;
    // Whether every worker has rendered the first block of each of its stems of a target
    bool isReady (const Target& target) const noexcept MBOX_NONBLOCKING;
    // OnDemand mode: renders the current target's stems until their source reaches sourceEnd
    // (and the flush), on this thread. In this test mode only, it may allocate.
    void renderOnDemand (std::int64_t sourceEnd) noexcept;

private:
    struct StemState
    {
        std::uint32_t m_generation { 0 };
        std::uint64_t m_stemId { 0 };
        std::int64_t m_begin { 0 };
        std::int64_t m_fed { 0 };   // the source frames fed to the inserts so far: [begin, fed)
    };

    struct Worker;
    class WorkerThread;

    bool readControl (Control& control) const noexcept;
    bool runRound (Worker& worker, std::int64_t onDemandSourceEnd);
    bool renderTarget (Worker& worker, MBoxPlaylistPlayer& player, const Target& target, std::int64_t consumed,
                       std::int64_t sourceLimit);
    void renderBlock (Worker& worker, const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track, MBoxStemRings& rings,
                      int laneSet, StemState& state, int numFrames, int readAhead);
    bool flush (Worker& worker, const Control& control, MBoxPlaylistPlayer& player);
    bool ownsSlot (const Worker& worker, const MBoxSongPlayer::Track& track, const MBoxStemRings& rings) const noexcept;

    const Mode m_mode;
    const int m_aheadFrames;
    const int m_fadeFrames;
    const MBoxClickSounds m_clickSounds;

    // The control, written by the audio thread under a sequence lock (odd while written)
    std::atomic<std::uint32_t> m_sequence { 0 };
    std::atomic<MBoxPlaylistPlayer*> m_player { nullptr };
    std::atomic<std::uint64_t> m_playerGeneration { 0 };
    std::atomic<std::uint32_t> m_currentGeneration { 0 }, m_nextGeneration { 0 };
    std::atomic<int> m_currentSong { 0 }, m_nextSong { 0 };
    std::atomic<std::int64_t> m_currentStart { 0 }, m_nextStart { 0 }, m_consumed { 0 };
    std::atomic<std::uint32_t> m_flushId { 0 };
    std::atomic<int> m_flushSong0 { -1 }, m_flushSong1 { -1 };
    std::atomic<std::int64_t> m_flushedFrames { 0 };

    std::vector<std::unique_ptr<Worker>> m_workers;
    std::atomic<std::int64_t> m_workerNanos { 0 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxPreRenderer)
};
