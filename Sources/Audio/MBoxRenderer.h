#pragma once

#include "MBoxLivePool.h"
#include "MBoxPreRenderer.h"
#include "MBoxSongPlayer.h"
#include "../MBoxRealtime.h"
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
// - Pre-rendering (setPreRender; MBoxCoreAudio's default): worker threads (MBoxPreRenderer)
//   render the recorded tracks through their inserts ahead of the playhead; see below.
// - Live strips in parallel (setLiveThreads, startLivePool): real-time pool threads
//   (MBoxLivePool) process the live inputs' own chains inside process(), alongside the audio
//   thread; see below.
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
// Latency: the transport position is what is heard. Live inputs carry only their own latency
// (device, the slot chain in use, their inserts, their bus's master); nothing pads their path.
// Recorded material (WAVs, info clicks, the metronome) is known in advance and read ahead
// instead: every recorded track's inserts are padded to the player's read-ahead R
// (MBoxPlaylistPlayer::m_recordedReadAhead), its source is read at position + R + Mmax (Mmax:
// the longest master chain), and on bus b the recorded sum (metronome included) waits
// Mmax - M_b (the player's alignment delay) before the live inputs join it and the master
// (latency M_b) runs. So recorded material comes out at exactly the position on every bus.
// MIDI and DMX are sent at the position. With no latency anywhere, nothing is read ahead.
// Live inputs in an alignment group are the one padded live path (see padPlaylistPlayer).
//
// Live inputs bypassing the master (setLiveBypassesMaster, per bus, for in-ear mixes): the
// bus's master chain then processes the recorded sum only, and the live inputs join after it
// (before the master volume and balance), so they get no master latency and none of its
// processing. The recorded sum still passes the alignment delay and the master, so it stays
// on the position. Switching crossfades the live sum between the two joins over 10 ms; the
// fade after the master waits for the master's latency, so both fades line up at the output
// (a steady live signal passes at constant level).
//
// Transport (all on the audio thread):
// - Stopped: silent, the position is the song's left locator.
// - play() from Stopped starts at "left locator - count-in", fading in over 10 ms.
// - pause() and stop() fade out over 10 ms first. Pause keeps the position; stop returns it
//   to the left locator. play() after a pause fades back in from where it stopped.
// - playFrom() starts at any position (with the count-in only when it's the left locator);
//   while playing, it fades out first, then jumps.
// - WAVs fade in over 10 ms from the left locator and out over 10 ms up to the right one.
// - At the right locator (reached by the position, so heard, read-ahead included): Stop (or
//   the last song) fades out and stops; Continue jumps to the next song at "its left locator -
//   its count-in - this song's end delay", so the gap is silent except for the count-in clicks.
// - Priming: after a jump (play from a stop, playFrom, Continue, an analysis start, the pause
//   at an analysis start) the recorded chains hold audio from elsewhere and haven't read the
//   new position ahead. For R + Mmax frames the position holds while the recorded sources are
//   read from it onwards: their output is muted for the first R frames (stale), then fades in
//   (or, for Continue, sounds) as it will be heard; the transport fade-in starts once primed.
//   Live inputs keep running meanwhile (silent until the fade-in, except a monitored one or
//   after Continue). Continue takes that time from the end delay, so the gap is unchanged
//   when the end delay is at least R + Mmax. A pause doesn't prime again: the chains still
//   hold what they read ahead. The emptied compensation delays play no stale audio.
// - With a latent master (Mmax > 0), the recorded material's fades are heard Mmax frames
//   after the live inputs' and the clicks' would be: a fade-out starts on what is already
//   read ahead (it isn't cut: the alignment delays and masters keep running while stopped).
// - Once the transport has stopped, the stopped song's chains that aren't heard (the live
//   inputs' slot chains and every track's inserts, except a monitored input's) keep running on
//   silence, unheard, for their latency plus tail (at least 1 s, at most 10 s plus latency), so
//   their plugins hold no reverb, delay or look-ahead audio for the next play; a play ends that
//   flush. A pause doesn't flush (the play resumes where it paused), nor does a jump while
//   playing (playFrom while playing, Continue to the next song): there the plugins' state is
//   still what the 10 ms fade-in starts from.
// - Live inputs sound while playing. A monitored one (MBoxMonitorState) also sounds while
//   stopped or paused, through the slot at the (held) position; it ignores the transport
//   fade, so it isn't interrupted by play, pause or stop. Switching monitoring fades 10 ms.
// - MIDI and DMX follow the same clock: the position. MIDI events are queued (drainMidi()) as
//   the position reaches their frame while playing (not while priming). A stop, pause, jump or song change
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
//   recorded source (WAV / info clicks, read ahead)
//     -> for each bus: inserts (padded to R) -> volume (smoothed), mute/solo -> pan or balance
//     -> recorded bus sum
//   metronome clicks (read ahead by Mmax) -> each recorded bus sum at its metronome volume
//   recorded bus sum -> alignment delay (Mmax - M_b)
//   live input through its slot chain
//     -> for each bus: inserts (unpadded) -> volume, mute/solo -> pan -> joins the bus
//   bus -> master chain -> master volume and balance (both smoothed) -> bus outputs
//   live input after its slot chain -> DI output
//   each recorded track (after its inserts) and the clicks x the recorded fade gain; each
//   live input and the DI x the transport fade gain, except a monitored live input, which
//   takes the larger of that and its monitor gain
// While stopped or paused, only the monitored live inputs are rendered; the alignment delays
// and master chains keep running (so their tails ring out after a stop).
//
// Pre-rendering (setPreRender; Off keeps the inline path described above): each recorded audio
// track (WAV, info clicks) is rendered through each bus's inserts by a worker thread
// (MBoxPreRenderer, 1 by default, high but not real-time priority, each track owned by one
// worker), into a lock-free ring per track and bus held by the player (MBoxStemRings), addressed
// by song frame. The workers keep aheadSeconds (40 ms by default) rendered past the read position.
// The audio thread reads the frames the inline inserts would output at that moment
// (sourcePosition - R), then applies volume, pan, mute, solo, meters and the transport fade
// itself, so mix moves stay instant; insert changes on a recorded track are heard after the
// read-ahead. The metronome, live inputs, masters, MIDI and DMX stay on the audio thread.
// - Timing is the inline path's: the inserts stay padded to R, the sources are read R + Mmax
//   ahead, the alignment delays and masters run here. A jump publishes a new target (song, start
//   frame, generation): the audio thread ignores ring content of any other generation, and holds
//   the position (as while priming, recorded material muted) until every worker has rendered the
//   first block of its stems, at most stemWaitLimitSeconds (then it goes on, counted as an
//   underrun); then it primes R + Mmax frames as inline. While a song that continues plays, the
//   next song's start (the Continue target) is rendered ahead in the other lane set, so a
//   Continue finds it ready and keeps the inline gap.
// - A stem missing frames plays silence and counts an underrun (getStemUnderruns); nothing waits.
//   A worker that fell behind restarts that stem a block past the read position.
// - Pause keeps the rings; a stop ends the target, and the workers run the stopped song's
//   recorded inserts on silence alongside the audio thread's own flush (a plugin is only ever
//   processed by one thread: the recorded tracks' inserts belong to the workers).
// - Player swaps: a single-song rebuild shares the rings, and each stem carries on with the
//   rebuilt track's chains (a stem is identified by Track::m_stemId); a full build has new rings,
//   rendered again from a block after the read position. A replaced player is freed once the
//   audio thread and every worker have moved on (collectGarbage).
// - OnDemand (tests): the audio thread renders exactly what it reads, just before: bit-identical
//   to the inline path. Manual (tests, benchmark): pumpPreRender() renders between blocks.
// The analysis taps of recorded tracks are captured here from the rings, at the inline positions
// (the post-insert lanes, and the WAV source from the ring's source lane).
//
// Live strips in parallel (setLiveThreads; 1 thread, the default here, is the serial path): each
// chunk, the live strips are processed in two steps. First each strip's job (one per physical
// track of the song, a list built at publish: MBoxSongPlayer::m_liveJobs) does everything that
// touches only the strip: its monitor gain ramp, reading its device input (with its input
// crossfade), its slot chain (MBoxLiveInput) and its inserts on each bus, into buffers of its own
// (MBoxPlayerStrip::Job). The jobs run on the pool (MBoxLivePool: worker threads plus the audio
// thread, which takes jobs too, then waits only for the jobs the workers took). Then the audio
// thread joins them in track order with the serial path's arithmetic: the analysis taps of the
// live points, the DI output, the fader, pan, meters, solo and mute into each bus or the live
// sum. So the output is bit-identical to the serial path whatever ran where. The recorded tracks,
// the metronome, the alignment delays, the masters (two chains: a second fork per block isn't
// worth it), MIDI and DMX stay on the audio thread. The flush after a stop runs the stopped
// song's strips (slot chains, inserts) as jobs too.
// - Automatic serial rule: the pool is only used when 2 or more strips are processed and the
//   work of the live stage (the jobs' summed duration: a rise counts at once, a fall slowly) is
//   above m_parallelThresholdUs (until it falls below half of it); otherwise the audio thread
//   runs the jobs itself. It starts parallel. Both give the same output, so switching is seamless.
// - The pool runs while a device (or the null device) runs: MBoxAudioEngine starts it when the
//   device starts (real-time threads, the device's audio workgroup on macOS) and stops it when
//   the device stops. A worker holds nothing between two chunks (it reads a job only after
//   claiming it, while the audio thread waits for it), so a replaced player is never touched by
//   one once the audio thread has moved on: no reclamation step is needed.
//
// Analysis capture (Docs/AnalysisEnginePlan.md §4): with a capture plan set and an analysis
// playback started (playAnalysis()), the taps of the plan receive copies of the signal at their
// points (with the position that maps to their song frames; the live points and masters aren't
// captured while priming): a physical track's input before its slot (diInput) and after it (postBankSlot), a WAV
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
    // Whether a bus's (1-based) live inputs bypass its master chain (see the top comment).
    // Any thread; the audio thread crossfades to the new routing over 10 ms.
    void setLiveBypassesMaster (int bus, bool bypass) noexcept;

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
    // Pre-rendering (see the top comment)

    // Off: the audio thread renders the recorded tracks itself (the inline path). Threads:
    // worker threads render them ahead (applications). Manual: no thread, pumpPreRender()
    // renders (tests, measurements). OnDemand: no thread, the audio thread renders exactly
    // what it reads just before reading it, bit-identical to the inline path (tests).
    enum class PreRenderMode { Off, Threads, Manual, OnDemand };

    struct PreRenderOptions
    {
        PreRenderMode m_mode { PreRenderMode::Off };
        int m_workers { 1 };              // 1 to MBoxPreRenderer::maxWorkers
        double m_aheadSeconds { 0.04 };   // how far ahead of the read position the workers render
    };

    // Message thread, before the audio callback first runs and before the first publish():
    // switches the mode, starting (or stopping) the worker threads.
    void setPreRender (const PreRenderOptions& options);
    const PreRenderOptions& getPreRender() const noexcept  { return m_preRenderOptions; }

    // The options a new renderer starts with: Off, unless a test run changed it (Tests/Main.cpp
    // reads the MBOX_TEST_PRERENDER environment variable). Before any renderer exists.
    static void setDefaultPreRender (const PreRenderOptions& options);

    // Manual mode: renders what the workers would, on the calling thread (not concurrently with
    // process()). Returns how many workers rendered something.
    int pumpPreRender();

    // The times the audio thread found a pre-rendered stem (a track on a bus) missing some of
    // the frames it needed and played silence instead, since the renderer was created; a start
    // that went ahead after waiting stemWaitLimitSeconds for the workers counts once too. Any thread.
    std::uint64_t getStemUnderruns() const noexcept  { return m_stemUnderruns.load (std::memory_order_relaxed); }
    // The CPU time the workers spent rendering, in seconds. Any thread.
    double getPreRenderWorkerSeconds() const noexcept  { return m_preRender != nullptr ? m_preRender->getWorkerSeconds() : 0.0; }

    // How long a jump waits for the workers' first blocks before it starts anyway
    static constexpr double stemWaitLimitSeconds = 0.1;

    //==========================================================================
    // Live strips in parallel (see the top comment)

    static constexpr float defaultParallelThresholdUs = 25.0f;

    struct LiveThreadOptions
    {
        // The threads processing the live strips, the audio thread included: 1 is serial (no
        // pool), up to MBoxLivePool::maxThreads; 0 chooses automatically (getAutomaticLiveThreads)
        int m_threads { 1 };
        // The automatic serial rule: the pool is used while the live stage's work per chunk
        // exceeds this (microseconds; see the top comment); 0 uses it whenever 2 or more strips
        // are processed
        float m_parallelThresholdUs { defaultParallelThresholdUs };
    };

    // Message thread: the options the next startLivePool() uses (the threshold applies at once)
    void setLiveThreads (const LiveThreadOptions& options);
    const LiveThreadOptions& getLiveThreads() const noexcept  { return m_liveOptions; }

    // The options a new renderer starts with (1 thread unless a test run changed it: Tests/Main.cpp
    // reads MBOX_TEST_LIVE_THREADS; with 2 or more, the renderer also starts its pool at once,
    // not real-time). Before any renderer exists.
    static void setDefaultLiveThreads (const LiveThreadOptions& options);

    // The automatic thread count: min (3, performance cores - 2), at least 1 (the pre-render
    // worker and the message thread keep a core each). On Apple silicon the efficiency cores
    // aren't counted; elsewhere every physical core is (JUCE doesn't tell them apart).
    static int getAutomaticLiveThreads();

    // Starts the live pool for a device (MBoxAudioEngine, when it starts; tests): the threads the
    // options ask for, at most the workgroup's recommended parallel threads (when it says), real-
    // time threads with the buffer's period when realtime is true (high priority otherwise), each
    // joining workgroup (macOS, may be empty). With 1 thread, stops it. Not on the audio thread,
    // and never while process() runs (the device's start and stop callbacks are serialised with
    // its audio callback). stopLivePool() stops and joins the threads; the destructor does too.
    void startLivePool (int bufferSize, double sampleRate, const juce::AudioWorkgroup& workgroup, bool realtime);
    void stopLivePool();

    // The pool's threads, the audio thread included (1: serial). Any thread.
    int getLivePoolThreads() const noexcept  { return m_livePool.getNumThreads(); }
    // Workers that joined the device's audio workgroup. Any thread.
    int getLiveWorkgroupThreads() const noexcept  { return m_livePool.getWorkgroupMembers(); }
    // Tests: the pool's hooks
    MBoxLivePool& getLivePool() noexcept  { return m_livePool; }

    // Counted by the audio thread since the renderer was created (any thread, each value read
    // on its own): the live stages run (one per chunk with a live strip processed, and per chunk
    // of a flush), those run on the pool, their jobs, and the jobs the workers took
    struct LiveStats
    {
        std::uint64_t m_stages { 0 }, m_parallelStages { 0 }, m_jobs { 0 }, m_workerJobs { 0 };
    };

    LiveStats getLiveStats() const noexcept;

    //==========================================================================
    // Audio thread
    void process (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numFrames) noexcept MBOX_NONBLOCKING;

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

        // Live inputs bypassing the master: the setting, then (audio thread only) the routing
        // the gains move towards, the live sum's gains into the master and after it, and the
        // frames the fade after the master waits (the master's latency) after a switch
        std::atomic<bool> m_liveBypassesMaster { false };
        bool m_bypassing { false };
        float m_liveIntoMaster { 1.0f };
        float m_liveAfterMaster { 0.0f };
        int m_afterMasterHold { 0 };

        // Audio thread: whether the live sum is kept apart from the recorded one this segment
        bool splitsLive() const noexcept
        {
            return m_bypassing || ! juce::exactlyEqual (m_liveIntoMaster, 1.0f) || ! juce::exactlyEqual (m_liveAfterMaster, 0.0f);
        }
    };

    // A gain per frame of a chunk: m_values when set, otherwise m_constant for every frame (a
    // settled gain, which callers can apply as a scalar)
    struct GainRamp
    {
        const float* m_values { nullptr };
        float m_constant { 0.0f };

        bool isConstant() const noexcept               { return m_values == nullptr; }
        float operator[] (int frame) const noexcept    { return m_values != nullptr ? m_values[frame] : m_constant; }
    };

    bool pushCommand (CommandType type, int value = 0, std::int64_t frame = 0);
    void startPlayingFrom (std::int64_t frame) noexcept;
    void takePublishedPlayer() noexcept;
    void swapInPlayer (MBoxPlaylistPlayer* player) noexcept;
    void takeSongsOf (const MBoxPlaylistPlayer& player) noexcept;
    bool isSounding() const noexcept;
    bool sharesRunningParts (const MBoxPlaylistPlayer& player) const noexcept;
    void applySwapGain (float* const* outputs, int numOutputs, int offset, int numFrames) noexcept;
    void startFlush() noexcept;
    void startPriming() noexcept;
    void flushChains (int numFrames) noexcept;
    void publishStatus() noexcept;
    void handleCommands() noexcept;
    void startFadeOut (AfterFade action) noexcept;
    void finishFadeOut() noexcept;
    void handleSongEnd() noexcept;
    void clearDelays (const MBoxSongPlayer& song) noexcept;

    // Pre-rendering (audio thread)
    struct StemRead
    {
        const MBoxStemRings* m_rings { nullptr };   // null: nothing to read (silence)
        int m_laneSet { 0 }, m_slot { 0 };
        std::int64_t m_begin { 0 }, m_frame { 0 }, m_sourceFrame { 0 };
        int m_first { 0 }, m_last { 0 };              // the block's frames read from the post-insert lanes
        int m_sourceFirst { 0 }, m_sourceLast { 0 };  // and from the source lane
    };

    std::int64_t getStemFrame() const noexcept;
    std::int64_t getContinueFrame (const MBoxSongPlayer& song, const MBoxSongPlayer& next) const noexcept;
    std::uint32_t newTargetGeneration() noexcept;
    void beginTarget() noexcept;
    void endTarget() noexcept;
    void updateNextTarget() noexcept;
    MBoxPreRenderer::Control publishPreRender() noexcept;
    bool isWaitingForStems() noexcept;
    void countStemUnderrun() noexcept;
    StemRead locateStem (const MBoxSongPlayer::Track& track, std::int64_t frame, std::int64_t sourceFrame, int numFrames) noexcept;
    void readStem (const StemRead& stem, int lane, int numChannels, float* const* destination, int numFrames) const noexcept;

    // Live strips (see the top comment). The stage the jobs of one chunk read (written by the
    // audio thread before they start, constant until they have all finished).
    struct LiveStage
    {
        const MBoxSongPlayer* m_song { nullptr };
        const float* const* m_inputs { nullptr };
        int m_numInputs { 0 }, m_offset { 0 }, m_numFrames { 0 };
        GainRamp m_transportGain;
        bool m_capturingLive { false };
        bool m_flush { false };           // the flush after a stop (otherwise a rendered chunk)
        bool m_isCurrentSong { false };   // (the flush) the flushed song is the current one
    };

    static void runLiveJob (void* context, int job) noexcept MBOX_NONBLOCKING;
    void processLiveTrack (const MBoxSongPlayer::Track& track, size_t trackIndex) noexcept;
    void flushLiveTrack (const MBoxSongPlayer::Track& track) noexcept;
    void runLiveStage (int numJobs, int activeJobs) noexcept;
    bool shouldRunParallel (int activeJobs) noexcept;
    void joinLiveTrack (MBoxSongPlayer::Track& track, const MBoxAnalysisCapturePlan::TrackTaps* taps, float* const* outputs,
                        int numOutputs, juce::AudioBuffer<float>& busBuffers, const std::array<bool, numberOfMixBus>& soloActive,
                        int offset, int numFrames) noexcept;

    void processChunk (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                       int offset, int numFrames) noexcept;
    void renderSegment (MBoxSongPlayer& song, const float* const* inputs, int numInputs,
                        float* const* outputs, int numOutputs, int offset, int numFrames) noexcept;
    void renderClip (const MBoxSongPlayer& song, const MBoxSongPlayer::Track& track, std::int64_t from, int numFrames) noexcept;
    void mixIntoBus (MBoxSongPlayer::Track& track, juce::AudioBuffer<float>& busBuffers, int busIndex, bool soloActive,
                     GainRamp gainRamp, int numFrames, MBoxAnalysisTap* tap, int bank, int slot, int offset,
                     std::int64_t tapPosition) noexcept;
    void mixPostInserts (MBoxSongPlayer::Track& track, const float* const* source, int numChannels, juce::AudioBuffer<float>& busBuffers,
                         int busIndex, bool soloActive, GainRamp gainRamp, int numFrames, MBoxAnalysisTap* tap, int bank, int slot,
                         int offset, std::int64_t tapPosition) noexcept;
    void captureTo (MBoxAnalysisTap* tap, const float* const* channels, int numFrames, int offset, int bank, int slot,
                    std::int64_t position) noexcept;
    // The per-frame gains below return a constant ramp when the gain is settled over the chunk,
    // and otherwise fill gains (numFrames values) and return it
    GainRamp fillTransportGain (float* gains, int numFrames) noexcept;
    GainRamp fillRecordedGain (float* gains, int numFrames) noexcept;
    GainRamp fillMonitorGain (MBoxMonitorState& monitor, GainRamp transportGain, float* gains, int numFrames) noexcept;
    void addLive (float* left, float* right, int busIndex, int numFrames, float& gain, float target, int* hold) noexcept;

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

    // Pre-rendering. The workers (null: the inline path) and their options (message thread);
    // then, on the audio thread: the target it plays and the next song's (for a Continue), the
    // wait for the workers' first blocks after a jump, the frames after a player swap during
    // which a stem missing isn't counted (a joining stem), and the flush the workers follow.
    std::unique_ptr<MBoxPreRenderer> m_preRender;
    PreRenderOptions m_preRenderOptions;
    MBoxPreRenderer::Target m_target, m_nextTarget;
    std::uint32_t m_targetCounter { 0 };
    bool m_waitForStems { false };
    int m_waitedFrames { 0 };
    int m_stemGrace { 0 };
    std::uint32_t m_flushId { 0 };
    int m_flushSongIndex { -1 }, m_flushNextSong { -1 };
    std::int64_t m_flushedFrames { 0 };
    MBoxPreRenderer::Control m_signalled;     // what the workers were last woken for
    std::atomic<std::uint64_t> m_stemUnderruns { 0 };

    // Live strips in parallel: the options (message thread; the thread count also as an atomic
    // for the device's start, the threshold for the audio thread), the pool, the stage its jobs
    // read, and (audio thread) the automatic serial rule's state: whether it runs parallel, and
    // the work of a stage (a rise taken at once, a fall slowly)
    LiveThreadOptions m_liveOptions;
    std::atomic<int> m_liveThreadsWanted { 1 };
    std::atomic<float> m_parallelThresholdUs { defaultParallelThresholdUs };
    MBoxLivePool m_livePool;
    LiveStage m_liveStage;
    bool m_liveParallel { true };
    float m_liveWorkUs { 0.0f };
    std::atomic<std::uint64_t> m_liveStages { 0 }, m_liveParallelStages { 0 }, m_liveJobs { 0 }, m_liveWorkerJobs { 0 };

    // Transport, audio thread only
    TransportState m_state { TransportState::Stopped };
    int m_songIndex { 0 };
    int m_pendingSongIndex { -1 };
    std::int64_t m_position { 0 };
    float m_gain { 0.0f };
    float m_targetGain { 0.0f };
    float m_recordedGain { 0.0f };     // the recorded material's fade, towards m_targetGain
    int m_primeRemaining { 0 };         // frames of priming left after a jump (position held)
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
    juce::AudioBuffer<float> m_busBuffers;    // 2 channels per bus (the recorded sum, then the whole bus)
    juce::AudioBuffer<float> m_liveBuffers;   // 2 channels per bus: the live inputs, with a latent master or a bypass
    juce::AudioBuffer<float> m_trackBuffer;   // the current track's source
    juce::AudioBuffer<float> m_insertBuffer;  // the source after one bus's inserts
    juce::AudioBuffer<float> m_clickBuffer;
    juce::AudioBuffer<float> m_gainBuffer;    // per frame: the transport fade, the current track's gain, the recorded fade
    std::unique_ptr<MBoxClickSounds> m_clickSounds;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxRenderer)
};
