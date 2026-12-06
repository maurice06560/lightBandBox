#pragma once

#include "mbox_export.h"
#include "Analysis/MBoxAnalysisTypes.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Forward declarations keep JUCE out of the library's public header. These classes are only
// usable by apps that compile the library in (MBoxCoreEmbedded, the UI app).
class MBoxAudioEngine;
class MBoxPluginHost;
class MBoxSong;
namespace juce { class AudioPluginInstance; }
struct MBoxRig;
struct MBoxBank;

//==============================================================================
// The outcome of an API call. message explains a failure.
//==============================================================================
struct MBOX_EXPORT MBoxResult
{
    bool m_ok { true };
    std::string m_message;

    static MBoxResult ok()                         { return {}; }
    static MBoxResult fail (std::string message)  { return { false, std::move (message) }; }
    bool wasOk() const noexcept                    { return m_ok; }
};

//==============================================================================
// Something that happened, for the UI and the TCP clients. m_name is the event name of the
// protocol (transport, playlistLoading, playlistLoaded, songChanged, mixChanged,
// deviceChanged, deviceLost, tunerChanged, tuner, analysisState, analysisProgress,
// analysisCompleted, performance, loopbackResult, latency, error) and m_json its data as a JSON
// object.
//==============================================================================
struct MBOX_EXPORT MBoxEvent
{
    std::string m_name;
    std::string m_json;
};

struct MBOX_EXPORT MBoxTransportInfo
{
    std::string m_state { "stopped" };  // "stopped", "playing" or "paused"
    std::string m_playlist;              // the loaded playlist, empty when none
    std::string m_song;
    std::string m_position { "1.1.1.0" };
    int m_bpm { 120 };
    int m_numerator { 4 };
    int m_denominator { 4 };
    bool m_loading { false };
    float m_loadingProgress { 0.0f };    // 0 to 1 while loading
    std::string m_loadingPlaylist;       // the playlist being loaded, empty when not loading
};

struct MBOX_EXPORT MBoxDeviceInfo
{
    std::string m_type;
    std::string m_inputDevice;
    std::string m_outputDevice;
    int m_bufferSize { 0 };
    double m_sampleRate { 0.0 };
    int m_numInputs { 0 };
    int m_numOutputs { 0 };
    std::vector<std::string> m_inputNames;   // one per input channel
    std::vector<std::string> m_outputNames;  // one per output channel
};

// The delay from a physical input to an output, in samples at m_sampleRate. A live input
// carries only its own latency: on mix bus b it is heard m_deviceInput + its slot chain + its
// inserts on b + its alignment padding on b + m_masterChains[b - 1] (none when the bus's live
// inputs bypass its master) + m_deviceOutput after it reaches the interface.
// Recorded material (WAVs, clicks, MIDI, DMX) is read ahead instead, so it is heard on the
// transport position whatever the plugins: m_recordedReadAhead and m_masterAlignment are for
// information only (they cost no live latency, only a short priming after a jump).
struct MBOX_EXPORT MBoxLatencyInfo
{
    // One live input: a player of the loaded playlist (a physical track in every song)
    struct LiveInput
    {
        int m_playerId { 0 };           // the playlist player (MBoxPlaylistTrack id)
        int m_trackId { 0 };            // its physical track in the current song, 0 when none
        std::string m_name;             // the player's name
        int m_input { 0 };              // 0-based device input
        int m_slotChain { 0 };          // the bank slot chain in use at the transport position (its plugins)
        std::vector<int> m_inserts;     // its track's inserts in the current song (their plugins), one per mix bus
        int m_alignmentGroup { 0 };     // 0: none
        // Per mix bus: the padding its alignment group adds (on its slot chain and inserts), so
        // the group's members stay aligned. 0 outside a group.
        std::vector<int> m_alignmentPadding;
    };

    // A plugin chain on a live path whose latency (its plugins') exceeds m_warningThreshold: a
    // bank slot chain a live input uses (m_playerId, m_bank, m_slot), a physical track's inserts
    // in a song of the loaded playlist (m_playerId, m_song, m_trackId, m_bus), or the master
    // chain of a bus with live inputs that don't bypass it (m_bus). m_name: the bank slot's,
    // the track's or the bus's name.
    struct Warning
    {
        enum class Kind { SlotChain, Insert, Master };

        Kind m_kind { Kind::SlotChain };
        int m_playerId { 0 };
        int m_trackId { 0 };
        std::string m_song;
        int m_bus { 0 };
        int m_bank { 0 };
        int m_slot { 0 };
        std::string m_name;
        int m_latency { 0 };
    };

    double m_sampleRate { 0.0 };
    // As the driver reports them: converters, safety offset and one buffer each. 0 without a device.
    int m_deviceInput { 0 };
    int m_deviceOutput { 0 };
    bool m_playlistLoaded { false };    // the plugin latencies are 0 without a loaded playlist
    std::vector<int> m_masterChains;    // one per mix bus
    // One per mix bus: whether its live inputs bypass its master chain (MBoxCoreAudio::setLiveBypassesMaster)
    std::vector<bool> m_liveBypassesMaster;
    std::vector<LiveInput> m_liveInputs;
    int m_recordedReadAhead { 0 };      // the recorded tracks' inserts are padded to this (the rig's insert budget at least)
    int m_masterAlignment { 0 };        // the longest master chain: recorded audio is read that much further ahead
    int m_warningThreshold { 0 };       // the rig's live latency warning threshold (0: no warnings)
    std::vector<Warning> m_warnings;

    // A live input's whole input-to-output delay on a mix bus (1-based); 0 for an index out of range
    int getInputTotalSamples (size_t input, int bus) const noexcept
    {
        if (input >= m_liveInputs.size())
            return 0;

        const auto& live = m_liveInputs[input];
        return m_deviceInput + live.m_slotChain + perBus (live.m_inserts, bus) + perBus (live.m_alignmentPadding, bus)
             + getLiveMaster (bus) + m_deviceOutput;
    }

    double getInputTotalMilliseconds (size_t input, int bus) const noexcept
    {
        return toMilliseconds (getInputTotalSamples (input, bus));
    }

    // The worst live input's delay on a mix bus (1-based): without live inputs, what one with
    // no latent plugin would get (device and master chain, unless bypassed)
    int getTotalSamples (int bus) const noexcept
    {
        int total = m_deviceInput + getLiveMaster (bus) + m_deviceOutput;

        for (size_t i = 0; i < m_liveInputs.size(); ++i)
            total = getInputTotalSamples (i, bus) > total ? getInputTotalSamples (i, bus) : total;

        return total;
    }

    double getTotalMilliseconds (int bus) const noexcept
    {
        return toMilliseconds (getTotalSamples (bus));
    }

    // The master latency a live input gets on a mix bus (1-based): 0 when it bypasses the master
    int getLiveMaster (int bus) const noexcept
    {
        const auto bypassed = bus >= 1 && bus <= (int) m_liveBypassesMaster.size() && m_liveBypassesMaster[(size_t) bus - 1];
        return bypassed ? 0 : perBus (m_masterChains, bus);
    }

private:
    static int perBus (const std::vector<int>& values, int bus) noexcept
    {
        return bus >= 1 && bus <= (int) values.size() ? values[(size_t) bus - 1] : 0;
    }

    double toMilliseconds (int samples) const noexcept
    {
        return m_sampleRate > 0.0 ? 1000.0 * samples / m_sampleRate : 0.0;
    }
};

// How the audio callback keeps up, for validating a buffer size (see getPerformance()). Every
// block (device callback, or the null device's 256-frame chunks) is timed around the renderer.
// Durations in microseconds; a load is the time spent divided by the audio time processed
// (1.0: the whole buffer period, a dropout above).
struct MBOX_EXPORT MBoxPerformanceInfo
{
    bool m_device { false };            // a real device runs (false: the null device)
    double m_sampleRate { 0.0 };
    int m_bufferSize { 0 };             // what the device really runs (the null device: 256)
    int m_requestedBufferSize { 0 };    // what was asked for (saved, or 64 by default); 0 without a device
    // As the driver reports them (converters, safety offset and one buffer each). 0 without a device.
    int m_inputLatencySamples { 0 };
    int m_outputLatencySamples { 0 };
    double m_inputLatencyMs { 0.0 };
    double m_outputLatencyMs { 0.0 };

    // The last window of about one second. m_windowValid is false until the first one ends
    // (about a second after the device opened); the figures below are 0 until then.
    bool m_windowValid { false };
    double m_callbackMeanUs { 0.0 };
    double m_callbackMaxUs { 0.0 };
    double m_load { 0.0 };              // over the whole window
    double m_peakLoad { 0.0 };          // of the slowest block in the window

    // Since the device opened, or the last resetPerformance()
    double m_allTimeMaxUs { 0.0 };
    std::int64_t m_overruns { 0 };      // blocks that took longer than their own duration
    std::int64_t m_blocks { 0 };        // blocks processed
    // The driver's own xrun count; empty when the driver doesn't report one (CoreAudio and ALSA
    // don't; ASIO and WASAPI do) or without a device
    std::optional<int> m_driverXruns;
    // JUCE's AudioDeviceManager count: the driver's (when reported) plus JUCE's own estimate
    // from the callback timing. 0 without a device.
    int m_juceXruns { 0 };
    double m_cpuUsage { 0.0 };          // JUCE's AudioDeviceManager::getCpuUsage(), 0 to 1 (0 without a device)
    // MIDI messages the renderer dropped because its queue to the MIDI sender was full (since
    // startup, or the last resetPerformance())
    std::int64_t m_droppedMidi { 0 };
    // Pre-rendering: the times a recorded track on a bus wasn't rendered in time and played
    // silence for a block (since startup, or the last resetPerformance()); 0 without pre-rendering
    std::int64_t m_stemUnderruns { 0 };
    // Live strips in parallel (MBoxCoreOptions::m_liveThreads): the threads processing them now,
    // the audio thread included (1: serial), and those of them (the audio thread aside) in the
    // device's audio workgroup (macOS; 0 elsewhere and without a device). Over the last window:
    // whether the live strips mostly ran on the pool (the automatic serial rule runs light ones
    // on the audio thread alone), the share of the live stages that did (0 to 1), and the share
    // of the live jobs the pool's other threads took (0 to 1; the audio thread took the rest).
    int m_liveThreads { 1 };
    int m_liveWorkgroupThreads { 0 };
    bool m_liveParallel { false };
    double m_liveParallelShare { 0.0 };
    double m_liveWorkerShare { 0.0 };
};

// The outcome of measureLoopbackLatency(). Channels are 1-based.
struct MBOX_EXPORT MBoxLoopbackResult
{
    bool m_ok { false };
    std::string m_message;              // why it failed, or a one-line summary
    int m_outputChannel { 0 };
    int m_inputChannel { 0 };
    double m_sampleRate { 0.0 };
    int m_bufferSize { 0 };
    // Measured: from writing a sample to the output buffer to reading it back from the input
    // buffer, the whole round trip (both buffers, converters, cable). 0 when it failed.
    int m_measuredSamples { 0 };
    double m_measuredMs { 0.0 };
    // The driver's input + output latency, which the measurement checks
    int m_reportedSamples { 0 };
    double m_reportedMs { 0.0 };
    int m_differenceSamples { 0 };      // measured - reported
    double m_differenceMs { 0.0 };
    // Confidence: the correlation peak over its RMS elsewhere, in dB. Below 20 dB the
    // measurement fails. Also how many of the repetitions found the same delay (within 1 sample).
    double m_peakToNoiseDb { 0.0 };
    int m_repetitionsAgreeing { 0 };
    int m_repetitions { 0 };
};

// Which effect chain an effect call refers to. Numbers are 1-based.
struct MBOX_EXPORT MBoxEffectTarget
{
    enum class Kind { Slot, Insert, Master };

    Kind m_kind { Kind::Slot };
    int m_bank { 1 };   // Slot
    int m_slot { 1 };   // Slot
    int m_bus { 1 };    // Insert, Master
    int m_track { 1 };  // Insert: a track id of the selected song
};

struct MBOX_EXPORT MBoxEffectInfo
{
    std::string m_name;
    std::string m_manufacturer;
    bool m_bypassed { false };
    std::string m_instanceId;   // stable: it follows the effect when it moves in its chain
    std::string m_format;       // "VST3" or "AudioUnit"
    std::string m_category;     // the plugin's category ("EQ", "Dynamics"...), empty when unknown
    int m_position { 0 };       // 0-based, in processing order
    // The latency the running plugin reports now, in samples (the longest of its instances
    // when a bank slot runs on several inputs); 0 when it isn't running (playlist not loaded)
    int m_latencySamples { 0 };
};

// The current latency of a running effect chain (see MBoxCoreAudio::getEffectChainLatency)
struct MBOX_EXPORT MBoxEffectChainLatency
{
    bool m_running { false };   // false: the chain isn't running (playlist not loaded), the figures are 0
    int m_latencySamples { 0 }; // its plugins' total, as they report it now (the longest instance for a bank slot)
    int m_padding { 0 };        // the delay added to it (a recorded track's read-ahead, an alignment group)
    // Whether it is a live latency offender: on a live path (a bank slot chain, a physical
    // track's inserts, the master of a bus with live inputs that don't bypass it) with a
    // latency above the rig's warning threshold (MBoxCoreAudio::getLiveLatencyWarning)
    bool m_warning { false };
};

// A plugin parameter. Plugins only reliably expose a normalised value; m_physicalValue is set
// only when the plugin's text for the value is a number in a known unit (Hz, kHz, dB, ms, s,
// %, ratio), and is otherwise empty: never guessed.
struct MBOX_EXPORT MBoxParameterInfo
{
    std::string m_id;
    std::string m_name;
    float m_value { 0.0f };          // normalised, 0 to 1
    std::string m_text;              // the plugin's display of the value, e.g. "-3.0 dB"
    std::string m_label;             // the plugin's unit label, may be empty
    float m_defaultValue { 0.0f };   // normalised
    int m_numSteps { 0 };            // 0x7fffffff (or more) for continuous parameters
    bool m_discrete { false };
    bool m_boolean { false };
    bool m_automatable { true };
    std::vector<std::string> m_valueStrings;   // the choices of a discrete parameter, when listed
    std::optional<double> m_physicalValue;
    std::string m_physicalUnit;      // "Hz", "dB", "ms", "s", "%" or "ratio", with m_physicalValue
};

// An installed plugin that can be added to a chain (from the scanned plugin list)
struct MBOX_EXPORT MBoxAvailableEffect
{
    std::string m_name;
    std::string m_manufacturer;
    std::string m_format;
    std::string m_category;
    std::string m_identifier;
    int m_uniqueId { 0 };
    int m_numInputs { 0 }, m_numOutputs { 0 };
};

struct MBOX_EXPORT MBoxEffectPreset
{
    int m_index { 0 };
    std::string m_name;
};

struct MBOX_EXPORT MBoxCoreOptions
{
    std::string m_dataDirectory;      // empty: ONE_BOX_DATA_DIR, or <user home>/OneBox
    int m_tcpPort { -1 };             // -1: ONE_BOX_DATA_TCP_PORT, or 5050. 0: no TCP server
    bool m_openAudioDevice { true };  // false runs without audio (tests)
    // Linux only (a no-op elsewhere): locks the process's memory, current and future, into RAM
    // at startup (mlockall), so the audio thread never waits for a page fault. Needs a memlock
    // limit large enough (ulimit -l, or limits.conf); a failure is logged and startup goes on.
    bool m_lockMemory { false };
    // Pre-rendering: worker threads render the recorded tracks (WAVs and info clicks, through
    // their inserts) ahead of the playhead, so the audio callback only runs the live inputs,
    // the metronome, the masters and the mix. Mix moves stay instant (they apply after the
    // rendered audio); insert changes on a recorded track are heard m_preRenderAheadMs later.
    // false renders everything in the audio callback.
    bool m_preRender { true };
    int m_preRenderWorkers { 1 };          // 1 to 8 threads (each recorded track belongs to one)
    double m_preRenderAheadMs { 40.0 };    // how far ahead of the playhead they render (10 to 500)
    // With pre-rendering: the WAVs are memory-mapped instead of decoded into RAM, so a loaded
    // playlist holds none of its audio (the system's file cache keeps what was read lately) and
    // loads at once. Off on Windows by default: there a mapped file, and the folders holding it,
    // can't be renamed or removed while the playlist is loaded (renaming a song, removing it).
   #if defined (_WIN32)
    bool m_mapAudioFiles { false };
   #else
    bool m_mapAudioFiles { true };
   #endif
    // The threads processing the live inputs' chains (slot chains and inserts), the audio thread
    // included: 1 processes them all on the audio thread; 2 to 8 runs them side by side on a
    // real-time pool started with the device (the device's audio workgroup on macOS; MMCSS "Pro
    // Audio" on Windows; SCHED_RR on Linux when permitted), which buys headroom for heavy chains
    // at small buffers. 0 chooses: min (3, performance cores - 2), at least 1. Light live chains
    // (or fewer than 2 live inputs at work) still run on the audio thread alone; the output is the
    // same either way.
    int m_liveThreads { 0 };
};

//==============================================================================
// This class is the entry point for the dynamic library.
// All applications create a unique instance of it and interact with the audio via the
// public APIs. A second instance, in this process or another one, fails to initialise.
//
// Threads: every method must be called on the thread that created the object, which
// becomes JUCE's message thread, except quit() and the takeMasterPeak(),
// takeMetronomePeak() and takeInputPeak() meters, which any thread may call. A call from
// another thread asserts (debug builds), is logged, and a method returning MBoxResult fails
// without doing anything. The headless app calls run() on it; a JUCE app's own
// message loop already serves it. Methods never block on audio: transport and mix changes
// are queued to the audio thread, and loading a playlist happens in the background.
//
// Audio device: only 44100 Hz is supported, so a device that can't run at that rate is
// refused. When the device fails or disappears, the library keeps running without audio (the
// transport still moves), emits deviceLost, retries the saved device every few seconds and
// emits deviceChanged once it's open again.
//
// Names: playlist and song names are folder names, unique (ignoring case) and checked by
// validateItemName(). Positions in the move methods are 0-based. Bus numbers are 1-based.
//==============================================================================
class MBOX_EXPORT MBoxCoreAudio {

    public:
    explicit MBoxCoreAudio (const MBoxCoreOptions& options = {});
    ~MBoxCoreAudio();

    MBoxCoreAudio (const MBoxCoreAudio&) = delete;
    MBoxCoreAudio& operator= (const MBoxCoreAudio&) = delete;

    // Whether startup worked: the single-instance lock, loading the data folder, the audio
    // device and the TCP server. A failed device or server still leaves the rest usable.
    MBoxResult getInitialisationResult() const;

    // Runs JUCE's message loop until quit() is called. For apps without their own loop.
    void run();
    // Any thread
    void quit();

    //==========================================================================
    // Playlists and songs (saved automatically about 1 s after the last change)
    MBoxResult addPlaylist (const std::string& name);
    MBoxResult removePlaylist (const std::string& name);
    std::vector<std::string> getPlaylistNames() const;
    MBoxResult movePlaylistPosition (const std::string& name, int to);
    MBoxResult renamePlaylist (const std::string& playlistName, const std::string& newName);
    // Adds a deep copy of a playlist (songs, mixes, inserts) named newName after it, with copies
    // of its songs' files in a folder of its own
    MBoxResult copyPlaylist (const std::string& playlistName, const std::string& newName);

    MBoxResult addSong (const std::string& playlistName, const std::string& songName);
    MBoxResult removeSong (const std::string& playlistName, const std::string& songName);
    std::vector<std::string> getSongNames (const std::string& playlistName) const;
    MBoxResult moveSong (const std::string& playlistName, const std::string& songName, int to);
    MBoxResult renameSong (const std::string& playlistName, const std::string& songName, const std::string& newName);

    // Selects a song. Selecting a song of another playlist stops playback and loads that
    // playlist in the background (decoding every WAV, creating and warming up every plugin);
    // playlistLoading and playlistLoaded events report the progress. Within the loaded
    // playlist, it stops (with a fade) and moves to the song's left locator.
    MBoxResult selectSong (const std::string& playlistName, const std::string& songName);

    // Direct access to the model, for the UI. After changing a song, the rig or the banks,
    // call the matching ...Changed() method so it's saved and the loaded playlist rebuilt.
    MBoxSong* getSongInstance (const std::string& playlistName, const std::string& songName);
    MBoxRig* getRig();
    MBoxBank* getBanks();  // an array of numberOfBanks banks
    // After changing one song (its tracks, cues, locators, tempo, inserts...): saved, and only
    // that song is rebuilt in the loaded playlist (the whole playlist if it can't be done alone).
    // A change to a physical track applies to its player, so to every song of the playlist
    // (see MBoxPlaylist::applySongEdit): a physical track added becomes a player every song
    // gets, one removed is removed from every song (every song is then rebuilt, sharing the
    // running plugins). Fails, after applying the rest, when part of it can't be applied (a
    // track name another song uses, a song with no room for another track).
    MBoxResult songChanged (const std::string& playlistName, const std::string& songName);
    // After changing only a song's metronome state: saved and applied live, without a rebuild
    MBoxResult metronomeChanged (const std::string& playlistName, const std::string& songName);
    MBoxResult rigChanged();
    MBoxResult banksChanged();
    MBoxAudioEngine* getAudioEngine();
    MBoxPluginHost* getPluginHost();

    // Copies a WAV (44100 Hz, 16-bit stereo) into the song's media folder, so the data folder
    // holds every file it plays, and makes it the file of an audio track. A different file with
    // the same name already there is kept: the copy gets a new name. Fails, copying nothing,
    // when the file isn't supported or the track isn't an audio track.
    MBoxResult importAudioFile (const std::string& playlistName, const std::string& songName, int trackId,
                                const std::string& filePath);

    // Writes the data folder now
    MBoxResult save();

    //==========================================================================
    // Transport
    MBoxResult play();
    MBoxResult pause();
    MBoxResult stop();
    // Plays the selected song from a position "bar.beat.division.tick" (with the count-in when
    // it's the left locator); while playing, fades out first, then jumps there
    MBoxResult playFrom (const std::string& position);
    MBoxTransportInfo getTransportInfo() const;

    //==========================================================================
    // Mixing, for the selected song. Volumes in dB, balances from -1 to +1.
    MBoxResult setTrackVolume (int bus, int trackId, double volumeDb);
    MBoxResult setTrackBalance (int bus, int trackId, double balance);
    MBoxResult setTrackMute (int bus, int trackId, bool mute);
    MBoxResult setTrackSolo (int bus, int trackId, bool solo);
    // A physical track is one song's view of a player of the playlist: its input, DI output,
    // monitoring, instrument and name are the player's, the same in every song of the playlist.
    // These set them for the player of a physical track of the selected song.
    //
    // Input monitoring (in every bus): the input is also heard while the transport is stopped
    // or paused, through the slot at the transport position. Saved, and applied live. Fails for
    // a track that isn't a physical track.
    MBoxResult setTrackMonitor (int trackId, bool on);
    // The device input (1-based) the player is plugged into. Saved, and applied live with a
    // short crossfade: no rebuild. Fails for a track that isn't a physical track.
    MBoxResult setTrackInput (int trackId, int input);
    // The device output (1-based, 0 for none) the player's DI goes to, after its bank slot.
    // Saved, and applied live with a short crossfade: no rebuild.
    MBoxResult setTrackDIOutput (int trackId, int output);
    // The player's alignment group, 0 for none (1 to maxAlignmentGroups). The live inputs of one
    // group stay sample-aligned with each other on every bus (two microphones on one source, a
    // DI and a microphone): each member's path (slot chain plus inserts) is padded to the
    // group's longest on that bus, over every slot the members can switch to and every song,
    // so a member pays the group's worst latency. Saved; the loaded playlist is rebuilt in
    // full (a short fade when audio sounds). Fails for a track that isn't a physical track, or
    // while an analysis prepares or captures.
    MBoxResult setTrackAlignmentGroup (int trackId, int group);
    // The instrument an audio or physical track of the selected song plays: the analysis
    // measures its capture points with that instrument's profiles. Saved; audio is unaffected.
    MBoxResult setTrackInstrument (int trackId, MBoxInstrumentType instrument);
    MBoxResult setBusVolume (int bus, double volumeDb);
    MBoxResult setBusBalance (int bus, double balance);
    MBoxResult setMetronomeVolume (int bus, double volumeDb);
    // Whether the metronome plays in a bus at all (rack-wide, saved in rig.json)
    MBoxResult setMetronomeInMix (int bus, bool on);
    // Whether a bus's live inputs bypass its master chain (rack-wide, saved in rig.json; off by
    // default). For in-ear mixes with a latent master (a limiter's look-ahead, a linear-phase
    // EQ): the master chain then processes the recorded material only (WAVs, clicks, the
    // metronome), and the live inputs join after it, so they get none of its latency AND none of
    // its processing (no limiting, no EQ of the master); they still get the master volume and
    // balance. Recorded material stays on the transport position. Applied live with a 10 ms
    // crossfade, no rebuild. Fails during an analysis capture.
    MBoxResult setLiveBypassesMaster (int bus, bool bypass);
    bool getLiveBypassesMaster (int bus) const;
    // "off", "fourCountdownOnly" or "on", for the selected song
    MBoxResult setMetronomeState (const std::string& state);
    // The selected song's mix of one bus, as a JSON array of
    // {trackId, name, type, volume, balance, mute, solo}, plus monitor for physical tracks
    std::string getMixJson (int bus) const;

    // Meters: the highest sample level (linear, 1.0 = full scale) since the previous call, of a
    // track of the selected song in a bus, of a bus's output, and of the metronome in a bus.
    // 0 when silent or unknown. Call regularly (a UI timer): each call resets the peak.
    // takeMasterPeak, takeMetronomePeak and takeInputPeak may be called from any thread.
    float takeTrackPeak (int bus, int trackId);
    float takeMasterPeak (int bus);
    float takeMetronomePeak (int bus);
    // The raw level of a device input (1-based), the DI signal before any treatment (slot
    // chain, mix, transport), whether playing or not, and even while the tuner takes it.
    // Same units and reset as above; 0 for an input the device doesn't have.
    float takeInputPeak (int input);

    //==========================================================================
    // Effects. Parameter calls need the playlist to be loaded, since they act on the running
    // plugins; the new values are saved in the data folder.
    std::vector<MBoxEffectInfo> getEffects (const MBoxEffectTarget& target) const;
    std::vector<MBoxParameterInfo> getEffectParameters (const MBoxEffectTarget& target, int effectIndex) const;
    MBoxResult setEffectParameter (const MBoxEffectTarget& target, int effectIndex, const std::string& parameterId, float value);
    MBoxResult setEffectBypass (const MBoxEffectTarget& target, int effectIndex, bool bypassed);
    // Several parameters of one effect at once, saved once
    MBoxResult setEffectParameters (const MBoxEffectTarget& target, int effectIndex,
                                    const std::vector<std::pair<std::string, float>>& values);
    // The index of the effect with an instance id in a chain, -1 when it isn't there
    int findEffect (const MBoxEffectTarget& target, const std::string& instanceId) const;
    // A chain's current latency (its running plugins', as they report it now: a change made in
    // a plugin shows at once) and whether it is a live latency offender. Not running (the
    // playlist isn't loaded): m_running false. Inserts are the selected song's.
    MBoxEffectChainLatency getEffectChainLatency (const MBoxEffectTarget& target) const;

    // The installed plugins (the scanned list), for adding effects
    std::vector<MBoxAvailableEffect> getAvailableEffects() const;
    // Structural changes of a chain (the selected song's inserts, a master chain or a bank
    // slot). They rebuild what plays the chain, so they are refused while the transport plays
    // or an analysis captures (spec §18.4). addEffect finds the plugin by format, name and
    // manufacturer (and unique id when not 0) in the scanned list; position -1 appends.
    // instanceId receives the new effect's id.
    MBoxResult addEffect (const MBoxEffectTarget& target, const MBoxAvailableEffect& plugin, int position = -1,
                          std::string* instanceId = nullptr);
    MBoxResult removeEffect (const MBoxEffectTarget& target, int effectIndex);
    MBoxResult moveEffect (const MBoxEffectTarget& target, int effectIndex, int newPosition);
    // The plugin's own programs (many VST3s have none: the list is then empty)
    std::vector<MBoxEffectPreset> getEffectPresets (const MBoxEffectTarget& target, int effectIndex) const;
    MBoxResult loadEffectPreset (const MBoxEffectTarget& target, int effectIndex, int presetIndex);

    // Scans the installed plugins and saves the list (slow, blocking, UI only). The plugins load
    // in a worker process, so the app must run one: see Plugins/MBoxPluginScanner.h.
    MBoxResult scanForPlugins();

    // For plugin editors (embedded apps only): the running instances of an effect, the one to
    // show first. A bank slot used on several inputs runs one instance per input. Empty when
    // the effect doesn't run (its playlist isn't loaded). Inserts are the selected song's.
    // The instances are replaced whenever the loaded playlist is rebuilt (playlistLoaded event).
    std::vector<juce::AudioPluginInstance*> getRunningPlugins (const MBoxEffectTarget& target, int effectIndex);
    // Tells the library a plugin's settings were changed in its editor: its state is copied
    // into the model (and to its other running instances) before the next save or rebuild.
    // For an effect that isn't running, set MBoxEffect::m_state in the model first.
    MBoxResult effectChanged (const MBoxEffectTarget& target, int effectIndex);

    //==========================================================================
    // Audio devices. A selected device and buffer size are saved and reopened at startup.
    std::vector<std::string> getAvailableDeviceTypes() const;
    std::vector<std::string> getAvailableDeviceNames (const std::string& type, bool forInput) const;
    MBoxDeviceInfo getCurrentDevice() const;
    // The current input-to-output latency: the device's, and per live input of the loaded
    // playlist its own plugins' (its slot chain at the transport position and its inserts in the
    // current song), its alignment padding and its bus's master (unless bypassed), with the live
    // latency warnings. Cheap (no rebuild; plugin latencies as they report them now, so a live
    // chain's latency change shows at once), so a UI can poll it. A latency event carries the
    // same figures whenever one of them changes (at most 4 times per second).
    MBoxLatencyInfo getLatency() const;
    // The live latency warning threshold in samples (rack-wide, saved in rig.json; 32 by
    // default, 0 disables the warnings, at most MBoxRig::maxLiveLatencyWarning): a chain on a
    // live path whose plugins' latency exceeds it is listed in MBoxLatencyInfo::m_warnings and
    // logged once when it appears. No rebuild.
    MBoxResult setLiveLatencyWarning (int samples);
    int getLiveLatencyWarning() const;
    std::vector<int> getAvailableBufferSizes() const;
    // Empty names mean the type's default devices. Fails for a device that can't be opened or
    // doesn't support 44100 Hz: the previous device is then opened again (or, when even that
    // fails, the library runs without audio and emits deviceLost).
    MBoxResult setAudioDevice (const std::string& type, const std::string& inputDevice, const std::string& outputDevice);
    // On failure the previous buffer size is restored
    MBoxResult setBufferSize (int bufferSize);

    //==========================================================================
    // Performance and latency measurement
    //
    // The audio callback's timing, xruns and the device's real settings. Cheap (atomics read),
    // so a UI can poll it. performance events carry the same figures about once a second, and
    // at once when the overrun or xrun count grows.
    MBoxPerformanceInfo getPerformance() const;
    // Restarts the figures counted since the device opened (all-time maximum, overruns, blocks,
    // xruns). The window figures carry on.
    MBoxResult resetPerformance();

    // Measures the real round trip from a device output to a device input (1-based), which the
    // user has patched together with a cable: a burst at about -12 dBFS plays on the output
    // four times over one second (the output's other sound is replaced meanwhile), the input
    // is recorded, and the delay found by cross-correlation. Fails at once when no real device
    // is open, the transport isn't stopped, an analysis captures, a channel doesn't exist, or
    // a measurement already runs. Otherwise the outcome arrives about a second later on the
    // message thread: as a loopbackResult event, and through onResult when given. It fails
    // ("No signal found") without a clear signal within about 2 s, and when the transport
    // starts or the device restarts meanwhile.
    MBoxResult measureLoopbackLatency (int outputChannel, int inputChannel,
                                       std::function<void (const MBoxLoopbackResult&)> onResult = {});
    bool isMeasuringLoopbackLatency() const;

    //==========================================================================
    // MIDI and DMX tracks (edited through getSongInstance(), like the other tracks). MIDI
    // tracks send to a MIDI output device by name; DMX tracks are sent to the outputs set in
    // the rig (MBoxRig::m_dmx, then rigChanged()).
    //
    // The MIDI output devices connected now
    std::vector<std::string> getMidiOutputNames() const;
    // The latest lighting state sent of a universe (1 to maxDmxUniverses): 512 values, or
    // empty for an invalid universe
    std::vector<std::uint8_t> getDmxUniverse (int universe) const;

    //==========================================================================
    // Tuner. While it's on, one device input (1-based) goes to the tuner only: it is silent for
    // every track (their live chains and DI outputs), playing or not, until the tuner is off.
    // tuner events report its pitch about 20 times per second while there is one, then once
    // with frequency 0 when it's lost. tunerChanged events report it being switched on or off
    // and its input changing. The tuner isn't saved: it's off at startup.
    //
    // Switches it on, on the last selected input (input 1 at first, or when the device no
    // longer has that input)
    MBoxResult setTunerOn();
    MBoxResult setTunerOff();
    // Changes the tuner's input. Fails when the tuner is off or the device has no such input.
    MBoxResult selectTunerInput (int input);
    bool isTunerOn() const;
    // 1-based. While the tuner is off: the input setTunerOn() will use.
    int getTunerInput() const;

    //==========================================================================
    // Audio analysis (Docs/AnalysisEnginePlan.md). Measurements of the live signal at chosen
    // capture points, over a range of a song, saved in <data folder>/analysis.db with every
    // past session. Audio is never recorded: only the measurements are kept.
    //
    // Workflow: configure the song (range, taps and their profiles), arm it with
    // setAnalysisEnabled(true), then play() (or startAnalysis()): playback starts at the range
    // start (after a count-in when the metronome plays one), stops by itself at the range end
    // and waits paused at its start, while the measurements are computed and saved.
    // analysisState, analysisProgress and analysisCompleted events follow the session. Any
    // transport command during the capture cancels it.
    //
    // While a session prepares or captures, changes to what is heard (rebuilds, devices,
    // effects, the tuner) are refused, and so are configuration changes until it completes.
    // When analysis.db couldn't be opened, every method here fails (and the rest works).

    // Profiles: built-in ones for common instruments, and user ones. Updating one adds a
    // version: sessions keep pointing at the version they used.
    std::vector<MBoxAnalysisProfile> getAnalysisProfiles() const;
    std::optional<MBoxAnalysisProfile> getAnalysisProfile (std::int64_t profileId, int version = 0) const;
    std::vector<MBoxAnalysisProfile> getApplicableAnalysisProfiles (MBoxInstrumentType instrument, MBoxAnalysisPoint point) const;
    MBoxResult createAnalysisProfile (MBoxAnalysisProfile& profile);
    MBoxResult updateAnalysisProfile (MBoxAnalysisProfile& profile);

    // A song's configuration; a default one (not saved yet, id 0) when it has none
    MBoxAnalysisConfiguration getAnalysisConfiguration (const std::string& playlistName, const std::string& songName) const;
    // Saves it (validated against the song: tracks, points, buses, profiles, positions)
    MBoxResult setAnalysisConfiguration (MBoxAnalysisConfiguration& configuration);
    MBoxResult setAnalysisRange (const std::string& playlistName, const std::string& songName,
                                 const std::string& start, const std::string& end);
    // Replaces the song's configuration with the default one (keeping its id, name and the ids
    // of the capture points it keeps): the taps of bus 1 with their tracks' instruments, the
    // masking pairs, the locators as range. Disarms the song. Refused while an analysis runs.
    MBoxResult resetAnalysisConfiguration (const std::string& playlistName, const std::string& songName);
    // Every capture point the song offers, with default profiles (not a configuration)
    std::vector<MBoxAnalysisTapConfiguration> getAvailableAnalysisTaps (const std::string& playlistName, const std::string& songName) const;
    // Sets a tap's instrument and profile (profileId 0: the instrument's built-in profile for
    // that point). The configuration is saved first if it wasn't.
    MBoxResult setAnalysisTapProfile (const std::string& playlistName, const std::string& songName, std::int64_t tapId,
                                      MBoxInstrumentType instrument, std::int64_t profileId = 0, int profileVersion = 0);
    MBoxResult setAnalysisTapEnabled (const std::string& playlistName, const std::string& songName, std::int64_t tapId, bool enabled);
    // Arms (or disarms) the selected song: its next play() runs the analysis
    MBoxResult setAnalysisEnabled (bool enabled);
    bool isAnalysisEnabled() const;

    // Starts the selected song's analysis now (the same path as play() when armed)
    MBoxResult startAnalysis();
    MBoxResult cancelAnalysis();
    MBoxAnalysisProgress getAnalysisProgress() const;

    // History and results, newest session first
    std::vector<MBoxAnalysisSessionInfo> getAnalysisSessions (const std::string& playlistName, const std::string& songName) const;
    std::optional<MBoxAnalysisSessionInfo> getAnalysisSession (std::int64_t sessionId) const;
    // The tap results of a session, with their complete-range summaries (no frames)
    std::vector<MBoxAnalysisResult> getAnalysisResults (std::int64_t sessionId, const MBoxAnalysisResultFilter& filter = {}) const;
    std::optional<MBoxAnalysisResult> getAnalysisResult (std::int64_t resultId, const MBoxAnalysisResultFilter& filter = {}) const;
    // A result's frames in time order, paged (total: how many match without paging)
    std::vector<MBoxAnalysisFrame> getAnalysisFrames (std::int64_t resultId, const MBoxAnalysisFrameQuery& query = {},
                                                      int* total = nullptr) const;
    std::optional<MBoxSpectrumMeasurement> getAnalysisSpectrum (std::int64_t spectrumId) const;
    std::vector<MBoxCrossTrackAnalysisResult> getCrossTrackResults (std::int64_t sessionId) const;
    MBoxResult deleteAnalysisSession (std::int64_t sessionId);

    //==========================================================================
    // Events, called on the message thread. Returns an id for removeEventListener.
    int addEventListener (std::function<void (const MBoxEvent&)> listener);
    void removeEventListener (int listenerId);

    private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
