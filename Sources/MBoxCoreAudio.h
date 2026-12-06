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
// analysisCompleted, error) and m_json its data as a JSON object.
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

// The delay from a physical input to an output, in samples at m_sampleRate. Every path of the
// loaded playlist is padded to the same latency, so a live input on mix bus b is heard
// m_deviceInput + m_slotChains + m_inserts + m_masterChains[b - 1] + m_deviceOutput after it
// reaches the interface.
struct MBOX_EXPORT MBoxLatencyInfo
{
    double m_sampleRate { 0.0 };
    // As the driver reports them: converters, safety offset and one buffer each. 0 without a device.
    int m_deviceInput { 0 };
    int m_deviceOutput { 0 };
    bool m_playlistLoaded { false };    // the plugin latencies are 0 without a loaded playlist
    int m_slotChains { 0 };             // bank slot chains, padded to the longest (or the rig's budget)
    int m_inserts { 0 };                // physical track inserts, padded the same way
    std::vector<int> m_masterChains;    // one per mix bus

    // The whole input-to-output delay on a mix bus (1-based)
    int getTotalSamples (int bus) const noexcept
    {
        const auto master = bus >= 1 && bus <= (int) m_masterChains.size() ? m_masterChains[(size_t) bus - 1] : 0;
        return m_deviceInput + m_slotChains + m_inserts + master + m_deviceOutput;
    }

    double getTotalMilliseconds (int bus) const noexcept
    {
        return m_sampleRate > 0.0 ? 1000.0 * getTotalSamples (bus) / m_sampleRate : 0.0;
    }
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
    // The instrument an audio or physical track of the selected song plays: the analysis
    // measures its capture points with that instrument's profiles. Saved; audio is unaffected.
    MBoxResult setTrackInstrument (int trackId, MBoxInstrumentType instrument);
    MBoxResult setBusVolume (int bus, double volumeDb);
    MBoxResult setBusBalance (int bus, double balance);
    MBoxResult setMetronomeVolume (int bus, double volumeDb);
    // Whether the metronome plays in a bus at all (rack-wide, saved in rig.json)
    MBoxResult setMetronomeInMix (int bus, bool on);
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
    // The current input-to-output latency: the device's, and the loaded playlist's plugins'.
    // Cheap (cached values), so a UI can poll it.
    MBoxLatencyInfo getLatency() const;
    std::vector<int> getAvailableBufferSizes() const;
    // Empty names mean the type's default devices. Fails for a device that can't be opened or
    // doesn't support 44100 Hz: the previous device is then opened again (or, when even that
    // fails, the library runs without audio and emits deviceLost).
    MBoxResult setAudioDevice (const std::string& type, const std::string& inputDevice, const std::string& outputDevice);
    // On failure the previous buffer size is restored
    MBoxResult setBufferSize (int bufferSize);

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
