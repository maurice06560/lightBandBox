#pragma once

#include "MBoxSongPlayer.h"
#include "../Analysis/MBoxAnalysisCapture.h"

#include <array>
#include <atomic>

//==============================================================================
// Renders the audio of the loaded playlist. It knows nothing about audio devices, so tests
// can drive it with plain buffers; MBoxAudioEngine calls process() from the device callback.
//
// Threads:
// - The message thread loads playlists (publish()), sends transport commands, and changes
//   mix and bus values. None of these block: commands go through a lock-free FIFO, values
//   through atomics, and a new playlist player through an atomic pointer.
// - The audio thread calls process(), which never allocates, locks, logs or waits.
//
// Publishing: a new player replaces the current one at the start of the next block. The old
// one is freed later on the message thread (collectGarbage()), once the audio thread has
// confirmed it moved on, using a generation number stored in each player. When the new player
// doesn't share its running parts with the current one (other strips or master chains: a full
// build, an unload) while audio sounds (playing, or a monitored input running), the whole
// output (monitored inputs and DI outputs included) fades out over 10 ms, the players swap at
// silence, and it fades back in over 10 ms; otherwise (a single-song rebuild, or nothing
// sounding) they swap at once. The transport carries on through the swap either way.
//
// Transport (all on the audio thread):
// - Stopped: silent, the position is the song's left locator.
// - play() from Stopped starts at "left locator - count-in", fading in over 10 ms.
// - pause() and stop() fade out over 10 ms first. Pause keeps the position; stop returns it
//   to the left locator. play() after a pause fades back in from where it stopped.
// - playFrom() starts at any position (with the count-in only when it's the left locator);
//   while playing, it fades out first, then jumps.
// - WAVs fade in over 10 ms from the left locator and out over 10 ms up to the right one.
// - At the right locator: Stop (or the last song) fades out and stops; Continue jumps to the
//   next song at "its left locator - its count-in - this song's end delay", so the gap is
//   silent except for the count-in clicks. What is heard lags the position by the playlist
//   latency, so this happens once the right locator has been heard, latency included.
// - A start or a song change empties the compensation delays, so no stale audio sounds.
//   Once the transport has stopped, the stopped song's chains that aren't heard (the live
//   inputs' slot chains and every track's inserts, except a monitored input's) keep running on
//   silence, unheard, for their latency plus tail (at least 1 s, at most 10 s plus latency), so
//   their plugins hold no reverb, delay or look-ahead audio for the next play; a play ends that
//   flush. A pause doesn't flush (the play resumes where it paused), nor does a jump while
//   playing (playFrom while playing, Continue to the next song): there the plugins' state is
//   still what the 10 ms fade-in starts from.
// - Live inputs sound while playing. A monitored one (MBoxMonitorState) also sounds while
//   stopped or paused, through the slot at the (held) position; it ignores the transport
//   fade, so it isn't interrupted by play, pause or stop. Switching monitoring fades 10 ms.
// - MIDI and DMX follow the same clock, as heard (latency included). MIDI events are queued
//   (drainMidi()) as their frame is heard while playing. A stop, pause, jump or song change
//   queues a release of the held notes; a start or jump first queues the last program,
//   controllers and pitch bend of each channel before the position (from the checkpoint the
//   build made before it, so the work is bounded whatever the song's length; while the queue
//   is nearly full, the chase gives way to the events of the block). The DMX state of the
//   current song is evaluated dmxRefreshRate times per second while playing or paused, and
//   at once after a jump (takeDmxFrame()); when stopped it holds, or blacks out.
// - The tuner's input (setTunerInput()) is copied to a FIFO for the message thread and is
//   silent for everything else (tracks, live inputs, DI) while the tuner is on.
//
// Signal path, per block, for the current song:
//   track source (WAV / live input through its slot chain / info clicks)
//     -> for each bus: inserts -> volume (smoothed), mute/solo -> pan or balance -> bus sum
//   metronome clicks -> each bus at its metronome volume
//   bus -> master chain -> master volume and balance (both smoothed) -> bus outputs
//   live input after its slot chain -> DI output
//   each track (after its inserts), DI and the clicks x the transport fade gain, except a
//   monitored live input, which takes the larger of that and its monitor gain
// While stopped or paused, only the monitored live inputs are rendered; the master chains
// keep running (so their tails ring out after a stop).
// All paths are aligned to the playlist's total plugin latency: clicks are rendered that
// many frames late, and every track's inserts are padded to it.
//
// Analysis capture (Docs/AnalysisEnginePlan.md §4): with a capture plan set and an analysis
// playback started (playAnalysis()), the taps of the plan receive copies of the signal at their
// points: a physical track's input before its slot (diInput) and after it (postBankSlot), a WAV
// as rendered (wavSource), each track after its inserts in each bus (postTrackInserts), each bus
// after its master chain (postMasterInserts). Playback starts at the plan's start frame (its
// count-in replaces the song's), ends exactly at its stop frame (the song end and Continue
// don't apply meanwhile), then fades out and waits paused at the plan's return frame. Any other
// transport command, or a new player, interrupts it (the plan says why).
//==============================================================================
class MBoxRenderer
{
public:
    // Blocks are processed in chunks of at most this many frames; plugins are prepared with it
    static constexpr int maxChunkSize = 256;

    MBoxRenderer();
    ~MBoxRenderer();

    // Message thread, while the audio callback isn't running (device starting). Allocates the
    // scratch buffers and the click sounds.
    void prepare (double sampleRate);

    //==========================================================================
    // Message thread

    // Hands a new playlist player to the audio thread. The transport keeps its state; the song
    // index is clamped to the new player's songs. nullptr unloads (publishes an empty player).
    void publish (std::unique_ptr<MBoxPlaylistPlayer> player);

    // The most recently published player, for changing its mix values. Null before the first
    // publish; empty (no songs) after an unload. Message thread only.
    MBoxPlaylistPlayer* getPublishedPlayer() const noexcept  { return m_published.get(); }

    // Frees players the audio thread no longer uses. Call regularly (a timer).
    void collectGarbage();

    // Transport commands, queued for the audio thread (it handles them at its next block). Each
    // returns false when the command couldn't be queued: the queue (63 commands) is full, which
    // means the audio callback isn't running. The command is then lost.
    bool play();
    bool pause();
    bool stop();
    // Plays the current song from a frame (from the start of bar 1): from "left locator -
    // count-in" when the frame is the left locator, otherwise from the frame itself.
    bool playFrom (std::int64_t frame);
    // Selects a song (0-based) and puts the transport at its left locator, stopped. When
    // playing, fades out first.
    bool selectSong (int songIndex);

    // Analysis. setCapturePlan() hands a plan (or nullptr) to the audio thread, which picks it
    // up at its next block; the plan must stay alive until isCapturePlanReleased() returns true
    // after it was replaced. playAnalysis() then starts the plan's playback (fading out first
    // when playing; false when it couldn't be queued, like the other commands). Message thread.
    void setCapturePlan (MBoxAnalysisCapturePlan* plan) noexcept;
    bool isCapturePlanReleased (const MBoxAnalysisCapturePlan* plan) const noexcept;
    bool playAnalysis();

    // Bus values: 1-based bus, output channels (second -1 for mono), volumes in dB; the
    // metronome is silent in a bus where metronomeOn is false
    void setBus (int bus, std::pair<int, int> outputs, double masterVolumeDb, double masterBalance, double metronomeVolumeDb,
                 bool metronomeOn = true);

    // Meters: the highest sample level (linear) since the last call, of a bus's output (after
    // its master) and of the metronome in it. Any thread. Tracks: MBoxMixState::takePeak().
    float takeMasterPeak (int bus) noexcept;
    float takeMetronomePeak (int bus) noexcept;
    // The highest raw level (linear) of a device input (0-based) since the last call: the DI
    // signal before anything (slot chain, mix, transport) touches it, playing or not, and even
    // while the tuner takes that input. 0 for an input out of range. Any thread.
    float takeInputPeak (int input) noexcept;

    // The tuner: a device input (0-based) whose audio is captured for pitch detection, -1 for
    // none. While set, that input is silent for every track, playing or not. Message thread.
    void setTunerInput (int input) noexcept;
    int getTunerInput() const noexcept  { return m_tunerInput.load(); }

    // Message thread: hands the tuner input's samples captured since the last call to
    // consume (const float*, int), oldest first. What didn't fit between two calls is dropped.
    template <typename Consumer>
    void drainTuner (Consumer&& consume)
    {
        const auto scope = m_tunerFifo.read (m_tunerFifo.getNumReady());

        if (scope.blockSize1 > 0)
            consume (m_tunerSamples.data() + scope.startIndex1, scope.blockSize1);

        if (scope.blockSize2 > 0)
            consume (m_tunerSamples.data() + scope.startIndex2, scope.blockSize2);
    }

    //==========================================================================
    // MIDI and DMX, for the threads that send them (MBoxMidiSender, MBoxDmxSender)

    // A MIDI message for an output port. m_port == allNotesOff releases every held note.
    struct MidiOut
    {
        int m_port;
        std::array<std::uint8_t, 3> m_bytes;
        int m_size;
    };

    static constexpr int allNotesOff = -1;

    // Hands the queued MIDI messages to consume (const MidiOut&), oldest first. A single
    // consumer thread. What didn't fit in the queue between two calls was dropped, and counted
    // (getDroppedMidiCount()).
    template <typename Consumer>
    void drainMidi (Consumer&& consume)
    {
        const auto scope = m_midiFifo.read (m_midiFifo.getNumReady());

        for (int i = 0; i < scope.blockSize1; ++i)  consume (m_midiQueue[(size_t) (scope.startIndex1 + i)]);
        for (int i = 0; i < scope.blockSize2; ++i)  consume (m_midiQueue[(size_t) (scope.startIndex2 + i)]);
    }

    // The number of MIDI messages dropped since the renderer was created because the queue was
    // full (the sender thread not draining it), chased state included. Any thread.
    std::uint64_t getDroppedMidiCount() const noexcept  { return m_droppedMidi.load (std::memory_order_relaxed); }

    // The lighting state: universe u (1-based) channel c is m_values[(u - 1) * 512 + c - 1]
    struct DmxFrame
    {
        std::array<std::uint8_t, maxDmxUniverses * dmxChannelsPerUniverse> m_values {};
        int m_universes { 0 };  // the universes the song drives (0 without DMX tracks)
    };

    // Copies the latest DMX frame into frame when one was published since the last call. A
    // single consumer thread.
    bool takeDmxFrame (DmxFrame& frame) noexcept;

    // Whether the lights go dark when the transport stops (they hold their state otherwise)
    void setDmxBlackoutOnStop (bool blackout) noexcept  { m_dmxBlackoutOnStop = blackout; }

    struct Status
    {
        TransportState m_state { TransportState::Stopped };
        int m_songIndex { 0 };
        std::int64_t m_position { 0 };  // frames from the start of bar 1 of the current song
    };

    // Readable from any thread. The three values always come from the same block (a sequence
    // lock: the audio thread never waits; a reader retries while a block's values are written).
    Status getStatus() const noexcept;

    //==========================================================================
    // Audio thread
    void process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numFrames) noexcept;

private:
    enum class CommandType { Play, PlayFrom, Pause, Stop, SelectSong, PlayAnalysis };

    struct Command
    {
        CommandType m_type;
        int m_value;
        std::int64_t m_frame;
    };

    enum class AfterFade { Nothing, Pause, Stop, PlayFrom, PlayAnalysis, PauseAtAnalysisStart };

    struct Bus
    {
        std::atomic<int> m_left { -1 }, m_right { -1 };
        std::atomic<float> m_masterGain { 1.0f }, m_masterBalance { 0.0f }, m_metronomeGain { 1.0f };
        std::atomic<float> m_masterPeak { 0.0f }, m_metronomePeak { 0.0f };
        float m_currentMasterGain { 1.0f };     // audio thread only
        float m_currentMasterBalance { 0.0f };  // audio thread only
    };

    bool pushCommand (CommandType type, int value = 0, std::int64_t frame = 0);
    void startPlayingFrom (std::int64_t frame) noexcept;
    void takePublishedPlayer() noexcept;
    void swapInPlayer (MBoxPlaylistPlayer* player) noexcept;
    bool isSounding() const noexcept;
    bool sharesRunningParts (const MBoxPlaylistPlayer& player) const noexcept;
    void applySwapGain (float* const* outputs, int numOutputs, int offset, int numFrames) noexcept;
    void startFlush() noexcept;
    void flushChains (int numFrames) noexcept;
    void publishStatus() noexcept;
    void handleCommands() noexcept;
    void startFadeOut (AfterFade action) noexcept;
    void finishFadeOut() noexcept;
    void handleSongEnd() noexcept;
    std::int64_t getSongEndFrame (const MBoxSongPlayer& song) const noexcept;
    void clearDelays (const MBoxSongPlayer& song, bool tracks, bool liveInputs) noexcept;

    void processChunk (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                       int offset, int numFrames) noexcept;
    void renderSegment (MBoxSongPlayer& song, const float* const* inputs, int numInputs,
                        float* const* outputs, int numOutputs, int offset, int numFrames) noexcept;
    void renderClip (const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track, int numFrames) noexcept;
    void mixIntoBus (MBoxSongPlayer::Track& track, int busIndex, bool soloActive, const float* gainRamp, int numFrames,
                     MBoxAnalysisTap* tap, int bank, int slot, int offset) noexcept;
    void captureTo (MBoxAnalysisTap* tap, const float* const* channels, int numFrames, int offset, int bank, int slot) noexcept;
    void fillTransportGain (float* gains, int numFrames) noexcept;
    void fillMonitorGain (MBoxMonitorState& monitor, const float* transportGain, float* gains, int numFrames) noexcept;

    void queueMidi (int port, const std::uint8_t* bytes, int size, int reserve = 0) noexcept;
    void queueMidiEvents (const MBoxSongPlayer::Track& track, std::int64_t from, int numFrames) noexcept;
    void chaseMidi (const MBoxSongPlayer& song, std::int64_t frame) noexcept;
    void transportJumped() noexcept;
    void startAnalysisPlayback() noexcept;
    void interruptAnalysis (MBoxAnalysisCapturePlan::Interruption reason) noexcept;
    const MBoxAnalysisCapturePlan::TrackTaps* getTrackTaps (size_t trackIndex) const noexcept;
    void updateDmx (int numFrames) noexcept;
    void evaluateDmx (const MBoxSongPlayer& song, std::int64_t frame, DmxFrame& out) const noexcept;
    void publishDmx() noexcept;

    // Commands, message thread -> audio thread
    juce::AbstractFifo m_commandFifo { 64 };
    std::array<Command, 64> m_commands {};

    // Publishing
    std::unique_ptr<MBoxPlaylistPlayer> m_published;               // message thread
    std::vector<std::unique_ptr<MBoxPlaylistPlayer>> m_retired;    // message thread
    std::uint64_t m_nextGeneration { 1 };                          // message thread
    std::atomic<MBoxPlaylistPlayer*> m_pending { nullptr };
    std::atomic<std::uint64_t> m_acknowledgedGeneration { 0 };
    MBoxPlaylistPlayer* m_active { nullptr };                      // audio thread

    // The swap fade (audio thread): fading the output out before taking a pending player that
    // doesn't share its running parts, then back in
    bool m_swapFadingOut { false };
    float m_swapGain { 1.0f };

    // The flush after a stop (audio thread): the song whose unheard chains run on silence, and
    // the frames left
    const MBoxSongPlayer* m_flushSong { nullptr };
    int m_flushRemaining { 0 };

    // Transport, audio thread only
    TransportState m_state { TransportState::Stopped };
    int m_songIndex { 0 };
    int m_pendingSongIndex { -1 };
    std::int64_t m_position { 0 };
    float m_gain { 0.0f };
    float m_targetGain { 0.0f };
    AfterFade m_afterFade { AfterFade::Nothing };
    std::int64_t m_playFromFrame { 0 };

    // Analysis capture: the plan the message thread asks for, the one the audio thread uses
    // (acknowledged at the start of each block), and whether its playback is running
    std::atomic<MBoxAnalysisCapturePlan*> m_requestedPlan { nullptr };
    std::atomic<std::uint64_t> m_processedBlocks { 0 };   // counted at the end of each process()
    std::vector<std::pair<const MBoxAnalysisCapturePlan*, std::uint64_t>> m_replacedPlans;   // message thread
    MBoxAnalysisCapturePlan* m_plan { nullptr };   // audio thread
    std::int64_t m_analysisReturnFrame { 0 };      // audio thread
    bool m_analysisActive { false };                // audio thread
    std::uint64_t m_absoluteFrame { 0 };            // audio thread: frames processed since start
    std::uint32_t m_transportGeneration { 0 };      // audio thread: bumped by every jump

    // Status, written by the audio thread under a sequence lock: m_statusSequence is odd while
    // the values are being written
    std::atomic<std::uint32_t> m_statusSequence { 0 };
    std::atomic<int> m_reportedState { (int) TransportState::Stopped };
    std::atomic<int> m_reportedSongIndex { 0 };
    std::atomic<std::int64_t> m_reportedPosition { 0 };

    std::array<Bus, numberOfMixBus> m_buses;

    // The tuner: the audio thread copies its input into the FIFO and hands everything else the
    // inputs with that one replaced by nullptr (silence)
    static constexpr int tunerFifoSize = 1 << 15;  // 0.74 s at 44.1 kHz; drained every 50 ms
    static constexpr int maxTunerInputs = 256;     // devices with more inputs can't use the tuner
    std::atomic<int> m_tunerInput { -1 };
    juce::AbstractFifo m_tunerFifo { tunerFifoSize };
    std::vector<float> m_tunerSamples = std::vector<float> ((size_t) tunerFifoSize);
    std::array<const float*, maxTunerInputs> m_tunerInputPointers {};  // audio thread

    // Raw input meters, one per device input (inputs beyond maxMeteredInputs aren't metered)
    static constexpr int maxMeteredInputs = 64;
    std::array<std::atomic<float>, maxMeteredInputs> m_inputPeaks {};

    // MIDI, audio thread -> sender thread. A chase sends at most 16 x (1 program + 120
    // controllers + 1 bend) = 1952 messages per MIDI track; the queue holds the chase of 8 such
    // tracks at once, and a chase stops short of the last midiChaseReserve free entries, which
    // are kept for the events of the block. What doesn't fit is dropped and counted.
    static constexpr int midiQueueSize = 16384;
    static constexpr int midiChaseReserve = 1024;
    juce::AbstractFifo m_midiFifo { midiQueueSize };
    std::vector<MidiOut> m_midiQueue = std::vector<MidiOut> ((size_t) midiQueueSize);
    std::atomic<std::uint64_t> m_droppedMidi { 0 };
    bool m_midiChasePending { false };                       // audio thread
    MBoxMidiChaseState m_chase;                              // audio thread scratch

    // DMX, audio thread -> sender thread, through a triple buffer: the audio thread fills
    // m_dmxFrames[m_dmxWriteIndex] and swaps it with the middle one; the reader swaps its own
    // with the middle one when dmxNewFrame is set
    static constexpr int dmxNewFrame = 4;
    std::array<DmxFrame, 3> m_dmxFrames {};
    std::atomic<int> m_dmxMiddle { 1 };
    int m_dmxWriteIndex { 0 };                               // audio thread
    int m_dmxReadIndex { 2 };                                // reader thread
    std::atomic<bool> m_dmxBlackoutOnStop { false };
    int m_dmxFramesToUpdate { 0 };                           // audio thread
    bool m_dmxEvaluateNow { true };                          // audio thread
    bool m_dmxWasStopped { true };                           // audio thread
    int m_dmxUniverses { 0 };                                // audio thread: of the last evaluation

    // Scratch buffers and sounds, allocated by prepare()
    double m_sampleRate { supportedSampleRate };
    int m_fadeFrames { 441 };
    juce::AudioBuffer<float> m_busBuffers;    // 2 channels per bus
    juce::AudioBuffer<float> m_trackBuffer;   // the current track's source
    juce::AudioBuffer<float> m_insertBuffer;  // the source after one bus's inserts
    juce::AudioBuffer<float> m_clickBuffer;
    juce::AudioBuffer<float> m_gainBuffer;    // per frame: the transport fade, the current track's gain
    std::unique_ptr<MBoxClickSounds> m_clickSounds;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxRenderer)
};
