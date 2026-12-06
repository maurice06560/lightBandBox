#include "MBoxCoreAudio.h"
#include "Analysis/MBoxAnalysisJson.h"
#include "Analysis/MBoxAnalyzer.h"
#include "Audio/MBoxAudioEngine.h"
#include "Audio/MBoxDmxSender.h"
#include "Audio/MBoxMidiSender.h"
#include "Audio/MBoxTuner.h"
#include "Persistence/MBoxAnalysisDatabase.h"
#include "Persistence/MBoxStorage.h"
#include "Plugins/MBoxPluginHost.h"
#include "TCPServer/MBoxServer.h"

#include <juce_events/juce_events.h>

#include <map>
#include <set>

#if JUCE_LINUX
 #include <cerrno>
 #include <cstring>
 #include <sys/mman.h>
#endif

#if JUCE_MAC
namespace juce
{
    // Defined in juce_events (juce_MessageManager_mac.mm). JUCE's own app wrapper calls it;
    // a library has to, or [NSApp run] has no application to run.
    void initialiseNSApplication();
}
#endif

namespace
{
    // Only one MBoxCoreAudio per process; InterProcessLock covers other processes
    std::atomic<bool> instanceExists { false };

    constexpr int timerIntervalMs = 50;     // events at most 20 times per second
    constexpr int saveDelayMs = 1000;       // save this long after the last change
    constexpr int deviceRetryMs = 3000;     // a lost device is reopened this often (it scans the devices)
    constexpr int loaderShutdownTimeoutMs = 30000;
    constexpr int performanceIntervalMs = 1000;   // performance events, unless overruns or xruns grow
    constexpr int latencyIntervalMs = 250;        // latency events at most this often

    // Whether the caller is on the message thread: the thread that created MBoxCoreAudio, which
    // every method but a few documented ones needs. Asserts, and logs the first time, otherwise.
    bool isOnApiThread (const char* method)
    {
        if (juce::MessageManager::existsAndIsCurrentThread())
            return true;

        static std::atomic<bool> logged { false };

        if (! logged.exchange (true))
            juce::Logger::writeToLog (juce::String ("MBoxCoreAudio: ") + method
                                      + " called from another thread than the one that created MBoxCoreAudio");

        jassertfalse;
        return false;
    }

    // One line at the top of each public method: methods returning MBoxResult fail when called
    // from another thread; the others only assert (see isOnApiThread)
    #define MBOX_REQUIRE_API_THREAD() \
        if (! isOnApiThread (__func__)) \
            return MBoxResult::fail (std::string (__func__) + " must be called on the thread that created MBoxCoreAudio")

    #define MBOX_CHECK_API_THREAD()  isOnApiThread (__func__)

    MBoxResult toResult (const juce::Result& result)
    {
        return result.wasOk() ? MBoxResult::ok() : MBoxResult::fail (result.getErrorMessage().toStdString());
    }

    juce::var makeObject()  { return juce::var (new juce::DynamicObject()); }

    void set (juce::var& object, const juce::Identifier& name, const juce::var& value)
    {
        object.getDynamicObject()->setProperty (name, value);
    }

    std::string toCompactJson (const juce::var& value)
    {
        return juce::JSON::toString (value, juce::JSON::FormatOptions {}.withSpacing (juce::JSON::Spacing::none)).toStdString();
    }

    std::vector<std::string> toStdStrings (const juce::StringArray& strings)
    {
        std::vector<std::string> result;

        for (const auto& string : strings)
            result.push_back (string.toStdString());

        return result;
    }

    constexpr const char* analysisBlocksChanges = "An analysis is capturing: wait for it to finish, or cancel it";

    // startLoad's changedSong for "every song changed" (a song name can't contain '*')
    const juce::String allSongsChanged { "*" };

    // The highest device input or output number a player can use
    constexpr int maxDeviceChannels = 256;

    // A fingerprint of a plugin state (FNV-1a, 64 bits), to tell whether two sessions used the
    // same settings without storing the state itself
    juce::String stateHash (const juce::MemoryBlock& state)
    {
        std::uint64_t hash = 14695981039346656037ull;

        for (size_t i = 0; i < state.getSize(); ++i)
            hash = (hash ^ (std::uint8_t) state[i]) * 1099511628211ull;

        return "fnv1a64:" + juce::String::toHexString ((juce::int64) hash);
    }

    // An effect as recorded in an analysis session: its identity and a fingerprint of its state
    juce::var effectsSnapshot (const std::vector<MBoxEffect>& effects)
    {
        juce::Array<juce::var> list;

        for (const auto& effect : effects)
        {
            auto entry = makeObject();
            set (entry, "instanceId", effect.m_instanceId);
            set (entry, "name", effect.m_name);
            set (entry, "manufacturer", effect.m_manufacturer);
            set (entry, "format", effect.m_format);
            set (entry, "version", effect.m_version);
            set (entry, "uniqueId", effect.m_uniqueId);
            set (entry, "bypassed", effect.m_bypassed);
            set (entry, "stateHash", stateHash (effect.m_state));
            list.add (entry);
        }

        return list;
    }

    // A physical value from a plugin's text for a parameter, when it is a number in a known unit
    std::pair<std::optional<double>, std::string> physicalValueOf (const juce::String& text, const juce::String& label)
    {
        const auto trimmed = text.trim();
        const auto unitText = (label.isNotEmpty() ? label : trimmed.fromLastOccurrenceOf (" ", false, false)).trim().toLowerCase();
        const auto numberText = trimmed.upToFirstOccurrenceOf (" ", false, false).retainCharacters ("+-.0123456789eE");

        if (numberText.isEmpty() || ! numberText.containsAnyOf ("0123456789") || ! std::isfinite (numberText.getDoubleValue()))
            return {};

        auto value = numberText.getDoubleValue();
        std::string unit;

        if (unitText == "hz")                         unit = "Hz";
        else if (unitText == "khz")                   { unit = "Hz"; value *= 1000.0; }
        else if (unitText == "db")                    unit = "dB";
        else if (unitText == "ms")                    unit = "ms";
        else if (unitText == "s" || unitText == "sec") unit = "s";
        else if (unitText == "%")                     unit = "%";
        else if (unitText == ":1")                    unit = "ratio";
        else                                          return {};

        return { value, unit };
    }

    // After a song or playlist folder is renamed, moves the WAV paths inside it along
    void rebaseAudioFiles (MBoxSong& song, const juce::File& oldDirectory, const juce::File& newDirectory)
    {
        for (const auto& track : song.getTracks())
        {
            auto* audio = dynamic_cast<MBoxAudioTrack*> (track.get());

            if (audio != nullptr && audio->getFilename().isAChildOf (oldDirectory))
                audio->setFilename (newDirectory.getChildFile (audio->getFilename().getRelativePathFrom (oldDirectory)),
                                    audio->getLengthInFrames());
        }
    }
}

//==============================================================================
// The implementation, kept out of the public header so it stays free of JUCE types.
// It holds the members of the diagram (playlists, audio engine, server, storage) plus the
// loading, saving and event state.
//==============================================================================
struct MBoxCoreAudio::Impl final : private juce::Timer
{
    Impl (MBoxCoreAudio& owner, const MBoxCoreOptions& options);
    ~Impl() override;

    // An effect changed over TCP, whose plugin state is saved at the next save
    struct TouchedEffect
    {
        MBoxEffectTarget m_target;
        int m_effectIndex;
        juce::String m_playlist, m_song;  // the song an insert belongs to
    };

    //==========================================================================
    void timerCallback() override;
    void reportStatus();
    void markDirty();
    juce::Result doSave();
    void captureTouchedEffectStates();
    void emit (const char* name, const juce::var& data);
    void updateTuner();
    void emitTunerChanged();

    // A performance event every performanceIntervalMs, and at once when overruns or xruns grow
    void reportPerformance();
    // Ends the loopback measurement when the transport starts, and reports its outcome
    void updateLoopback();
    // A latency event when a figure of getLatency() changed (at most every latencyIntervalMs),
    // and a log line for each live latency offender that appeared
    void reportLatency();
    // The live latency offenders of a running player (see MBoxLatencyInfo::Warning), none when
    // the rig's threshold is 0
    std::vector<MBoxLatencyInfo::Warning> findLatencyWarnings (const MBoxPlaylistPlayer& player) const;

    // Audio device loss: the engine runs the null device; the saved device is reopened
    // every deviceRetryMs from the timer
    void deviceLost (const juce::String& reason);
    void retryLostDevice();
    void emitDeviceChanged();

    MBoxPlaylist* findPlaylist (const juce::String& name) const;
    MBoxSong* getSelectedSong() const;
    MBoxSongPlayer* getRuntimeSong (const juce::String& songName) const;
    MBoxRenderer& getRenderer() const  { return m_audioEngine->getRenderer(); }

    void startLoad (const juce::String& playlistName, const juce::String& songName, bool reselect,
                    const juce::String& changedSong = {});
    void finishLoad (int generation, std::unique_ptr<MBoxPlaylistPlayer> player, const juce::String& error);
    void rebuildIfLoaded (const juce::String& playlistName);
    void rebuildSongIfLoaded (const juce::String& playlistName, const juce::String& songName);
    void pushMetronomeStates();
    void pushPlayerSettings();
    // The selected song's physical track trackId and its player, or an error
    MBoxResult findSelectedPlayer (int trackId, MBoxPlaylist*& playlist, MBoxPhysicalTrack*& track);
    void pushTrackMixes();
    void unloadPlaylist();
    void pushBusToRenderer (int bus);
    void pushDmxSettings();

    std::vector<MBoxEffect>* getModelEffects (const MBoxEffectTarget& target, const juce::String& playlist, const juce::String& song);
    std::vector<MBoxEffectChain*> getRuntimeChains (const MBoxEffectTarget& target, const juce::String& song) const;

    MBoxResult changeTrackMix (int bus, int trackId, const std::function<void (MBoxTrackMix&)>& change);
    MBoxResult changeBus (int bus, const std::function<void (MBoxMixBus&)>& change);

    // Analysis
    bool audioChangesBlocked() const  { return m_analyzer != nullptr && m_analyzer->blocksAudioChanges(); }
    bool analysisAvailable() const    { return m_analysisDatabase != nullptr && m_analysisDatabase->isOpen() && m_analyzer != nullptr; }
    MBoxResult analysisUnavailable() const;
    void syncAnalysisNames (const juce::Result& result, const juce::String& what);
    MBoxResult validateAnalysisConfiguration (MBoxAnalysisConfiguration& configuration);
    std::optional<MBoxAnalysisConfiguration> loadAnalysisConfiguration (const juce::String& playlist, const juce::String& song,
                                                                       bool createDefault);
    bool isSelectedSongArmed();
    juce::String makeProcessingSnapshot (const MBoxSong& song) const;
    MBoxResult structuralEffectChange (const MBoxEffectTarget& target, const std::function<MBoxResult (std::vector<MBoxEffect>&)>& change);

    //==========================================================================
    MBoxCoreAudio& m_owner;

    // Starts JUCE's MessageManager, which the AudioDeviceManager needs. Must outlive everything below
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> m_juceInitialiser;
    std::unique_ptr<juce::InterProcessLock> m_instanceLock;
    bool m_ownsInstance { false };
    juce::StringArray m_initialisationErrors;
    bool m_readOnly { false };  // set when the data folder failed to load, so it's never overwritten

    std::unique_ptr<MBoxStorage> m_storage;
    std::unique_ptr<MBoxAnalysisDatabase> m_analysisDatabase;   // null or closed: analysis disabled
    juce::String m_analysisError;
    std::vector<std::unique_ptr<MBoxPlaylist>> m_playlists;
    MBoxRig m_rig;
    MBoxBanks m_banks;
    std::unique_ptr<MBoxPluginHost> m_pluginHost;
    MBoxAudioClipCache m_clipCache;

    // Audio engine
    std::unique_ptr<MBoxAudioEngine> m_audioEngine;
    std::unique_ptr<MBoxMidiSender> m_midiSender;  // after the engine: they read its renderer
    std::unique_ptr<MBoxDmxSender> m_dmxSender;
    std::unique_ptr<MBoxAnalyzer> m_analyzer;    // shut down before the engine stops, freed after
    std::unique_ptr<MBoxServer> m_server;
    juce::ThreadPool m_loader { juce::ThreadPoolOptions {}.withNumberOfThreads (1).withThreadName ("MBox loader") };

    // Audio device loss
    bool m_retryLostDevice { false };        // once a real device was asked for (not in tests)
    juce::uint32 m_lastDeviceRetryMs { 0 };

    // Selection and loading
    juce::String m_loadedPlaylist, m_selectedSong;
    bool m_loading { false };
    juce::String m_loadingPlaylist, m_loadingSong;
    bool m_reselectAfterLoad { true };
    std::atomic<int> m_loadGeneration { 0 };
    std::atomic<float> m_loadProgress { 0.0f };
    float m_reportedProgress { -1.0f };

    // Saving
    bool m_dirty { false };
    juce::uint32 m_lastChangeMs { 0 };
    std::vector<TouchedEffect> m_touchedEffects;

    // Tuner (its input 1-based)
    MBoxTuner m_tuner;
    bool m_tunerOn { false };
    int m_tunerInput { 1 };

    // Performance events and the loopback measurement
    juce::uint32 m_lastPerformanceMs { 0 };
    std::int64_t m_lastOverruns { 0 };
    int m_lastDriverXruns { 0 }, m_lastJuceXruns { 0 };
    std::function<void (const MBoxLoopbackResult&)> m_onLoopbackResult;
    std::uint64_t m_droppedMidiBase { 0 };      // the renderer's count at the last resetPerformance()
    std::int64_t m_lastDroppedMidi { 0 };
    std::uint64_t m_stemUnderrunBase { 0 };     // the renderer's count at the last resetPerformance()
    std::int64_t m_lastStemUnderruns { 0 };

    // Latency events and offender logging
    std::string m_lastLatencyJson;
    juce::uint32 m_lastLatencyMs { 0 };
    std::set<juce::String> m_loggedOffenders;

    // Events
    std::map<int, std::function<void (const MBoxEvent&)>> m_listeners;
    int m_nextListenerId { 1 };
    MBoxRenderer::Status m_lastStatus;
    juce::String m_lastPosition;

    JUCE_DECLARE_WEAK_REFERENCEABLE (Impl)
};

//==============================================================================
// Startup: single instance, data folder, plugin list, audio engine, TCP server
//==============================================================================
MBoxCoreAudio::Impl::Impl (MBoxCoreAudio& owner, const MBoxCoreOptions& options)
    : m_owner (owner),
      m_juceInitialiser (std::make_unique<juce::ScopedJuceInitialiser_GUI>())
{
    // These always exist, so every method works even when startup fails below
    const auto dataDirectory = options.m_dataDirectory.empty() ? MBoxStorage::getDefaultDataDirectory()
                                                               : juce::File (options.m_dataDirectory);
    m_storage = std::make_unique<MBoxStorage> (dataDirectory);
    m_pluginHost = std::make_unique<MBoxPluginHost> (dataDirectory.getChildFile ("plugins.xml"));
    m_audioEngine = std::make_unique<MBoxAudioEngine>();

    // Before the device (or the null device) starts and before any player is published
    if (options.m_preRender)
    {
        MBoxRenderer::PreRenderOptions preRender;
        preRender.m_mode = MBoxRenderer::PreRenderMode::Threads;
        preRender.m_workers = juce::jlimit (1, MBoxPreRenderer::maxWorkers, options.m_preRenderWorkers);
        preRender.m_aheadSeconds = juce::jlimit (10.0, 500.0, options.m_preRenderAheadMs) / 1000.0;
        m_audioEngine->getRenderer().setPreRender (preRender);

        // Only the workers read the samples then: mapped pages are never touched by the audio thread
        m_clipCache.setMapFiles (options.m_mapAudioFiles);
    }
    else
    {
        m_audioEngine->getRenderer().setPreRender ({});
    }

    // The live strips' threads: the pool starts with the device (or the null device)
    MBoxRenderer::LiveThreadOptions liveThreads;
    liveThreads.m_threads = juce::jlimit (0, MBoxLivePool::maxThreads, options.m_liveThreads);
    m_audioEngine->getRenderer().setLiveThreads (liveThreads);

    m_midiSender = std::make_unique<MBoxMidiSender> (m_audioEngine->getRenderer());
    m_dmxSender = std::make_unique<MBoxDmxSender> (m_audioEngine->getRenderer());
    m_banks = createDefaultBanks();

    // A second instance stays inert: no data, no device, no server, never saves
    auto failStartup = [this] (const juce::String& message)
    {
        m_initialisationErrors.add (message);
        m_readOnly = true;
        m_audioEngine->startWithoutDevice();
        startTimer (timerIntervalMs);
    };

    if (instanceExists.exchange (true))
    {
        failStartup ("Another MBoxCoreAudio already exists in this process");
        return;
    }

    m_ownsInstance = true;
    m_instanceLock = std::make_unique<juce::InterProcessLock> ("MBoxCoreAudio");

    if (! m_instanceLock->enter (0))
    {
        m_instanceLock.reset();
        failStartup ("Another application is already running MBoxCoreAudio");
        return;
    }

    if (options.m_lockMemory)
    {
       #if JUCE_LINUX
        // Keeps every page in RAM (now and later), so the audio thread never waits for a page fault
        if (mlockall (MCL_CURRENT | MCL_FUTURE) == 0)
            juce::Logger::writeToLog ("MBoxCoreAudio: memory locked (mlockall)");
        else
            juce::Logger::writeToLog ("MBoxCoreAudio: mlockall failed (" + juce::String (std::strerror (errno))
                                      + "): raise the memlock limit (ulimit -l). Running with unlocked memory");
       #else
        juce::Logger::writeToLog ("MBoxCoreAudio: m_lockMemory is only supported on Linux: ignored");
       #endif
    }

    dataDirectory.createDirectory();

    if (const auto result = m_storage->load (m_playlists, m_rig, m_banks); result.failed())
    {
        m_readOnly = true;
        m_initialisationErrors.add ("Data folder not loaded, changes won't be saved: " + result.getErrorMessage());
        juce::Logger::writeToLog ("MBoxCoreAudio: " + m_initialisationErrors.strings.getLast());
    }

    if (const auto result = m_pluginHost->loadPluginList(); result.failed())
        m_initialisationErrors.add (result.getErrorMessage());

    // The analysis database: created or migrated here. Without it only analysis is disabled.
    m_analysisDatabase = std::make_unique<MBoxAnalysisDatabase>();

    if (const auto result = m_analysisDatabase->open (dataDirectory.getChildFile (MBoxAnalysisDatabase::fileName)); result.failed())
    {
        m_analysisError = result.getErrorMessage();
        m_initialisationErrors.add ("Analysis: " + m_analysisError);
        juce::Logger::writeToLog ("MBoxCoreAudio: analysis disabled: " + m_analysisError);
    }

    m_analyzer = std::make_unique<MBoxAnalyzer> (*m_analysisDatabase, m_audioEngine->getRenderer(),
                                                 [this] (const char* name, const juce::var& data) { emit (name, data); });

    m_audioEngine->setDeviceLostCallback ([this] (const juce::String& reason) { deviceLost (reason); });

    if (options.m_openAudioDevice)
    {
        // Without a device now, the timer keeps trying to open it
        m_retryLostDevice = true;
        m_lastDeviceRetryMs = juce::Time::getMillisecondCounter();

        if (const auto result = m_audioEngine->initialise (m_rig.m_device); result.failed())
        {
            m_initialisationErrors.add ("Audio device: " + result.getErrorMessage());
            m_audioEngine->startWithoutDevice();
        }
    }
    else
    {
        m_audioEngine->startWithoutDevice();
    }

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
        pushBusToRenderer (bus);

    pushDmxSettings();

    auto port = options.m_tcpPort;

    if (port < 0)
        port = juce::SystemStats::getEnvironmentVariable ("ONE_BOX_DATA_TCP_PORT", juce::String (MBoxComAPI::defaultPort)).getIntValue();

    if (port > 0)
    {
        m_server = std::make_unique<MBoxServer> (m_owner);

        if (const auto result = m_server->start (port); result.failed())
        {
            m_initialisationErrors.add (result.getErrorMessage());
            m_server.reset();
        }
    }

    startTimer (timerIntervalMs);
}

MBoxCoreAudio::Impl::~Impl()
{
    masterReference.clear();
    stopTimer();
    m_audioEngine->setDeviceLostCallback (nullptr);

    // Cancel and wait for a playlist load in progress. Bumping the generation makes the build
    // stop between steps, including while it waits for this thread to create plugins.
    ++m_loadGeneration;

    if (! m_loader.removeAllJobs (true, loaderShutdownTimeoutMs))
        juce::Logger::writeToLog ("MBoxCoreAudio: the playlist loader didn't stop within "
                                  + juce::String (loaderShutdownTimeoutMs / 1000) + " s");

    if (m_dirty && ! m_readOnly && m_storage != nullptr)
        doSave();

    // Stop the engine (and the plugins it runs) before shutting JUCE down. The analyzer stops
    // its capture first, and is freed once the audio thread can no longer use its plans.
    m_server.reset();

    if (m_analyzer != nullptr)
        m_analyzer->shutdown();

    // The MIDI and DMX threads read the renderer: they stop before it's freed with the engine
    m_midiSender.reset();
    m_dmxSender.reset();
    m_audioEngine.reset();
    m_analyzer.reset();
    m_analysisDatabase.reset();
    m_pluginHost.reset();

    if (m_instanceLock != nullptr)
        m_instanceLock->exit();

    if (m_ownsInstance)
        instanceExists = false;
}

//==============================================================================
// Periodic work on the message thread: free retired players, report status, save
//==============================================================================
void MBoxCoreAudio::Impl::timerCallback()
{
    m_audioEngine->checkDevice();
    retryLostDevice();
    getRenderer().collectGarbage();

    // A running plugin changed its latency (a parameter, a preset). On a recorded track's
    // inserts or a master, the read-ahead padding was made for the old one: only a full build
    // pads them again (a song rebuild keeps the running chains). On a live input's chains
    // nothing is padded: getLatency() reports the new figure, nothing to rebuild.
    if (! m_loading && ! audioChangesBlocked())
    {
        bool liveChanged = false;

        if (auto* player = getRenderer().getPublishedPlayer(); player != nullptr && player->takeLatencyChange (&liveChanged))
        {
            juce::Logger::writeToLog ("MBoxCoreAudio: a plugin changed its latency: rebuilding " + m_loadedPlaylist);
            rebuildIfLoaded (m_loadedPlaylist);
        }
        else if (liveChanged)
        {
            // reportLatency() sends the new figures in a latency event
            juce::Logger::writeToLog ("MBoxCoreAudio: a live input's plugin changed its latency (no rebuild needed)");
        }
    }

    if (m_analyzer != nullptr)
        m_analyzer->update();

    reportStatus();
    updateTuner();
    reportPerformance();
    updateLoopback();
    reportLatency();

    if (m_dirty && ! m_readOnly && juce::Time::getMillisecondCounter() - m_lastChangeMs >= (juce::uint32) saveDelayMs)
        doSave();
}

void MBoxCoreAudio::Impl::reportStatus()
{
    if (m_loading)
    {
        const auto progress = m_loadProgress.load();

        if (progress - m_reportedProgress >= 0.02f)
        {
            m_reportedProgress = progress;
            auto data = makeObject();
            set (data, "playlist", m_loadingPlaylist);
            set (data, "progress", progress);
            emit (MBoxComAPI::Event::playlistLoading, data);
        }
    }

    const auto status = getRenderer().getStatus();
    const auto info = m_owner.getTransportInfo();

    // A Continue moved to the next song: follow it
    if (status.m_songIndex != m_lastStatus.m_songIndex && info.m_song != m_selectedSong.toStdString() && ! info.m_song.empty())
    {
        m_selectedSong = info.m_song;
        auto data = makeObject();
        set (data, "playlist", m_loadedPlaylist);
        set (data, "song", m_selectedSong);
        emit (MBoxComAPI::Event::songChanged, data);
    }

    if (status.m_state != m_lastStatus.m_state || status.m_songIndex != m_lastStatus.m_songIndex
        || juce::String (info.m_position) != m_lastPosition)
    {
        m_lastStatus = status;
        m_lastPosition = info.m_position;

        auto data = makeObject();
        set (data, "state", juce::String (info.m_state));
        set (data, "playlist", juce::String (info.m_playlist));
        set (data, "song", juce::String (info.m_song));
        set (data, "position", juce::String (info.m_position));
        set (data, "bpm", info.m_bpm);
        set (data, "numerator", info.m_numerator);
        set (data, "denominator", info.m_denominator);
        emit (MBoxComAPI::Event::transport, data);
    }
}

// Detects the pitch of what the renderer captured since the last tick, and reports it
void MBoxCoreAudio::Impl::updateTuner()
{
    if (! m_tunerOn)
        return;

    // The device may have restarted at another rate
    if (const auto sampleRate = m_audioEngine->getSampleRate(); ! juce::exactlyEqual (sampleRate, m_tuner.getSampleRate()))
        m_tuner.reset (sampleRate);

    getRenderer().drainTuner ([this] (const float* samples, int count) { m_tuner.push (samples, count); });

    const auto update = m_tuner.update (juce::Time::getMillisecondCounterHiRes());

    if (update == MBoxTuner::Update::None)
        return;

    auto data = makeObject();
    set (data, "input", m_tunerInput);

    if (const auto frequency = m_tuner.getFrequency())
    {
        const auto note = MBoxPitchDetector::noteFor (*frequency);
        set (data, "frequency", std::round (*frequency * 100.0) / 100.0);
        set (data, "note", note.m_name);
        set (data, "octave", note.m_octave);
        set (data, "cents", std::round (note.m_cents * 10.0) / 10.0);
        set (data, "midi", note.m_midi);
    }
    else
    {
        set (data, "frequency", 0.0);
    }

    emit (MBoxComAPI::Event::tuner, data);
}

void MBoxCoreAudio::Impl::emitTunerChanged()
{
    auto data = makeObject();
    set (data, "on", m_tunerOn);
    set (data, "input", m_tunerInput);
    emit (MBoxComAPI::Event::tunerChanged, data);
}

//==============================================================================
// Performance events and the loopback measurement
//==============================================================================
void MBoxCoreAudio::Impl::reportPerformance()
{
    const auto info = m_owner.getPerformance();
    const auto driverXruns = info.m_driverXruns.value_or (0);
    const auto grew = info.m_overruns > m_lastOverruns || driverXruns > m_lastDriverXruns || info.m_juceXruns > m_lastJuceXruns
                   || info.m_droppedMidi > m_lastDroppedMidi || info.m_stemUnderruns > m_lastStemUnderruns;

    // Always follow the counts, so a reset (which lowers them) isn't missed
    m_lastOverruns = info.m_overruns;
    m_lastDriverXruns = driverXruns;
    m_lastJuceXruns = info.m_juceXruns;
    m_lastDroppedMidi = info.m_droppedMidi;
    m_lastStemUnderruns = info.m_stemUnderruns;

    const auto now = juce::Time::getMillisecondCounter();

    if (! grew && now - m_lastPerformanceMs < (juce::uint32) performanceIntervalMs)
        return;

    m_lastPerformanceMs = now;
    emit (MBoxComAPI::Event::performance, MBoxServer::toJson (info));
}

void MBoxCoreAudio::Impl::reportLatency()
{
    const auto info = m_owner.getLatency();

    // Each offender is logged once when it appears (again if it goes and comes back)
    std::set<juce::String> offenders;

    for (const auto& warning : info.m_warnings)
    {
        juce::String key, where;

        switch (warning.m_kind)
        {
            case MBoxLatencyInfo::Warning::Kind::SlotChain:
                key << "slot " << warning.m_bank << "." << warning.m_slot << " player " << warning.m_playerId;
                where << "bank " << warning.m_bank << " slot " << warning.m_slot << " (" << warning.m_name << ")";
                break;
            case MBoxLatencyInfo::Warning::Kind::Insert:
                key << "insert " << warning.m_song << " " << warning.m_trackId << " bus " << warning.m_bus;
                where << "the inserts of " << warning.m_name << " in " << warning.m_song << ", mix bus " << warning.m_bus;
                break;
            case MBoxLatencyInfo::Warning::Kind::Master:
                key << "master " << warning.m_bus;
                where << "the master of mix bus " << warning.m_bus << " (" << warning.m_name << ")";
                break;
        }

        key << " " << warning.m_latency;
        offenders.insert (key);

        if (m_loggedOffenders.count (key) == 0)
            juce::Logger::writeToLog ("MBoxCoreAudio: live latency warning: " + where + " has " + juce::String (warning.m_latency)
                                      + " samples of latency (threshold " + juce::String (info.m_warningThreshold) + ")");
    }

    m_loggedOffenders = std::move (offenders);

    const auto now = juce::Time::getMillisecondCounter();

    if (now - m_lastLatencyMs < (juce::uint32) latencyIntervalMs)
        return;

    const auto json = MBoxServer::toJson (info);
    auto text = toCompactJson (json);

    if (text == m_lastLatencyJson)
        return;

    m_lastLatencyJson = std::move (text);
    m_lastLatencyMs = now;
    emit (MBoxComAPI::Event::latency, json);
}

std::vector<MBoxLatencyInfo::Warning> MBoxCoreAudio::Impl::findLatencyWarnings (const MBoxPlaylistPlayer& player) const
{
    std::vector<MBoxLatencyInfo::Warning> warnings;
    const auto threshold = m_rig.m_liveLatencyWarningSamples;

    if (threshold <= 0)
        return warnings;

    using Kind = MBoxLatencyInfo::Warning::Kind;
    const auto* playlist = findPlaylist (m_loadedPlaylist);

    // The bank slot chains each live input uses
    for (const auto& [playerId, strip] : player.m_strips)
    {
        for (const auto& [slot, chain] : strip->m_liveInput.getSlotChains())
        {
            if (const auto latency = chain->getLatencySamples(); latency > threshold && slot.isValid())
            {
                MBoxLatencyInfo::Warning warning;
                warning.m_kind = Kind::SlotChain;
                warning.m_playerId = playerId;
                warning.m_bank = slot.m_bank;
                warning.m_slot = slot.m_slot;
                warning.m_name = getBankSlot (m_banks, slot).m_name.toStdString();
                warning.m_latency = latency;
                warnings.push_back (std::move (warning));
            }
        }
    }

    // The physical tracks' inserts, in every song
    for (const auto& song : player.m_songs)
    {
        for (const auto& track : song->m_tracks)
        {
            if (track.m_strip == nullptr)
                continue;

            for (size_t bus = 0; bus < track.m_inserts.size(); ++bus)
            {
                if (track.m_inserts[bus] == nullptr)
                    continue;

                if (const auto latency = track.m_inserts[bus]->getLatencySamples(); latency > threshold)
                {
                    MBoxLatencyInfo::Warning warning;
                    warning.m_kind = Kind::Insert;
                    warning.m_playerId = track.m_strip->m_playerId;
                    warning.m_trackId = track.m_trackId;
                    warning.m_song = song->m_name.toStdString();
                    warning.m_bus = (int) bus + 1;

                    if (const auto* settings = playlist != nullptr ? playlist->getPlayer (track.m_strip->m_playerId) : nullptr)
                        warning.m_name = settings->m_name.toStdString();

                    warning.m_latency = latency;
                    warnings.push_back (std::move (warning));
                }
            }
        }
    }

    // The masters the live inputs go through
    if (! player.m_strips.empty())
    {
        for (size_t bus = 0; bus < player.m_masterChains.size(); ++bus)
        {
            const auto& settings = m_rig.m_mixBuses[bus];

            if (player.m_masterChains[bus] == nullptr || settings.doesLiveBypassMaster())
                continue;

            if (const auto latency = player.m_masterChains[bus]->getLatencySamples(); latency > threshold)
            {
                MBoxLatencyInfo::Warning warning;
                warning.m_kind = Kind::Master;
                warning.m_bus = (int) bus + 1;
                warning.m_name = settings.getName().toStdString();
                warning.m_latency = latency;
                warnings.push_back (std::move (warning));
            }
        }
    }

    return warnings;
}

void MBoxCoreAudio::Impl::updateLoopback()
{
    auto& engine = *m_audioEngine;

    if (! engine.isMeasuringLoopback())
        return;

    if (getRenderer().getStatus().m_state != TransportState::Stopped)
        engine.cancelLoopbackMeasurement ("The transport started during the measurement");
    else if (audioChangesBlocked())
        engine.cancelLoopbackMeasurement ("An analysis started during the measurement");

    const auto outcome = engine.takeLoopbackResult();

    if (! outcome.has_value())
        return;

    const auto toMs = [rate = outcome->m_sampleRate] (int samples) { return rate > 0.0 ? 1000.0 * samples / rate : 0.0; };
    const auto& detection = outcome->m_detection;

    MBoxLoopbackResult result;
    result.m_ok = outcome->m_ok;
    result.m_message = outcome->m_message.toStdString();
    result.m_outputChannel = outcome->m_outputChannel + 1;
    result.m_inputChannel = outcome->m_inputChannel + 1;
    result.m_sampleRate = outcome->m_sampleRate;
    result.m_bufferSize = outcome->m_bufferSize;
    result.m_reportedSamples = outcome->m_reportedSamples;
    result.m_reportedMs = toMs (outcome->m_reportedSamples);
    result.m_peakToNoiseDb = detection.m_peakToNoiseDb;
    result.m_repetitionsAgreeing = detection.m_repetitionsAgreeing;
    result.m_repetitions = detection.m_repetitions;

    if (result.m_ok)
    {
        result.m_measuredSamples = detection.m_delaySamples;
        result.m_measuredMs = toMs (detection.m_delaySamples);
        result.m_differenceSamples = result.m_measuredSamples - result.m_reportedSamples;
        result.m_differenceMs = toMs (result.m_differenceSamples);
    }

    emit (MBoxComAPI::Event::loopbackResult, MBoxServer::toJson (result));

    // Taken first: the callback may start another measurement
    if (auto callback = std::exchange (m_onLoopbackResult, nullptr))
        callback (result);
}

//==============================================================================
// Audio device loss and recovery
//==============================================================================
void MBoxCoreAudio::Impl::deviceLost (const juce::String& reason)
{
    juce::Logger::writeToLog ("MBoxCoreAudio: audio device lost: " + reason);
    m_lastDeviceRetryMs = juce::Time::getMillisecondCounter();

    auto data = makeObject();
    set (data, "message", reason);
    emit (MBoxComAPI::Event::deviceLost, data);
}

void MBoxCoreAudio::Impl::retryLostDevice()
{
    if (! m_retryLostDevice || ! m_audioEngine->isDeviceLost() || audioChangesBlocked()
        || juce::Time::getMillisecondCounter() - m_lastDeviceRetryMs < (juce::uint32) deviceRetryMs)
        return;

    m_lastDeviceRetryMs = juce::Time::getMillisecondCounter();

    if (m_audioEngine->reconnect (m_rig.m_device).failed())
        return;

    juce::Logger::writeToLog ("MBoxCoreAudio: audio device reopened");
    emitDeviceChanged();
}

void MBoxCoreAudio::Impl::emitDeviceChanged()
{
    const auto info = m_owner.getCurrentDevice();
    auto data = makeObject();
    set (data, "type", juce::String (info.m_type));
    set (data, "input", juce::String (info.m_inputDevice));
    set (data, "output", juce::String (info.m_outputDevice));
    set (data, "bufferSize", info.m_bufferSize);
    set (data, "sampleRate", info.m_sampleRate);
    emit (MBoxComAPI::Event::deviceChanged, data);
}

void MBoxCoreAudio::Impl::emit (const char* name, const juce::var& data)
{
    const MBoxEvent event { name, toCompactJson (data) };

    if (m_server != nullptr)
        m_server->broadcast (event);

    // A listener may remove itself, so iterate over a copy
    const auto listeners = m_listeners;

    for (const auto& [id, listener] : listeners)
        listener (event);
}

//==============================================================================
// Saving
//==============================================================================
void MBoxCoreAudio::Impl::markDirty()
{
    m_dirty = true;
    m_lastChangeMs = juce::Time::getMillisecondCounter();
}

juce::Result MBoxCoreAudio::Impl::doSave()
{
    if (m_readOnly)
        return juce::Result::fail ("The data folder failed to load, so it isn't saved");

    captureTouchedEffectStates();
    m_dirty = false;
    const auto result = m_storage->save (m_playlists, m_rig, m_banks);

    if (result.failed())
    {
        juce::Logger::writeToLog ("MBoxCoreAudio: save failed: " + result.getErrorMessage());
        auto data = makeObject();
        set (data, "message", "Save failed: " + result.getErrorMessage());
        emit (MBoxComAPI::Event::error, data);
    }

    return result;
}

// Copies the state of every plugin changed over TCP into the model, so it's saved
void MBoxCoreAudio::Impl::captureTouchedEffectStates()
{
    for (const auto& touched : m_touchedEffects)
    {
        auto* effects = getModelEffects (touched.m_target, touched.m_playlist, touched.m_song);
        const auto chains = getRuntimeChains (touched.m_target, touched.m_song);

        if (effects == nullptr || chains.empty() || ! juce::isPositiveAndBelow (touched.m_effectIndex, (int) effects->size()))
            continue;

        if (auto* plugin = chains.front()->getPlugin (touched.m_effectIndex))
        {
            juce::MemoryBlock state;
            plugin->getStateInformation (state);
            (*effects)[(size_t) touched.m_effectIndex].m_state = state;

            // A slot used on several inputs: the other instances follow the edited one
            for (size_t i = 1; i < chains.size(); ++i)
                if (auto* other = chains[i]->getPlugin (touched.m_effectIndex))
                    other->setStateInformation (state.getData(), (int) state.getSize());
        }
    }

    m_touchedEffects.clear();
}

//==============================================================================
// Lookups
//==============================================================================
MBoxPlaylist* MBoxCoreAudio::Impl::findPlaylist (const juce::String& name) const
{
    for (const auto& playlist : m_playlists)
        if (playlist->getName().equalsIgnoreCase (name))
            return playlist.get();

    return nullptr;
}

MBoxSong* MBoxCoreAudio::Impl::getSelectedSong() const
{
    if (auto* playlist = findPlaylist (m_loadedPlaylist))
        return playlist->getSongInstance (m_selectedSong);

    return nullptr;
}

MBoxSongPlayer* MBoxCoreAudio::Impl::getRuntimeSong (const juce::String& songName) const
{
    auto* player = getRenderer().getPublishedPlayer();

    if (player == nullptr || m_loadedPlaylist.isEmpty())
        return nullptr;

    for (auto& song : player->m_songs)
        if (song->m_name.equalsIgnoreCase (songName))
            return song.get();

    return nullptr;
}

//==============================================================================
// Loading. The playlist is copied on the message thread, and the copy is turned into a
// player on the loader thread. A newer load (or the destructor) bumps m_loadGeneration,
// which cancels an older one and makes its result be discarded.
//
// With a changedSong, only that song of the loaded playlist changed (allSongsChanged: the
// songs changed, but not the banks, the rig or the song list, as when a player is added or
// removed): when no other build is pending, the loader rebuilds those songs on a copy of the
// running player (sharing the rest), and falls back to a full build if it can't.
//==============================================================================
void MBoxCoreAudio::Impl::startLoad (const juce::String& playlistName, const juce::String& songName, bool reselect,
                                     const juce::String& changedSong)
{
    auto* playlist = findPlaylist (playlistName);
    jassert (playlist != nullptr);

    // Settings changed in plugin editors go into the snapshot
    captureTouchedEffectStates();

    // Physical tracks edited without songChanged become players of every song too
    for (const auto& song : playlist->getSongs())
    {
        bool playersChanged = false;

        if (auto result = playlist->applySongEdit (*song, playersChanged, false); result.failed())
            juce::Logger::writeToLog ("MBoxCoreAudio: " + song->getName() + ": " + result.getErrorMessage());
    }

    auto snapshot = std::make_shared<MBoxPlaylist> (*playlist);
    auto banks = std::make_shared<MBoxBanks> (m_banks);
    auto rig = std::make_shared<MBoxRig> (m_rig);

    std::shared_ptr<MBoxPlaylistPlayer> base;

    if (changedSong.isNotEmpty() && ! m_loading && m_loadedPlaylist.equalsIgnoreCase (playlist->getName()))
        if (auto* running = getRenderer().getPublishedPlayer())
            base = std::make_shared<MBoxPlaylistPlayer> (*running);

    const auto generation = ++m_loadGeneration;

    m_loading = true;
    m_loadingPlaylist = playlist->getName();
    m_loadingSong = songName;
    m_reselectAfterLoad = reselect;
    m_loadProgress = 0.0f;
    m_reportedProgress = -1.0f;

    juce::WeakReference<Impl> weakThis (this);

    m_loader.addJob ([this, weakThis, snapshot, banks, rig, generation, base, changedSong]
    {
        const MBoxPlayerBuildContext context { m_clipCache, m_pluginHost.get(), *banks, *rig,
                                               supportedSampleRate, MBoxRenderer::maxChunkSize, 2.0,
                                               [this, generation] { return generation != m_loadGeneration.load(); },
                                               [this] (float progress) { m_loadProgress = progress; },
                                               [this] (const juce::String& name) { return m_midiSender->getPortIndex (name); } };
        juce::String error;
        std::unique_ptr<MBoxPlaylistPlayer> player;

        if (base != nullptr)
        {
            const auto songNames = changedSong == allSongsChanged ? juce::StringArray() : juce::StringArray (changedSong);
            player = rebuildSongPlayers (*snapshot, songNames, std::move (*base), context, error);

            if (player == nullptr && error.isEmpty())
                juce::Logger::writeToLog ("MBoxCoreAudio: " + (changedSong == allSongsChanged ? juce::String ("the songs") : changedSong)
                                          + " can't be rebuilt on the running playlist: rebuilding it all");
        }

        if (player == nullptr && error.isEmpty())
            player = buildPlaylistPlayer (*snapshot, context, error);

        // std::function needs a copyable callable, so the player travels in a shared holder
        auto holder = std::make_shared<std::unique_ptr<MBoxPlaylistPlayer>> (std::move (player));

        juce::MessageManager::callAsync ([weakThis, holder, generation, error]
        {
            if (auto* impl = weakThis.get())
                impl->finishLoad (generation, std::move (*holder), error);
        });
    });
}

void MBoxCoreAudio::Impl::finishLoad (int generation, std::unique_ptr<MBoxPlaylistPlayer> player, const juce::String& error)
{
    if (generation != m_loadGeneration.load())
        return;  // superseded by a newer load

    m_loading = false;
    auto data = makeObject();
    set (data, "playlist", m_loadingPlaylist);
    set (data, "ok", player != nullptr);
    set (data, "error", error);

    if (player == nullptr)
    {
        juce::Logger::writeToLog ("MBoxCoreAudio: loading " + m_loadingPlaylist + " failed: " + error);
        emit (MBoxComAPI::Event::playlistLoaded, data);
        return;
    }

    auto* playlist = findPlaylist (m_loadingPlaylist);

    if (playlist == nullptr)
        return;  // removed while loading

    // The new playlist's WAVs are all referenced by the player now; drop the others
    juce::Array<juce::File> files;

    for (const auto& song : player->m_songs)
        for (const auto& track : song->m_tracks)
            if (track.m_clip != nullptr)
                files.add (track.m_clip->m_file);

    auto& renderer = getRenderer();
    const auto status = renderer.getStatus();
    renderer.publish (std::move (player));
    m_clipCache.retainOnly (files);
    m_loadedPlaylist = playlist->getName();
    pushMetronomeStates();  // a change made while it was building (needs m_loadedPlaylist set)
    pushPlayerSettings();

    const auto songIndex = juce::jmax (0, playlist->getSongIndex (m_loadingSong));

    if (m_reselectAfterLoad || songIndex != status.m_songIndex)
        renderer.selectSong (songIndex);

    m_selectedSong = juce::isPositiveAndBelow (songIndex, (int) playlist->getSongs().size())
                         ? playlist->getSongs()[(size_t) songIndex]->getName() : juce::String();

    emit (MBoxComAPI::Event::playlistLoaded, data);

    auto songData = makeObject();
    set (songData, "playlist", m_loadedPlaylist);
    set (songData, "song", m_selectedSong);
    emit (MBoxComAPI::Event::songChanged, songData);
}

// After an edit of the loaded playlist: build it again and swap it in, keeping the transport
void MBoxCoreAudio::Impl::rebuildIfLoaded (const juce::String& playlistName)
{
    if (m_loadedPlaylist.isNotEmpty() && m_loadedPlaylist.equalsIgnoreCase (playlistName))
        startLoad (m_loadedPlaylist, m_selectedSong, false);
}

// The metronome states of the loaded playlist's songs, applied live: no rebuild
void MBoxCoreAudio::Impl::pushMetronomeStates()
{
    auto* player = getRenderer().getPublishedPlayer();
    auto* playlist = findPlaylist (m_loadedPlaylist);

    if (player == nullptr || playlist == nullptr)
        return;

    for (auto& runtimeSong : player->m_songs)
        if (auto* song = playlist->getSongInstance (runtimeSong->m_name))
            runtimeSong->m_metronomeState = song->getMetronomeState();
}

// The players' inputs, DI outputs and monitoring, applied live: no rebuild. Also after a
// build, for a change made while it ran (the snapshot it was built from had the old values).
void MBoxCoreAudio::Impl::pushPlayerSettings()
{
    auto* player = getRenderer().getPublishedPlayer();
    auto* playlist = findPlaylist (m_loadedPlaylist);

    if (player == nullptr || playlist == nullptr)
        return;

    for (auto& [playerId, strip] : player->m_strips)
    {
        if (const auto* settings = playlist->getPlayer (playerId))
        {
            strip->m_input = settings->m_physicalInput;
            strip->m_diOutput = settings->m_DIOutput;
            strip->m_monitor.m_on = settings->m_monitored;
        }
    }
}

MBoxResult MBoxCoreAudio::Impl::findSelectedPlayer (int trackId, MBoxPlaylist*& playlist, MBoxPhysicalTrack*& track)
{
    auto* song = getSelectedSong();
    playlist = findPlaylist (m_loadedPlaylist);

    if (song == nullptr || playlist == nullptr)
        return MBoxResult::fail ("No song selected");

    track = dynamic_cast<MBoxPhysicalTrack*> (song->getTrack (trackId));

    if (track == nullptr || playlist->getPlayer (track->getPlayerId()) == nullptr)
        return MBoxResult::fail ("Track " + std::to_string (trackId) + " is not a physical track");

    return MBoxResult::ok();
}

// After an edit of one song only: rebuild that song alone if its playlist is loaded
void MBoxCoreAudio::Impl::rebuildSongIfLoaded (const juce::String& playlistName, const juce::String& songName)
{
    if (m_loadedPlaylist.isNotEmpty() && m_loadedPlaylist.equalsIgnoreCase (playlistName))
        startLoad (m_loadedPlaylist, m_selectedSong, false, songName);
}

// The track mixes (volume, balance, mute, solo) of the loaded playlist's songs, applied live.
// A rebuild keeps each track's running mix state, so a mix changed in the model directly (a
// pasted mix, for one) only reaches the audio through this.
void MBoxCoreAudio::Impl::pushTrackMixes()
{
    auto* player = getRenderer().getPublishedPlayer();
    auto* playlist = findPlaylist (m_loadedPlaylist);

    if (player == nullptr || playlist == nullptr)
        return;

    for (auto& runtimeSong : player->m_songs)
        if (auto* song = playlist->getSongInstance (runtimeSong->m_name))
            for (auto& track : runtimeSong->m_tracks)
                for (int bus = 1; bus <= numberOfMixBus; ++bus)
                    if (const auto* trackMix = song->getTrackMix (bus, track.m_trackId))
                        if (auto& state = track.m_mix[(size_t) bus - 1])
                            state->setFrom (*trackMix);
}

// Only reached by removing the loaded playlist (or its last song), a setup operation: the
// empty player is taken before the stop fade runs, so audio playing at that moment is cut.
void MBoxCoreAudio::Impl::unloadPlaylist()
{
    ++m_loadGeneration;
    m_loading = false;
    getRenderer().stop();
    getRenderer().publish (nullptr);
    m_loadedPlaylist = {};
    m_selectedSong = {};

    // Nothing is loaded any more (the running plugins are gone)
    auto data = makeObject();
    set (data, "playlist", juce::String());
    set (data, "ok", true);
    set (data, "error", juce::String());
    emit (MBoxComAPI::Event::playlistLoaded, data);
}

void MBoxCoreAudio::Impl::pushBusToRenderer (int bus)
{
    const auto& settings = m_rig.m_mixBuses[(size_t) bus - 1];
    getRenderer().setBus (bus, settings.getOutputs(), settings.getMasterVolume(), settings.getMasterBalance(),
                          settings.getClickVolume(), settings.isClickOn());
    getRenderer().setLiveBypassesMaster (bus, settings.doesLiveBypassMaster());
}

void MBoxCoreAudio::Impl::pushDmxSettings()
{
    getRenderer().setDmxBlackoutOnStop (m_rig.m_dmx.m_blackoutOnStop);

    std::vector<std::unique_ptr<MBoxDmxOutput>> outputs;

    if (m_rig.m_dmx.m_artNetAddress.isNotEmpty())
        outputs.push_back (std::make_unique<MBoxArtNetOutput> (m_rig.m_dmx.m_artNetAddress));

    m_dmxSender->setOutputs (std::move (outputs));
}

//==============================================================================
// Effects: the model's list (what's saved) and the running chains (what's heard)
//==============================================================================
std::vector<MBoxEffect>* MBoxCoreAudio::Impl::getModelEffects (const MBoxEffectTarget& target, const juce::String& playlist,
                                                              const juce::String& song)
{
    switch (target.m_kind)
    {
        case MBoxEffectTarget::Kind::Slot:
        {
            const MBoxSlotRef slot { target.m_bank, target.m_slot };
            return slot.isValid() ? &getBankSlot (m_banks, slot).m_effectChain : nullptr;
        }

        case MBoxEffectTarget::Kind::Insert:
        {
            auto* playlistModel = findPlaylist (playlist);
            auto* songModel = playlistModel != nullptr ? playlistModel->getSongInstance (song) : nullptr;
            auto* trackMix = songModel != nullptr ? songModel->getTrackMix (target.m_bus, target.m_track) : nullptr;
            return trackMix != nullptr ? &trackMix->m_inserts : nullptr;
        }

        case MBoxEffectTarget::Kind::Master:
            return juce::isPositiveAndNotGreaterThan (target.m_bus, numberOfMixBus) && target.m_bus >= 1
                       ? &m_rig.m_mixBuses[(size_t) target.m_bus - 1].getMasterEffectChain() : nullptr;
    }

    return nullptr;
}

std::vector<MBoxEffectChain*> MBoxCoreAudio::Impl::getRuntimeChains (const MBoxEffectTarget& target, const juce::String& song) const
{
    std::vector<MBoxEffectChain*> chains;
    auto* player = getRenderer().getPublishedPlayer();

    if (player == nullptr)
        return chains;

    switch (target.m_kind)
    {
        case MBoxEffectTarget::Kind::Slot:
            // A slot used by several players runs one chain per player; all are kept in sync
            for (auto& [playerId, strip] : player->m_strips)
                if (auto* chain = strip->m_liveInput.getSlotChain ({ target.m_bank, target.m_slot }))
                    chains.push_back (chain);
            break;

        case MBoxEffectTarget::Kind::Insert:
            if (auto* songPlayer = getRuntimeSong (song))
                if (auto* track = songPlayer->findTrack (target.m_track))
                    if (target.m_bus >= 1 && target.m_bus <= numberOfMixBus)
                        if (auto* inserts = track->m_inserts[(size_t) target.m_bus - 1].get())   // none on MIDI and DMX tracks
                            chains.push_back (inserts);
            break;

        case MBoxEffectTarget::Kind::Master:
            if (target.m_bus >= 1 && target.m_bus <= numberOfMixBus)
                chains.push_back (player->m_masterChains[(size_t) target.m_bus - 1].get());
            break;
    }

    return chains;
}

//==============================================================================
// Mix changes: the model (saved) and the running player (heard), then an event
//==============================================================================
MBoxResult MBoxCoreAudio::Impl::changeTrackMix (int bus, int trackId, const std::function<void (MBoxTrackMix&)>& change)
{
    auto* song = getSelectedSong();

    if (song == nullptr)
        return MBoxResult::fail ("No song selected");

    auto* trackMix = song->getTrackMix (bus, trackId);

    if (trackMix == nullptr)
        return MBoxResult::fail ("No track " + std::to_string (trackId) + " in mix bus " + std::to_string (bus));

    change (*trackMix);
    markDirty();

    if (auto* runtimeSong = getRuntimeSong (m_selectedSong))
        if (auto* track = runtimeSong->findTrack (trackId))
            track->m_mix[(size_t) bus - 1]->setFrom (*trackMix);

    auto data = makeObject();
    set (data, "bus", bus);
    set (data, "track", trackId);
    set (data, "volume", trackMix->m_volume);
    set (data, "balance", trackMix->m_balance);
    set (data, "mute", trackMix->m_mute);
    set (data, "solo", trackMix->m_solo);
    emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::Impl::changeBus (int bus, const std::function<void (MBoxMixBus&)>& change)
{
    if (bus < 1 || bus > numberOfMixBus)
        return MBoxResult::fail ("No mix bus " + std::to_string (bus));

    auto& settings = m_rig.m_mixBuses[(size_t) bus - 1];
    change (settings);
    pushBusToRenderer (bus);
    markDirty();

    auto data = makeObject();
    set (data, "bus", bus);
    set (data, "masterVolume", settings.getMasterVolume());
    set (data, "masterBalance", settings.getMasterBalance());
    set (data, "metronomeVolume", settings.getClickVolume());
    set (data, "metronomeOn", settings.isClickOn());
    set (data, "liveBypassesMaster", settings.doesLiveBypassMaster());
    emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

//==============================================================================
// Analysis helpers
//==============================================================================
MBoxResult MBoxCoreAudio::Impl::analysisUnavailable() const
{
    return MBoxResult::fail ("Analysis is disabled: " + (m_analysisError.isNotEmpty() ? m_analysisError : juce::String ("no analysis database"))
                                                        .toStdString());
}

// Songs are named in the analysis database: it follows renames, copies and removals. A failure
// there is reported but doesn't undo the change (the JSON data is the reference).
void MBoxCoreAudio::Impl::syncAnalysisNames (const juce::Result& result, const juce::String& what)
{
    if (result.wasOk())
        return;

    juce::Logger::writeToLog ("MBoxCoreAudio: analysis database not updated after " + what + ": " + result.getErrorMessage());
    auto data = makeObject();
    set (data, "message", "Analysis data not updated after " + what + ": " + result.getErrorMessage());
    emit (MBoxComAPI::Event::error, data);
}

std::optional<MBoxAnalysisConfiguration> MBoxCoreAudio::Impl::loadAnalysisConfiguration (const juce::String& playlistName,
                                                                                        const juce::String& songName, bool createDefault)
{
    auto* playlist = findPlaylist (playlistName);
    auto* song = playlist != nullptr ? playlist->getSongInstance (songName) : nullptr;

    if (song == nullptr || ! analysisAvailable())
        return std::nullopt;

    MBoxAnalysisConfigurationRepository repository (m_analysisDatabase->getConnection());
    auto configurations = repository.getConfigurations (playlist->getName(), song->getName());
    MBoxAnalysisConfiguration configuration;

    if (! configurations.empty())
    {
        configuration = std::move (configurations.front());
    }
    else
    {
        configuration = m_analyzer->makeDefaultConfiguration (playlist->getName(), *song);

        // Saved at once, so its taps have stable ids to refer to; then the masking pairs, which
        // refer to them
        if (createDefault && ! m_analyzer->isBusy())
        {
            auto result = repository.saveConfiguration (configuration);

            if (result.wasOk())
            {
                MBoxAnalyzer::addDefaultCrossTrack (configuration);

                if (! configuration.m_crossTrack.empty())
                    result = repository.saveConfiguration (configuration);
            }

            if (result.failed())
                juce::Logger::writeToLog ("MBoxCoreAudio: default analysis configuration not saved: " + result.getErrorMessage());
        }
    }

    // The source names, for display (they aren't stored: tracks can be renamed)
    for (auto& tap : configuration.m_taps)
    {
        if (tap.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts)
            tap.m_sourceName = "Master " + std::to_string (tap.m_bus);
        else if (auto* track = song->getTrack (tap.m_trackId))
            tap.m_sourceName = track->getName().toStdString();
        else
            tap.m_sourceName.clear();   // the track was removed: analysing this tap fails
    }

    return configuration;
}

MBoxResult MBoxCoreAudio::Impl::validateAnalysisConfiguration (MBoxAnalysisConfiguration& c)
{
    auto* playlist = findPlaylist (c.m_playlistName);
    auto* song = playlist != nullptr ? playlist->getSongInstance (c.m_songName) : nullptr;

    if (song == nullptr)
        return MBoxResult::fail ("No song " + c.m_songName + " in playlist " + c.m_playlistName);

    c.m_playlistName = playlist->getName().toStdString();
    c.m_songName = song->getName().toStdString();

    if (c.m_name.empty())
        c.m_name = "Default";

    const auto timeline = song->getTimeline();

    if (c.m_start.empty())  c.m_start = song->getLeftLocator().toString();
    if (c.m_end.empty())    c.m_end = song->getRightLocator().toString();

    Bar start, end;

    if (! Bar::fromString (c.m_start, start) || ! timeline.isValidPosition (start))
        return MBoxResult::fail ("Invalid analysis start " + c.m_start);

    if (! Bar::fromString (c.m_end, end) || ! timeline.isValidPosition (end))
        return MBoxResult::fail ("Invalid analysis end " + c.m_end);

    if (timeline.barToTicks (start) >= timeline.barToTicks (end))
        return MBoxResult::fail ("The analysis start must be before its end");

    for (const auto& a : c.m_aggregations)
    {
        const auto tooSmall = (a.m_mode == MBoxAnalysisAggregationMode::TimeInterval && a.m_interval < 0.01)
                           || (a.m_mode == MBoxAnalysisAggregationMode::TickInterval && a.m_interval < 1.0)
                           || ((a.m_mode == MBoxAnalysisAggregationMode::Beat || a.m_mode == MBoxAnalysisAggregationMode::Measure)
                               && a.m_interval < 1.0);

        if (a.m_mode == MBoxAnalysisAggregationMode::SongSection)
            return MBoxResult::fail ("Song-section aggregation isn't supported yet");

        if (tooSmall)
            return MBoxResult::fail (std::string ("The ") + toString (a.m_mode) + " interval is too small");
    }

    MBoxAnalysisProfileRepository profiles (m_analysisDatabase->getConnection());

    for (auto& tap : c.m_taps)
    {
        if (tap.m_bus < 1 || tap.m_bus > numberOfMixBus)
            return MBoxResult::fail ("Mix bus " + std::to_string (tap.m_bus) + " doesn't exist");

        if (tap.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts)
        {
            tap.m_sourceType = MBoxAnalysisSourceType::Master;
            tap.m_trackId = 0;
        }
        else
        {
            auto* track = song->getTrack (tap.m_trackId);

            if (track == nullptr)
                return MBoxResult::fail ("No track " + std::to_string (tap.m_trackId) + " in " + c.m_songName);

            const auto physical = track->getType() == TrackType::Physical;
            const auto audio = track->getType() == TrackType::Audio;
            const auto point = tap.m_analysisPoint;
            const auto suits = (physical && (point == MBoxAnalysisPoint::DIInput || point == MBoxAnalysisPoint::PostBankSlot
                                             || point == MBoxAnalysisPoint::PostTrackInserts))
                            || (audio && (point == MBoxAnalysisPoint::WAVSource || point == MBoxAnalysisPoint::PostTrackInserts));

            if (! suits)
                return MBoxResult::fail ("Track " + track->getName().toStdString() + " can't be analysed at " + toString (point));

            tap.m_sourceType = physical ? MBoxAnalysisSourceType::PhysicalTrack : MBoxAnalysisSourceType::AudioTrack;
        }

        if (tap.m_profileId == 0)
            tap.m_profileId = profiles.findDefaultProfileId (tap.m_instrumentType, tap.m_analysisPoint);

        if (! profiles.getProfile (tap.m_profileId, tap.m_profileVersion).has_value())
            return MBoxResult::fail ("No analysis profile " + std::to_string (tap.m_profileId)
                                     + (tap.m_profileVersion > 0 ? " version " + std::to_string (tap.m_profileVersion) : std::string()));
    }

    // A configuration id must be this song's
    if (c.m_configurationId != 0)
    {
        const auto existing = MBoxAnalysisConfigurationRepository (m_analysisDatabase->getConnection()).getConfiguration (c.m_configurationId);

        if (! existing.has_value() || ! juce::String (existing->m_playlistName).equalsIgnoreCase (juce::String (c.m_playlistName))
            || ! juce::String (existing->m_songName).equalsIgnoreCase (juce::String (c.m_songName)))
            return MBoxResult::fail ("Analysis configuration " + std::to_string (c.m_configurationId) + " isn't one of " + c.m_songName);
    }

    return MBoxResult::ok();
}

bool MBoxCoreAudio::Impl::isSelectedSongArmed()
{
    if (! analysisAvailable() || m_loadedPlaylist.isEmpty() || m_selectedSong.isEmpty())
        return false;

    const auto configurations = MBoxAnalysisConfigurationRepository (m_analysisDatabase->getConnection())
                                    .getConfigurations (m_loadedPlaylist, m_selectedSong);
    return ! configurations.empty() && configurations.front().m_enabled;
}

// What an analysis measured through: the player's latencies, every bus's master chain and
// volumes, the song's mixes and inserts, and the bank slots of its physical tracks
juce::String MBoxCoreAudio::Impl::makeProcessingSnapshot (const MBoxSong& song) const
{
    auto json = makeObject();

    if (auto* player = getRenderer().getPublishedPlayer())
    {
        set (json, "playerGeneration", (juce::int64) player->m_generation);
        set (json, "recordedReadAhead", player->m_recordedReadAhead);
        set (json, "maxMasterLatency", player->m_maxMasterLatency);

        int maxSlotLatency = 0;

        for (const auto& [id, strip] : player->m_strips)
            maxSlotLatency = juce::jmax (maxSlotLatency, strip->m_liveInput.getLatencySamples());

        set (json, "maxSlotLatency", maxSlotLatency);
    }

    juce::Array<juce::var> buses;

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
    {
        const auto& settings = m_rig.m_mixBuses[(size_t) bus - 1];
        auto entry = makeObject();
        set (entry, "bus", bus);
        set (entry, "masterVolume", settings.getMasterVolume());
        set (entry, "masterBalance", settings.getMasterBalance());
        set (entry, "masterChain", effectsSnapshot (settings.getMasterEffectChain()));

        juce::Array<juce::var> tracks;

        for (const auto& mix : song.getMix (bus))
        {
            auto track = makeObject();
            set (track, "trackId", mix.m_trackId);
            set (track, "volume", mix.m_volume);
            set (track, "balance", mix.m_balance);
            set (track, "mute", mix.m_mute);
            set (track, "solo", mix.m_solo);
            set (track, "inserts", effectsSnapshot (mix.m_inserts));
            tracks.add (track);
        }

        set (entry, "tracks", tracks);
        buses.add (entry);
    }

    set (json, "buses", buses);

    juce::Array<juce::var> slots;

    for (const auto& track : song.getTracks())
    {
        if (const auto* physical = dynamic_cast<const MBoxPhysicalTrack*> (track.get()))
        {
            for (const auto& [position, ref] : physical->getBankSlotChanges())
            {
                auto entry = makeObject();
                set (entry, "trackId", physical->getId());
                set (entry, "position", juce::String (position.toString()));
                set (entry, "bank", ref.m_bank);
                set (entry, "slot", ref.m_slot);

                if (ref.isValid())
                {
                    const auto& bankSlot = m_banks[(size_t) ref.m_bank - 1].m_bankSlots[(size_t) ref.m_slot - 1];
                    set (entry, "name", bankSlot.m_name);
                    set (entry, "effects", effectsSnapshot (bankSlot.m_effectChain));
                }

                slots.add (entry);
            }
        }
    }

    set (json, "bankSlots", slots);
    return MBoxAnalysisJson::toCompactString (json);
}

// A change to the effects of a chain: model, then a rebuild of what plays it
MBoxResult MBoxCoreAudio::Impl::structuralEffectChange (const MBoxEffectTarget& target,
                                                        const std::function<MBoxResult (std::vector<MBoxEffect>&)>& change)
{
    if (audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    if (getRenderer().getStatus().m_state == TransportState::Playing)
        return MBoxResult::fail ("Stop the transport before changing a chain's plugins");

    auto* effects = getModelEffects (target, m_loadedPlaylist, m_selectedSong);

    if (effects == nullptr)
        return MBoxResult::fail ("No such effect chain");

    captureTouchedEffectStates();   // edited settings first, before positions change

    if (const auto result = change (*effects); ! result.wasOk())
        return result;

    markDirty();

    switch (target.m_kind)
    {
        case MBoxEffectTarget::Kind::Insert: rebuildSongIfLoaded (m_loadedPlaylist, m_selectedSong); break;
        case MBoxEffectTarget::Kind::Master:
        case MBoxEffectTarget::Kind::Slot:   rebuildIfLoaded (m_loadedPlaylist); break;
    }

    return MBoxResult::ok();
}

//==============================================================================
//==============================================================================
// MBoxCoreAudio constructor: initialize JUCE, then the engine, storage and server
//==============================================================================
MBoxCoreAudio::MBoxCoreAudio (const MBoxCoreOptions& options)
    : m_impl (std::make_unique<Impl> (*this, options))
{
}

//==============================================================================
// MBoxCoreAudio destructor: defined here, where Impl is a complete type
//==============================================================================
MBoxCoreAudio::~MBoxCoreAudio() = default;

MBoxResult MBoxCoreAudio::getInitialisationResult() const
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->m_initialisationErrors.isEmpty()
               ? MBoxResult::ok()
               : MBoxResult::fail (m_impl->m_initialisationErrors.joinIntoString ("; ").toStdString());
}

void MBoxCoreAudio::run()
{
    MBOX_CHECK_API_THREAD();

   #if JUCE_MAC
    juce::initialiseNSApplication();  // returns the existing one inside a JUCE app
   #endif

    juce::MessageManager::getInstance()->runDispatchLoop();
}

void MBoxCoreAudio::quit()
{
    juce::MessageManager::getInstance()->stopDispatchLoop();
}

//==============================================================================
// Playlists
//==============================================================================
MBoxResult MBoxCoreAudio::addPlaylist (const std::string& name)
{
    MBOX_REQUIRE_API_THREAD();

    const juce::String playlistName (name);

    if (const auto result = validateItemName (playlistName); result.failed())
        return toResult (result);

    if (m_impl->findPlaylist (playlistName) != nullptr)
        return MBoxResult::fail ("A playlist named " + name + " already exists");

    m_impl->m_playlists.push_back (std::make_unique<MBoxPlaylist> (playlistName));
    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::removePlaylist (const std::string& name)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto& playlists = m_impl->m_playlists;
    auto it = std::find_if (playlists.begin(), playlists.end(),
                            [&] (const auto& playlist) { return playlist->getName().equalsIgnoreCase (juce::String (name)); });

    if (it == playlists.end())
        return MBoxResult::fail ("No playlist " + name);

    if (m_impl->m_loadedPlaylist.equalsIgnoreCase ((*it)->getName()))
        m_impl->unloadPlaylist();

    if (const auto result = m_impl->m_storage->trashPlaylistDirectory ((*it)->getName()); result.failed())
        return toResult (result);

    const auto removedName = (*it)->getName();
    playlists.erase (it);
    m_impl->markDirty();

    if (m_impl->analysisAvailable())
        m_impl->syncAnalysisNames (m_impl->m_analysisDatabase->deletePlaylist (removedName), "removing " + removedName);

    return MBoxResult::ok();
}

std::vector<std::string> MBoxCoreAudio::getPlaylistNames() const
{
    MBOX_CHECK_API_THREAD();

    std::vector<std::string> names;

    for (const auto& playlist : m_impl->m_playlists)
        names.push_back (playlist->getName().toStdString());

    return names;
}

MBoxResult MBoxCoreAudio::movePlaylistPosition (const std::string& name, int to)
{
    MBOX_REQUIRE_API_THREAD();

    auto& playlists = m_impl->m_playlists;
    auto it = std::find_if (playlists.begin(), playlists.end(),
                            [&] (const auto& playlist) { return playlist->getName().equalsIgnoreCase (juce::String (name)); });

    if (it == playlists.end())
        return MBoxResult::fail ("No playlist " + name);

    if (to < 0 || to >= (int) playlists.size())
        return MBoxResult::fail ("Position " + std::to_string (to) + " is outside the playlist list");

    auto playlist = std::move (*it);
    playlists.erase (it);
    playlists.insert (playlists.begin() + to, std::move (playlist));
    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::renamePlaylist (const std::string& playlistName, const std::string& newName)
{
    MBOX_REQUIRE_API_THREAD();

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    if (const auto result = validateItemName (newName); result.failed())
        return toResult (result);

    if (auto* existing = m_impl->findPlaylist (newName); existing != nullptr && existing != playlist)
        return MBoxResult::fail ("A playlist named " + newName + " already exists");

    const auto oldName = playlist->getName();
    const auto oldDirectory = m_impl->m_storage->getPlaylistDirectory (oldName);

    if (const auto result = m_impl->m_storage->renamePlaylistDirectory (oldName, newName); result.failed())
        return toResult (result);

    playlist->rename (newName);

    for (const auto& song : playlist->getSongs())
        rebaseAudioFiles (*song, oldDirectory, m_impl->m_storage->getPlaylistDirectory (newName));

    if (m_impl->analysisAvailable())
        m_impl->syncAnalysisNames (m_impl->m_analysisDatabase->renamePlaylist (oldName, newName), "renaming " + oldName);

    if (m_impl->m_loadedPlaylist == oldName)
    {
        m_impl->m_loadedPlaylist = newName;

        if (auto* player = m_impl->getRenderer().getPublishedPlayer())
            player->m_playlistName = newName;
    }

    m_impl->markDirty();
    return MBoxResult::ok();
}

//==============================================================================
// Songs
//==============================================================================
MBoxResult MBoxCoreAudio::copyPlaylist (const std::string& playlistName, const std::string& newName)
{
    MBOX_REQUIRE_API_THREAD();

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    if (const auto result = validateItemName (newName); result.failed())
        return toResult (result);

    if (m_impl->findPlaylist (newName) != nullptr)
        return MBoxResult::fail ("A playlist named " + newName + " already exists");

    if (m_impl->m_readOnly)
        return MBoxResult::fail ("The data folder is read-only: it failed to load, or another instance owns it");

    const auto& storage = *m_impl->m_storage;
    const auto from = storage.getPlaylistDirectory (playlist->getName());
    const auto to = storage.getPlaylistDirectory (newName);

    if (to.exists())
        return MBoxResult::fail ("A folder named " + newName + " already exists in the data folder");

    // The songs' files (WAVs) come along, so the copy is independent
    if (from.isDirectory() && ! from.copyDirectoryTo (to))
        return MBoxResult::fail ("Unable to copy the folder of " + playlistName);

    auto copy = std::make_unique<MBoxPlaylist> (*playlist);

    if (const auto result = copy->rename (newName); result.failed())
        return toResult (result);

    for (const auto& songName : copy->getSongNames())
        rebaseAudioFiles (*copy->getSongInstance (songName), from, to);

    auto& playlists = m_impl->m_playlists;
    const auto position = std::find_if (playlists.begin(), playlists.end(), [&] (const auto& p) { return p.get() == playlist; });
    playlists.insert (std::next (position), std::move (copy));
    m_impl->markDirty();

    if (m_impl->analysisAvailable())
        m_impl->syncAnalysisNames (m_impl->m_analysisDatabase->copyPlaylist (playlist->getName(), newName), "copying " + playlist->getName());

    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::addSong (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    if (const auto result = playlist->addSong (juce::String (songName)); result.failed())
        return toResult (result);

    m_impl->markDirty();
    m_impl->rebuildIfLoaded (playlist->getName());
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::removeSong (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    auto* song = playlist->getSongInstance (songName);

    if (song == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    const auto isLoaded = m_impl->m_loadedPlaylist.equalsIgnoreCase (playlist->getName());

    if (isLoaded && m_impl->m_selectedSong.equalsIgnoreCase (song->getName()))
    {
        // The next song is selected, or the previous one for the last song: one that stays
        m_impl->getRenderer().stop();
        const auto& songs = playlist->getSongs();
        const auto index = (size_t) playlist->getSongIndex (song->getName());
        m_impl->m_selectedSong = index + 1 < songs.size() ? songs[index + 1]->getName()
                               : index > 0                ? songs[index - 1]->getName()
                                                          : juce::String();
    }

    if (const auto result = m_impl->m_storage->trashSongDirectory (playlist->getName(), song->getName()); result.failed())
        return toResult (result);

    const auto removedName = song->getName();
    playlist->removeSong (removedName);
    m_impl->markDirty();

    if (m_impl->analysisAvailable())
        m_impl->syncAnalysisNames (m_impl->m_analysisDatabase->deleteSong (playlist->getName(), removedName), "removing " + removedName);

    if (isLoaded && playlist->getSongs().empty())
        m_impl->unloadPlaylist();
    else
        m_impl->rebuildIfLoaded (playlist->getName());

    return MBoxResult::ok();
}

std::vector<std::string> MBoxCoreAudio::getSongNames (const std::string& playlistName) const
{
    MBOX_CHECK_API_THREAD();

    if (auto* playlist = m_impl->findPlaylist (playlistName))
        return toStdStrings (playlist->getSongNames());

    return {};
}

MBoxResult MBoxCoreAudio::moveSong (const std::string& playlistName, const std::string& songName, int to)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    if (const auto result = playlist->moveSong (songName, to); result.failed())
        return toResult (result);

    m_impl->markDirty();
    m_impl->rebuildIfLoaded (playlist->getName());
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::renameSong (const std::string& playlistName, const std::string& songName, const std::string& newName)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    auto* song = playlist->getSongInstance (songName);

    if (song == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    if (const auto result = validateItemName (newName); result.failed())
        return toResult (result);

    if (auto* existing = playlist->getSongInstance (newName); existing != nullptr && existing != song)
        return MBoxResult::fail ("Playlist " + playlistName + " already has a song named " + newName);

    const auto oldName = song->getName();
    auto& storage = *m_impl->m_storage;

    if (const auto result = storage.renameSongDirectory (playlist->getName(), oldName, newName); result.failed())
        return toResult (result);

    playlist->renameSong (oldName, newName);
    rebaseAudioFiles (*song, storage.getSongDirectory (playlist->getName(), oldName),
                      storage.getSongDirectory (playlist->getName(), newName));

    if (m_impl->analysisAvailable())
        m_impl->syncAnalysisNames (m_impl->m_analysisDatabase->renameSong (playlist->getName(), oldName, newName), "renaming " + oldName);

    if (m_impl->m_selectedSong == oldName && m_impl->m_loadedPlaylist.equalsIgnoreCase (playlist->getName()))
        m_impl->m_selectedSong = newName;

    m_impl->markDirty();
    m_impl->rebuildIfLoaded (playlist->getName());
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::selectSong (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);

    if (playlist == nullptr)
        return MBoxResult::fail ("No playlist " + playlistName);

    const auto songIndex = playlist->getSongIndex (songName);

    if (songIndex < 0)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    const auto& songs = playlist->getSongs();

    if (m_impl->m_loadedPlaylist == playlist->getName() && ! m_impl->m_loading)
    {
        m_impl->getRenderer().selectSong (songIndex);
        m_impl->m_selectedSong = songs[(size_t) songIndex]->getName();

        auto data = makeObject();
        set (data, "playlist", m_impl->m_loadedPlaylist);
        set (data, "song", m_impl->m_selectedSong);
        m_impl->emit (MBoxComAPI::Event::songChanged, data);
        return MBoxResult::ok();
    }

    m_impl->getRenderer().stop();
    m_impl->startLoad (playlist->getName(), songs[(size_t) songIndex]->getName(), true);
    return MBoxResult::ok();
}

//==============================================================================
// Direct model access, for the UI
//==============================================================================
MBoxSong* MBoxCoreAudio::getSongInstance (const std::string& playlistName, const std::string& songName)
{
    MBOX_CHECK_API_THREAD();

    if (auto* playlist = m_impl->findPlaylist (playlistName))
        return playlist->getSongInstance (songName);

    return nullptr;
}

MBoxRig* MBoxCoreAudio::getRig()                    { MBOX_CHECK_API_THREAD(); return &m_impl->m_rig; }
MBoxBank* MBoxCoreAudio::getBanks()                 { MBOX_CHECK_API_THREAD(); return m_impl->m_banks.data(); }
MBoxAudioEngine* MBoxCoreAudio::getAudioEngine()    { MBOX_CHECK_API_THREAD(); return m_impl->m_audioEngine.get(); }
MBoxPluginHost* MBoxCoreAudio::getPluginHost()      { MBOX_CHECK_API_THREAD(); return m_impl->m_pluginHost.get(); }

MBoxResult MBoxCoreAudio::songChanged (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);
    auto* song = getSongInstance (playlistName, songName);

    if (song == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    // An edit of a physical track is an edit of its player, in every song
    bool playersChanged = false;
    const auto applied = playlist->applySongEdit (*song, playersChanged);

    m_impl->markDirty();

    if (playersChanged)
    {
        if (m_impl->m_loadedPlaylist.isNotEmpty() && m_impl->m_loadedPlaylist.equalsIgnoreCase (playlist->getName()))
            m_impl->startLoad (m_impl->m_loadedPlaylist, m_impl->m_selectedSong, false, allSongsChanged);
    }
    else
    {
        m_impl->rebuildSongIfLoaded (playlistName, songName);
    }

    if (m_impl->m_loadedPlaylist.equalsIgnoreCase (playlist->getName()))
        m_impl->pushPlayerSettings();

    return applied.wasOk() ? MBoxResult::ok() : MBoxResult::fail (applied.getErrorMessage().toStdString());
}

MBoxResult MBoxCoreAudio::metronomeChanged (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    if (getSongInstance (playlistName, songName) == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    m_impl->markDirty();
    m_impl->pushMetronomeStates();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::importAudioFile (const std::string& playlistName, const std::string& songName, int trackId,
                                           const std::string& filePath)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* playlist = m_impl->findPlaylist (playlistName);
    auto* song = playlist != nullptr ? playlist->getSongInstance (songName) : nullptr;

    if (song == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    if (dynamic_cast<MBoxAudioTrack*> (song->getTrack (trackId)) == nullptr)
        return MBoxResult::fail ("No audio track " + std::to_string (trackId));

    if (m_impl->m_readOnly)
        return MBoxResult::fail ("The data folder is read-only: it failed to load, or another instance owns it");

    const juce::File source { juce::String (filePath) };

    if (! source.existsAsFile())
        return MBoxResult::fail ("No file " + filePath);

    // Checks the format before copying anything (the track keeps its file on failure)
    MBoxSong check (*song);

    if (const auto result = check.setAudioFile (trackId, source); result.failed())
        return toResult (result);

    const auto mediaDirectory = m_impl->m_storage->getMediaDirectory (playlist->getName(), song->getName());
    auto destination = mediaDirectory.getChildFile (source.getFileName());

    if (destination != source)
    {
        if (destination.existsAsFile() && ! destination.hasIdenticalContentTo (source))
            destination = destination.getNonexistentSibling();

        if (! destination.existsAsFile())
        {
            if (const auto result = mediaDirectory.createDirectory(); result.failed())
                return toResult (result);

            if (! source.copyFileTo (destination))
                return MBoxResult::fail ("Unable to copy " + filePath + " to " + destination.getFullPathName().toStdString());
        }
    }

    if (const auto result = song->setAudioFile (trackId, destination); result.failed())
        return toResult (result);

    return songChanged (playlistName, songName);
}

MBoxResult MBoxCoreAudio::rigChanged()
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
        m_impl->pushBusToRenderer (bus);

    m_impl->pushDmxSettings();
    m_impl->markDirty();
    m_impl->rebuildIfLoaded (m_impl->m_loadedPlaylist);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::banksChanged()
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    m_impl->markDirty();
    m_impl->rebuildIfLoaded (m_impl->m_loadedPlaylist);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::save()
{
    MBOX_REQUIRE_API_THREAD();

    return toResult (m_impl->doSave());
}

//==============================================================================
// Transport
//==============================================================================
MBoxResult MBoxCoreAudio::play()
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->m_loading)
        return MBoxResult::fail ("A playlist is loading");

    if (m_impl->m_loadedPlaylist.isEmpty())
        return MBoxResult::fail ("No playlist loaded: select a song first");

    // An armed song plays its analysis range instead (spec §6.1)
    if (m_impl->isSelectedSongArmed())
        return startAnalysis();

    return m_impl->getRenderer().play() ? MBoxResult::ok() : MBoxResult::fail ("The audio engine isn't taking commands (no audio callback is running)");
}

MBoxResult MBoxCoreAudio::pause()
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->getRenderer().pause() ? MBoxResult::ok() : MBoxResult::fail ("The audio engine isn't taking commands (no audio callback is running)");
}

MBoxResult MBoxCoreAudio::stop()
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->getRenderer().stop() ? MBoxResult::ok() : MBoxResult::fail ("The audio engine isn't taking commands (no audio callback is running)");
}

MBoxResult MBoxCoreAudio::playFrom (const std::string& position)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->m_loading)
        return MBoxResult::fail ("A playlist is loading");

    auto* song = m_impl->getSelectedSong();

    if (song == nullptr)
        return MBoxResult::fail ("No playlist loaded: select a song first");

    Bar bar;
    const auto timeline = song->getTimeline();

    if (! Bar::fromString (position, bar) || ! timeline.isValidPosition (bar))
        return MBoxResult::fail ("Invalid position " + position);

    return m_impl->getRenderer().playFrom (timeline.barToFrames (bar)) ? MBoxResult::ok() : MBoxResult::fail ("The audio engine isn't taking commands (no audio callback is running)");
}

MBoxTransportInfo MBoxCoreAudio::getTransportInfo() const
{
    MBOX_CHECK_API_THREAD();

    MBoxTransportInfo info;
    const auto status = m_impl->getRenderer().getStatus();
    info.m_state = toString (status.m_state);
    info.m_loading = m_impl->m_loading;
    info.m_loadingProgress = m_impl->m_loadProgress;

    if (m_impl->m_loading)
        info.m_loadingPlaylist = m_impl->m_loadingPlaylist.toStdString();

    auto* player = m_impl->getRenderer().getPublishedPlayer();

    if (player == nullptr || ! juce::isPositiveAndBelow (status.m_songIndex, (int) player->m_songs.size()))
        return info;

    const auto& song = *player->m_songs[(size_t) status.m_songIndex];
    const auto& timeline = song.m_timeline;
    const auto position = timeline.framesToBar (status.m_position);
    const auto signature = timeline.getSignatureAtBar (position.m_bar);

    info.m_playlist = player->m_playlistName.toStdString();
    info.m_song = song.m_name.toStdString();
    info.m_position = position.toString();
    info.m_bpm = timeline.getTempoAtTicks (timeline.barToTicks (position));
    info.m_numerator = signature.m_numerator;
    info.m_denominator = signature.m_denominator;
    return info;
}

//==============================================================================
// Mixing
//==============================================================================
MBoxResult MBoxCoreAudio::setTrackVolume (int bus, int trackId, double volumeDb)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeTrackMix (bus, trackId, [&] (MBoxTrackMix& mix) { mix.m_volume = juce::jmin (maxVolumeDb, volumeDb); });
}

MBoxResult MBoxCoreAudio::setTrackBalance (int bus, int trackId, double balance)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeTrackMix (bus, trackId, [&] (MBoxTrackMix& mix) { mix.m_balance = juce::jlimit (-1.0, 1.0, balance); });
}

MBoxResult MBoxCoreAudio::setTrackMute (int bus, int trackId, bool mute)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeTrackMix (bus, trackId, [&] (MBoxTrackMix& mix) { mix.m_mute = mute; });
}

MBoxResult MBoxCoreAudio::setTrackSolo (int bus, int trackId, bool solo)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeTrackMix (bus, trackId, [&] (MBoxTrackMix& mix) { mix.m_solo = solo; });
}

MBoxResult MBoxCoreAudio::setTrackMonitor (int trackId, bool on)
{
    MBOX_REQUIRE_API_THREAD();

    MBoxPlaylist* playlist = nullptr;
    MBoxPhysicalTrack* physical = nullptr;

    if (auto result = m_impl->findSelectedPlayer (trackId, playlist, physical); ! result.m_ok)
        return result;

    playlist->setPlayerMonitored (physical->getPlayerId(), on);
    m_impl->markDirty();
    m_impl->pushPlayerSettings();

    auto data = makeObject();
    set (data, "track", trackId);
    set (data, "monitor", on);
    m_impl->emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setTrackInput (int trackId, int input)
{
    MBOX_REQUIRE_API_THREAD();

    MBoxPlaylist* playlist = nullptr;
    MBoxPhysicalTrack* physical = nullptr;

    if (auto result = m_impl->findSelectedPlayer (trackId, playlist, physical); ! result.m_ok)
        return result;

    if (input < 1 || input > maxDeviceChannels)
        return MBoxResult::fail ("Invalid input " + std::to_string (input));

    playlist->setPlayerInput (physical->getPlayerId(), input - 1);
    m_impl->markDirty();
    m_impl->pushPlayerSettings();

    auto data = makeObject();
    set (data, "track", trackId);
    set (data, "input", input);
    m_impl->emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setTrackDIOutput (int trackId, int output)
{
    MBOX_REQUIRE_API_THREAD();

    MBoxPlaylist* playlist = nullptr;
    MBoxPhysicalTrack* physical = nullptr;

    if (auto result = m_impl->findSelectedPlayer (trackId, playlist, physical); ! result.m_ok)
        return result;

    if (output < 0 || output > maxDeviceChannels)
        return MBoxResult::fail ("Invalid DI output " + std::to_string (output));

    playlist->setPlayerDIOutput (physical->getPlayerId(), output - 1);
    m_impl->markDirty();
    m_impl->pushPlayerSettings();

    auto data = makeObject();
    set (data, "track", trackId);
    set (data, "diOutput", output);
    m_impl->emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setTrackAlignmentGroup (int trackId, int group)
{
    MBOX_REQUIRE_API_THREAD();

    MBoxPlaylist* playlist = nullptr;
    MBoxPhysicalTrack* physical = nullptr;

    if (auto result = m_impl->findSelectedPlayer (trackId, playlist, physical); ! result.m_ok)
        return result;

    if (group < 0 || group > maxAlignmentGroups)
        return MBoxResult::fail ("Invalid alignment group " + std::to_string (group) + " (0 for none, up to "
                                 + std::to_string (maxAlignmentGroups) + ")");

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    if (physical->getAlignmentGroup() == group)
        return MBoxResult::ok();

    playlist->setPlayerAlignmentGroup (physical->getPlayerId(), group);
    m_impl->markDirty();

    // The group's padding is made by a full build
    m_impl->rebuildIfLoaded (m_impl->m_loadedPlaylist);

    auto data = makeObject();
    set (data, "track", trackId);
    set (data, "alignmentGroup", group);
    m_impl->emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setTrackInstrument (int trackId, MBoxInstrumentType instrument)
{
    MBOX_REQUIRE_API_THREAD();

    auto* song = m_impl->getSelectedSong();

    if (song == nullptr)
        return MBoxResult::fail ("No song selected");

    auto* track = song->getTrack (trackId);

    if (track == nullptr || (track->getType() != TrackType::Audio && track->getType() != TrackType::Physical))
        return MBoxResult::fail ("Track " + std::to_string (trackId) + " is not an audio or physical track");

    if (instrument == MBoxInstrumentType::MixBus)
        return MBoxResult::fail ("mixBus is for masters only");

    // A physical track's instrument is its player's, in every song
    auto* physical = dynamic_cast<MBoxPhysicalTrack*> (track);
    auto* playlist = m_impl->findPlaylist (m_impl->m_loadedPlaylist);

    if (physical != nullptr && playlist != nullptr && playlist->getPlayer (physical->getPlayerId()) != nullptr)
        playlist->setPlayerInstrument (physical->getPlayerId(), instrument);
    else
        track->setInstrumentType (instrument);

    m_impl->markDirty();

    auto data = makeObject();
    set (data, "track", trackId);
    set (data, "instrument", juce::String (toString (instrument)));
    m_impl->emit (MBoxComAPI::Event::mixChanged, data);
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setBusVolume (int bus, double volumeDb)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeBus (bus, [&] (MBoxMixBus& settings) { settings.setMasterVolume (volumeDb); });
}

MBoxResult MBoxCoreAudio::setBusBalance (int bus, double balance)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeBus (bus, [&] (MBoxMixBus& settings) { settings.setMasterBalance (balance); });
}

MBoxResult MBoxCoreAudio::setMetronomeVolume (int bus, double volumeDb)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeBus (bus, [&] (MBoxMixBus& settings) { settings.setClickVolume (volumeDb); });
}

MBoxResult MBoxCoreAudio::setMetronomeInMix (int bus, bool on)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->changeBus (bus, [on] (MBoxMixBus& b) { b.setClickOn (on); });
}

MBoxResult MBoxCoreAudio::setLiveBypassesMaster (int bus, bool bypass)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    return m_impl->changeBus (bus, [bypass] (MBoxMixBus& b) { b.setLiveBypassesMaster (bypass); });
}

bool MBoxCoreAudio::getLiveBypassesMaster (int bus) const
{
    MBOX_CHECK_API_THREAD();

    return bus >= 1 && bus <= numberOfMixBus && m_impl->m_rig.m_mixBuses[(size_t) bus - 1].doesLiveBypassMaster();
}

float MBoxCoreAudio::takeTrackPeak (int bus, int trackId)
{
    MBOX_CHECK_API_THREAD();

    if (bus < 1 || bus > numberOfMixBus)
        return 0.0f;

    if (auto* song = m_impl->getRuntimeSong (m_impl->m_selectedSong))
        if (auto* track = song->findTrack (trackId))
            return track->m_mix[(size_t) bus - 1]->takePeak();

    return 0.0f;
}

float MBoxCoreAudio::takeMasterPeak (int bus)     { return m_impl->getRenderer().takeMasterPeak (bus); }
float MBoxCoreAudio::takeMetronomePeak (int bus)  { return m_impl->getRenderer().takeMetronomePeak (bus); }
float MBoxCoreAudio::takeInputPeak (int input)    { return m_impl->getRenderer().takeInputPeak (input - 1); }

MBoxResult MBoxCoreAudio::setMetronomeState (const std::string& state)
{
    MBOX_REQUIRE_API_THREAD();

    MetronomeState metronome;

    if (! fromString (state, metronome))
        return MBoxResult::fail ("Unknown metronome state " + state + " (expected off, fourCountdownOnly or on)");

    auto* song = m_impl->getSelectedSong();

    if (song == nullptr)
        return MBoxResult::fail ("No song selected");

    song->setMetronomeState (metronome);
    m_impl->markDirty();
    m_impl->pushMetronomeStates();
    return MBoxResult::ok();
}

std::string MBoxCoreAudio::getMixJson (int bus) const
{
    MBOX_CHECK_API_THREAD();

    juce::Array<juce::var> tracks;
    auto* song = m_impl->getSelectedSong();

    if (song != nullptr && bus >= 1 && bus <= numberOfMixBus)
    {
        for (const auto& trackMix : song->getMix (bus))
        {
            auto* track = song->getTrack (trackMix.m_trackId);
            auto entry = makeObject();
            set (entry, "trackId", trackMix.m_trackId);
            set (entry, "name", track != nullptr ? track->getName() : juce::String());
            set (entry, "type", juce::String (track != nullptr ? toString (track->getType()) : ""));
            set (entry, "volume", trackMix.m_volume);
            set (entry, "balance", trackMix.m_balance);
            set (entry, "mute", trackMix.m_mute);
            set (entry, "solo", trackMix.m_solo);

            if (const auto* physical = dynamic_cast<const MBoxPhysicalTrack*> (track))
            {
                set (entry, "monitor", physical->isMonitored());
                set (entry, "input", physical->getPhysicalInput() + 1);
                set (entry, "diOutput", physical->getDIOutput() + 1);
                set (entry, "alignmentGroup", physical->getAlignmentGroup());
            }

            if (track != nullptr && (track->getType() == TrackType::Audio || track->getType() == TrackType::Physical))
                set (entry, "instrument", juce::String (toString (track->getInstrumentType())));

            tracks.add (entry);
        }
    }

    return toCompactJson (tracks);
}

//==============================================================================
// Effects
//==============================================================================
std::vector<MBoxEffectInfo> MBoxCoreAudio::getEffects (const MBoxEffectTarget& target) const
{
    MBOX_CHECK_API_THREAD();

    std::vector<MBoxEffectInfo> result;
    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (auto* effects = m_impl->getModelEffects (target, m_impl->m_loadedPlaylist, m_impl->m_selectedSong))
    {
        for (size_t i = 0; i < effects->size(); ++i)
        {
            const auto& effect = (*effects)[i];
            MBoxEffectInfo info;
            info.m_name = effect.m_name.toStdString();
            info.m_manufacturer = effect.m_manufacturer.toStdString();
            info.m_bypassed = effect.m_bypassed;
            info.m_instanceId = effect.m_instanceId.toStdString();
            info.m_format = effect.m_format.toStdString();
            info.m_category = m_impl->m_pluginHost->findDescription (effect).category.toStdString();
            info.m_position = (int) i;

            // The running instances (one per input for a bank slot)
            for (const auto* chain : chains)
                if (chain != nullptr)
                    if (const auto* plugin = chain->getPlugin ((int) i))
                        info.m_latencySamples = juce::jmax (info.m_latencySamples, plugin->getLatencySamples());

            result.push_back (info);
        }
    }

    return result;
}

std::vector<MBoxParameterInfo> MBoxCoreAudio::getEffectParameters (const MBoxEffectTarget& target, int effectIndex) const
{
    MBOX_CHECK_API_THREAD();

    std::vector<MBoxParameterInfo> result;
    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (chains.empty())
        return result;

    if (auto* plugin = chains.front()->getPlugin (effectIndex))
    {
        for (auto* parameter : plugin->getParameters())
        {
            auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (parameter);

            if (hosted == nullptr)
                continue;

            MBoxParameterInfo info;
            info.m_id = hosted->getParameterID().toStdString();
            info.m_name = parameter->getName (64).toStdString();
            info.m_value = parameter->getValue();
            const auto text = parameter->getText (info.m_value, 64);
            const auto label = parameter->getLabel();
            info.m_text = text.toStdString();
            info.m_label = label.toStdString();
            info.m_defaultValue = parameter->getDefaultValue();
            info.m_numSteps = parameter->getNumSteps();
            info.m_discrete = parameter->isDiscrete();
            info.m_boolean = parameter->isBoolean();
            info.m_automatable = parameter->isAutomatable();

            if (info.m_discrete)
                for (const auto& choice : parameter->getAllValueStrings())
                    info.m_valueStrings.push_back (choice.toStdString());

            std::tie (info.m_physicalValue, info.m_physicalUnit) = physicalValueOf (text, label);
            result.push_back (std::move (info));
        }
    }

    return result;
}

MBoxResult MBoxCoreAudio::setEffectParameter (const MBoxEffectTarget& target, int effectIndex, const std::string& parameterId, float value)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (chains.empty())
        return MBoxResult::fail ("This effect isn't running: load a playlist that uses it first");

    bool found = false;

    for (auto* chain : chains)
        if (auto* plugin = chain->getPlugin (effectIndex))
            for (auto* parameter : plugin->getParameters())
                if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (parameter))
                    if (hosted->getParameterID() == juce::String (parameterId))
                    {
                        parameter->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, value));
                        found = true;
                    }

    if (! found)
        return MBoxResult::fail ("No parameter " + parameterId + " in effect " + std::to_string (effectIndex));

    m_impl->m_touchedEffects.push_back ({ target, effectIndex, m_impl->m_loadedPlaylist, m_impl->m_selectedSong });
    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setEffectBypass (const MBoxEffectTarget& target, int effectIndex, bool bypassed)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto* effects = m_impl->getModelEffects (target, m_impl->m_loadedPlaylist, m_impl->m_selectedSong);

    if (effects == nullptr || ! juce::isPositiveAndBelow (effectIndex, (int) effects->size()))
        return MBoxResult::fail ("No effect " + std::to_string (effectIndex) + " there");

    (*effects)[(size_t) effectIndex].m_bypassed = bypassed;

    for (auto* chain : m_impl->getRuntimeChains (target, m_impl->m_selectedSong))
        chain->setBypassed (effectIndex, bypassed);

    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setEffectParameters (const MBoxEffectTarget& target, int effectIndex,
                                               const std::vector<std::pair<std::string, float>>& values)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (chains.empty() || chains.front()->getPlugin (effectIndex) == nullptr)
        return MBoxResult::fail ("This effect isn't running: load a playlist that uses it first");

    // Every id is checked before anything changes
    for (const auto& [id, value] : values)
    {
        bool found = false;

        for (auto* parameter : chains.front()->getPlugin (effectIndex)->getParameters())
            if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (parameter))
                found = found || hosted->getParameterID() == juce::String (id);

        if (! found)
            return MBoxResult::fail ("No parameter " + id + " in effect " + std::to_string (effectIndex));
    }

    for (auto* chain : chains)
        if (auto* plugin = chain->getPlugin (effectIndex))
            for (auto* parameter : plugin->getParameters())
                if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (parameter))
                    for (const auto& [id, value] : values)
                        if (hosted->getParameterID() == juce::String (id))
                            parameter->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, value));

    m_impl->m_touchedEffects.push_back ({ target, effectIndex, m_impl->m_loadedPlaylist, m_impl->m_selectedSong });
    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxEffectChainLatency MBoxCoreAudio::getEffectChainLatency (const MBoxEffectTarget& target) const
{
    MBOX_CHECK_API_THREAD();

    MBoxEffectChainLatency latency;
    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);
    auto* player = m_impl->getRenderer().getPublishedPlayer();

    for (const auto* chain : chains)
    {
        if (chain == nullptr)
            continue;

        latency.m_running = true;
        latency.m_latencySamples = juce::jmax (latency.m_latencySamples, chain->getLatencySamples());
        latency.m_padding = juce::jmax (latency.m_padding, chain->getTotalLatencySamples() - chain->getLatencySamples());
    }

    if (! latency.m_running || player == nullptr)
        return latency;

    // An offender: the same rules as MBoxLatencyInfo::m_warnings
    const auto threshold = m_impl->m_rig.m_liveLatencyWarningSamples;

    if (threshold <= 0 || latency.m_latencySamples <= threshold)
        return latency;

    switch (target.m_kind)
    {
        case MBoxEffectTarget::Kind::Slot:
            latency.m_warning = true;  // running: a live input uses it
            break;

        case MBoxEffectTarget::Kind::Insert:
            if (auto* song = m_impl->getRuntimeSong (m_impl->m_selectedSong))
                if (auto* track = song->findTrack (target.m_track))
                    latency.m_warning = track->m_strip != nullptr;
            break;

        case MBoxEffectTarget::Kind::Master:
            latency.m_warning = ! player->m_strips.empty() && ! getLiveBypassesMaster (target.m_bus);
            break;
    }

    return latency;
}

int MBoxCoreAudio::findEffect (const MBoxEffectTarget& target, const std::string& instanceId) const
{
    MBOX_CHECK_API_THREAD();

    if (auto* effects = m_impl->getModelEffects (target, m_impl->m_loadedPlaylist, m_impl->m_selectedSong))
        for (size_t i = 0; i < effects->size(); ++i)
            if ((*effects)[i].m_instanceId == juce::String (instanceId))
                return (int) i;

    return -1;
}

std::vector<MBoxAvailableEffect> MBoxCoreAudio::getAvailableEffects() const
{
    MBOX_CHECK_API_THREAD();

    std::vector<MBoxAvailableEffect> result;

    for (const auto& description : m_impl->m_pluginHost->getKnownPlugins())
    {
        if (description.isInstrument)
            continue;

        MBoxAvailableEffect effect;
        effect.m_name = description.name.toStdString();
        effect.m_manufacturer = description.manufacturerName.toStdString();
        effect.m_format = description.pluginFormatName.toStdString();
        effect.m_category = description.category.toStdString();
        effect.m_identifier = description.fileOrIdentifier.toStdString();
        effect.m_uniqueId = description.uniqueId;
        effect.m_numInputs = description.numInputChannels;
        effect.m_numOutputs = description.numOutputChannels;
        result.push_back (effect);
    }

    return result;
}

MBoxResult MBoxCoreAudio::addEffect (const MBoxEffectTarget& target, const MBoxAvailableEffect& plugin, int position,
                                     std::string* instanceId)
{
    MBOX_REQUIRE_API_THREAD();

    std::optional<juce::PluginDescription> description;

    for (const auto& known : m_impl->m_pluginHost->getKnownPlugins())
        if (known.name == juce::String (plugin.m_name) && known.manufacturerName == juce::String (plugin.m_manufacturer)
            && known.pluginFormatName == juce::String (plugin.m_format) && (plugin.m_uniqueId == 0 || known.uniqueId == plugin.m_uniqueId))
            description = known;

    if (! description.has_value())
        return MBoxResult::fail ("No installed plugin " + plugin.m_name + " (" + plugin.m_format + ") by " + plugin.m_manufacturer);

    auto effect = MBoxEffect::fromDescription (*description);

    return m_impl->structuralEffectChange (target, [&] (std::vector<MBoxEffect>& effects)
    {
        const auto at = position < 0 || position > (int) effects.size() ? (int) effects.size() : position;
        effects.insert (effects.begin() + at, effect);

        if (instanceId != nullptr)
            *instanceId = effect.m_instanceId.toStdString();

        return MBoxResult::ok();
    });
}

MBoxResult MBoxCoreAudio::removeEffect (const MBoxEffectTarget& target, int effectIndex)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->structuralEffectChange (target, [&] (std::vector<MBoxEffect>& effects)
    {
        if (! juce::isPositiveAndBelow (effectIndex, (int) effects.size()))
            return MBoxResult::fail ("No effect " + std::to_string (effectIndex) + " there");

        effects.erase (effects.begin() + effectIndex);
        return MBoxResult::ok();
    });
}

MBoxResult MBoxCoreAudio::moveEffect (const MBoxEffectTarget& target, int effectIndex, int newPosition)
{
    MBOX_REQUIRE_API_THREAD();

    return m_impl->structuralEffectChange (target, [&] (std::vector<MBoxEffect>& effects)
    {
        if (! juce::isPositiveAndBelow (effectIndex, (int) effects.size()) || ! juce::isPositiveAndBelow (newPosition, (int) effects.size()))
            return MBoxResult::fail ("Positions must be within the chain (0 to " + std::to_string ((int) effects.size() - 1) + ")");

        auto effect = effects[(size_t) effectIndex];
        effects.erase (effects.begin() + effectIndex);
        effects.insert (effects.begin() + newPosition, effect);
        return MBoxResult::ok();
    });
}

std::vector<MBoxEffectPreset> MBoxCoreAudio::getEffectPresets (const MBoxEffectTarget& target, int effectIndex) const
{
    MBOX_CHECK_API_THREAD();

    std::vector<MBoxEffectPreset> presets;
    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (! chains.empty())
        if (auto* plugin = chains.front()->getPlugin (effectIndex))
            for (int i = 0; i < plugin->getNumPrograms(); ++i)
                presets.push_back ({ i, plugin->getProgramName (i).toStdString() });

    return presets;
}

MBoxResult MBoxCoreAudio::loadEffectPreset (const MBoxEffectTarget& target, int effectIndex, int presetIndex)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    const auto chains = m_impl->getRuntimeChains (target, m_impl->m_selectedSong);

    if (chains.empty() || chains.front()->getPlugin (effectIndex) == nullptr)
        return MBoxResult::fail ("This effect isn't running: load a playlist that uses it first");

    if (! juce::isPositiveAndBelow (presetIndex, chains.front()->getPlugin (effectIndex)->getNumPrograms()))
        return MBoxResult::fail ("No preset " + std::to_string (presetIndex));

    for (auto* chain : chains)
        if (auto* plugin = chain->getPlugin (effectIndex))
            plugin->setCurrentProgram (presetIndex);

    m_impl->m_touchedEffects.push_back ({ target, effectIndex, m_impl->m_loadedPlaylist, m_impl->m_selectedSong });
    m_impl->markDirty();
    return MBoxResult::ok();
}

std::vector<juce::AudioPluginInstance*> MBoxCoreAudio::getRunningPlugins (const MBoxEffectTarget& target, int effectIndex)
{
    MBOX_CHECK_API_THREAD();

    std::vector<juce::AudioPluginInstance*> plugins;

    for (auto* chain : m_impl->getRuntimeChains (target, m_impl->m_selectedSong))
        if (auto* plugin = chain->getPlugin (effectIndex))
            plugins.push_back (plugin);

    return plugins;
}

MBoxResult MBoxCoreAudio::effectChanged (const MBoxEffectTarget& target, int effectIndex)
{
    MBOX_REQUIRE_API_THREAD();

    auto* effects = m_impl->getModelEffects (target, m_impl->m_loadedPlaylist, m_impl->m_selectedSong);

    if (effects == nullptr || ! juce::isPositiveAndBelow (effectIndex, (int) effects->size()))
        return MBoxResult::fail ("No effect " + std::to_string (effectIndex) + " there");

    auto& touched = m_impl->m_touchedEffects;
    const auto already = std::any_of (touched.begin(), touched.end(), [&] (const auto& t)
    {
        return t.m_effectIndex == effectIndex && t.m_target.m_kind == target.m_kind && t.m_target.m_bank == target.m_bank
            && t.m_target.m_slot == target.m_slot && t.m_target.m_bus == target.m_bus && t.m_target.m_track == target.m_track
            && t.m_playlist == m_impl->m_loadedPlaylist && t.m_song == m_impl->m_selectedSong;
    });

    if (! already)
        touched.push_back ({ target, effectIndex, m_impl->m_loadedPlaylist, m_impl->m_selectedSong });

    m_impl->markDirty();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::scanForPlugins()
{
    MBOX_REQUIRE_API_THREAD();

    return toResult (m_impl->m_pluginHost->scanForPlugins());
}

//==============================================================================
// Audio devices
//==============================================================================
std::vector<std::string> MBoxCoreAudio::getAvailableDeviceTypes() const
{
    MBOX_CHECK_API_THREAD();

    return toStdStrings (m_impl->m_audioEngine->getAvailableDeviceTypes());
}

std::vector<std::string> MBoxCoreAudio::getAvailableDeviceNames (const std::string& type, bool forInput) const
{
    MBOX_CHECK_API_THREAD();

    return toStdStrings (m_impl->m_audioEngine->getAvailableDeviceNames (type, forInput));
}

MBoxDeviceInfo MBoxCoreAudio::getCurrentDevice() const
{
    MBOX_CHECK_API_THREAD();

    const auto settings = m_impl->m_audioEngine->getCurrentDeviceSettings();
    MBoxDeviceInfo info;
    info.m_type = settings.m_typeName.toStdString();
    info.m_inputDevice = settings.m_inputDeviceName.toStdString();
    info.m_outputDevice = settings.m_outputDeviceName.toStdString();
    info.m_bufferSize = settings.m_bufferSize;
    info.m_sampleRate = m_impl->m_audioEngine->getSampleRate();
    info.m_inputNames = toStdStrings (m_impl->m_audioEngine->getChannelNames (true));
    info.m_outputNames = toStdStrings (m_impl->m_audioEngine->getChannelNames (false));
    info.m_numInputs = (int) info.m_inputNames.size();
    info.m_numOutputs = (int) info.m_outputNames.size();
    return info;
}

MBoxLatencyInfo MBoxCoreAudio::getLatency() const
{
    MBOX_CHECK_API_THREAD();

    const auto& engine = *m_impl->m_audioEngine;
    MBoxLatencyInfo info;
    info.m_sampleRate = engine.getSampleRate();
    info.m_deviceInput = engine.getInputLatency();
    info.m_deviceOutput = engine.getOutputLatency();
    info.m_masterChains.assign ((size_t) numberOfMixBus, 0);
    info.m_warningThreshold = m_impl->m_rig.m_liveLatencyWarningSamples;

    for (int bus = 1; bus <= numberOfMixBus; ++bus)
        info.m_liveBypassesMaster.push_back (getLiveBypassesMaster (bus));

    auto* player = m_impl->getRenderer().getPublishedPlayer();

    if (player == nullptr)
        return info;

    info.m_playlistLoaded = true;
    info.m_recordedReadAhead = player->m_recordedReadAhead;
    info.m_masterAlignment = player->m_maxMasterLatency;

    for (size_t bus = 0; bus < player->m_masterChains.size(); ++bus)
        if (player->m_masterChains[bus] != nullptr)
            info.m_masterChains[bus] = player->m_masterChains[bus]->getLatencySamples();

    // Each live input in the song the transport is in, with the slot at its position
    const auto status = m_impl->getRenderer().getStatus();
    const auto* song = juce::isPositiveAndBelow (status.m_songIndex, (int) player->m_songs.size())
                           ? player->m_songs[(size_t) status.m_songIndex].get() : nullptr;
    const auto* playlist = m_impl->findPlaylist (m_impl->m_loadedPlaylist);

    for (const auto& [playerId, strip] : player->m_strips)
    {
        MBoxLatencyInfo::LiveInput live;
        live.m_playerId = playerId;
        live.m_input = strip->m_input.load();
        live.m_alignmentGroup = strip->m_alignmentGroup;
        live.m_inserts.assign ((size_t) numberOfMixBus, 0);
        live.m_alignmentPadding.assign ((size_t) numberOfMixBus, 0);

        if (const auto* settings = playlist != nullptr ? playlist->getPlayer (playerId) : nullptr)
            live.m_name = settings->m_name.toStdString();

        std::optional<MBoxSlotRef> slot;

        if (song != nullptr)
        {
            for (const auto& track : song->m_tracks)
            {
                if (track.m_strip != strip.get())
                    continue;

                live.m_trackId = track.m_trackId;
                slot = track.getSlotAt (status.m_position);

                for (size_t bus = 0; bus < track.m_inserts.size(); ++bus)
                {
                    if (track.m_inserts[bus] != nullptr)
                    {
                        live.m_inserts[bus] = track.m_inserts[bus]->getLatencySamples();
                        live.m_alignmentPadding[bus] = track.m_inserts[bus]->getTotalLatencySamples() - live.m_inserts[bus];
                    }
                }

                break;
            }
        }

        // The slot chain's own latency, and its padding (an alignment group's) apart
        const auto slotTotal = strip->m_liveInput.getLatencySamples (slot);
        const auto* slotChain = slot.has_value() ? strip->m_liveInput.getSlotChain (*slot) : nullptr;
        live.m_slotChain = slotChain != nullptr ? slotChain->getLatencySamples() : 0;

        for (auto& padding : live.m_alignmentPadding)
            padding += slotTotal - live.m_slotChain;

        info.m_liveInputs.push_back (std::move (live));
    }

    info.m_warnings = m_impl->findLatencyWarnings (*player);
    return info;
}

MBoxResult MBoxCoreAudio::setLiveLatencyWarning (int samples)
{
    MBOX_REQUIRE_API_THREAD();

    if (samples < 0 || samples > MBoxRig::maxLiveLatencyWarning)
        return MBoxResult::fail ("Invalid live latency warning threshold " + std::to_string (samples) + " (0 to "
                                 + std::to_string (MBoxRig::maxLiveLatencyWarning) + " samples)");

    if (m_impl->m_rig.m_liveLatencyWarningSamples != samples)
    {
        m_impl->m_rig.m_liveLatencyWarningSamples = samples;
        m_impl->markDirty();
    }

    return MBoxResult::ok();
}

int MBoxCoreAudio::getLiveLatencyWarning() const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->m_rig.m_liveLatencyWarningSamples;
}

std::vector<int> MBoxCoreAudio::getAvailableBufferSizes() const
{
    MBOX_CHECK_API_THREAD();

    const auto sizes = m_impl->m_audioEngine->getAvailableBufferSizes();
    return { sizes.begin(), sizes.end() };
}

MBoxResult MBoxCoreAudio::setAudioDevice (const std::string& type, const std::string& inputDevice, const std::string& outputDevice)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto& engine = *m_impl->m_audioEngine;

    MBoxDeviceSettings settings;
    settings.m_typeName = type;
    settings.m_inputDeviceName = inputDevice;
    settings.m_outputDeviceName = outputDevice;
    settings.m_bufferSize = m_impl->m_rig.m_device.m_bufferSize;

    // On failure the engine goes back to the previous device, or else runs the null device
    if (const auto result = engine.setDevice (settings); result.failed())
        return toResult (result);

    m_impl->m_rig.m_device = engine.getCurrentDeviceSettings();
    m_impl->m_retryLostDevice = true;
    m_impl->markDirty();
    m_impl->emitDeviceChanged();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setBufferSize (int bufferSize)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    const auto result = m_impl->m_audioEngine->setBufferSize (bufferSize);

    if (result.failed())
        return toResult (result);

    m_impl->m_rig.m_device = m_impl->m_audioEngine->getCurrentDeviceSettings();
    m_impl->markDirty();
    return MBoxResult::ok();
}

//==============================================================================
// Performance and latency measurement
//==============================================================================
MBoxPerformanceInfo MBoxCoreAudio::getPerformance() const
{
    MBOX_CHECK_API_THREAD();

    const auto performance = m_impl->m_audioEngine->getPerformance();
    const auto toMs = [rate = performance.m_sampleRate] (int samples) { return rate > 0.0 ? 1000.0 * samples / rate : 0.0; };

    MBoxPerformanceInfo info;
    info.m_device = performance.m_device;
    info.m_sampleRate = performance.m_sampleRate;
    info.m_bufferSize = performance.m_bufferSize;
    info.m_requestedBufferSize = performance.m_requestedBufferSize;
    info.m_inputLatencySamples = performance.m_inputLatency;
    info.m_outputLatencySamples = performance.m_outputLatency;
    info.m_inputLatencyMs = toMs (performance.m_inputLatency);
    info.m_outputLatencyMs = toMs (performance.m_outputLatency);
    info.m_windowValid = performance.m_windowValid;
    info.m_callbackMeanUs = performance.m_callbackMeanUs;
    info.m_callbackMaxUs = performance.m_callbackMaxUs;
    info.m_load = performance.m_load;
    info.m_peakLoad = performance.m_peakLoad;
    info.m_allTimeMaxUs = performance.m_allTimeMaxUs;
    info.m_overruns = performance.m_overruns;
    info.m_blocks = performance.m_blocks;

    if (performance.m_driverXruns >= 0)
        info.m_driverXruns = performance.m_driverXruns;

    info.m_juceXruns = performance.m_juceXruns;
    info.m_cpuUsage = performance.m_cpuUsage;
    info.m_droppedMidi = (std::int64_t) (m_impl->getRenderer().getDroppedMidiCount() - m_impl->m_droppedMidiBase);
    info.m_stemUnderruns = (std::int64_t) (m_impl->getRenderer().getStemUnderruns() - m_impl->m_stemUnderrunBase);
    info.m_liveThreads = performance.m_liveThreads;
    info.m_liveWorkgroupThreads = performance.m_liveWorkgroupThreads;
    info.m_liveParallelShare = performance.m_liveParallelShare;
    info.m_liveWorkerShare = performance.m_liveWorkerShare;
    info.m_liveParallel = performance.m_liveParallelShare >= 0.5;
    return info;
}

MBoxResult MBoxCoreAudio::resetPerformance()
{
    MBOX_REQUIRE_API_THREAD();

    m_impl->m_audioEngine->resetPerformance();
    m_impl->m_droppedMidiBase = m_impl->getRenderer().getDroppedMidiCount();
    m_impl->m_stemUnderrunBase = m_impl->getRenderer().getStemUnderruns();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::measureLoopbackLatency (int outputChannel, int inputChannel,
                                                  std::function<void (const MBoxLoopbackResult&)> onResult)
{
    MBOX_REQUIRE_API_THREAD();

    auto& impl = *m_impl;
    auto& engine = *impl.m_audioEngine;

    if (engine.isMeasuringLoopback())
        return MBoxResult::fail ("A loopback measurement is already running");

    if (engine.isRunningWithoutDevice())
        return MBoxResult::fail ("No audio device is open: the loopback measurement needs one, with an output patched to an input");

    if (impl.audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    if (impl.getRenderer().getStatus().m_state != TransportState::Stopped)
        return MBoxResult::fail ("Stop the transport first: the loopback measurement only runs while it's stopped");

    if (outputChannel < 1 || inputChannel < 1)
        return MBoxResult::fail ("Channels are 1-based: output " + std::to_string (outputChannel) + ", input " + std::to_string (inputChannel));

    if (const auto result = engine.startLoopbackMeasurement (outputChannel - 1, inputChannel - 1); result.failed())
        return toResult (result);

    impl.m_onLoopbackResult = std::move (onResult);
    return MBoxResult::ok();
}

bool MBoxCoreAudio::isMeasuringLoopbackLatency() const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->m_audioEngine->isMeasuringLoopback();
}

//==============================================================================
// MIDI and DMX
//==============================================================================
std::vector<std::string> MBoxCoreAudio::getMidiOutputNames() const
{
    MBOX_CHECK_API_THREAD();

    return toStdStrings (MBoxMidiSender::getAvailableOutputNames());
}

std::vector<std::uint8_t> MBoxCoreAudio::getDmxUniverse (int universe) const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->m_dmxSender->getUniverse (universe);
}

//==============================================================================
// Tuner
//==============================================================================
MBoxResult MBoxCoreAudio::setTunerOn()
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto& impl = *m_impl;

    if (impl.m_tunerInput > impl.m_audioEngine->getChannelNames (true).size())
        impl.m_tunerInput = 1;

    if (impl.m_tunerOn)
        return MBoxResult::ok();

    impl.m_tunerOn = true;
    impl.m_tuner.reset (impl.m_audioEngine->getSampleRate());
    impl.getRenderer().setTunerInput (impl.m_tunerInput - 1);
    juce::Logger::writeToLog ("MBoxCoreAudio: tuner on, input " + juce::String (impl.m_tunerInput));
    impl.emitTunerChanged();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::setTunerOff()
{
    MBOX_REQUIRE_API_THREAD();

    auto& impl = *m_impl;

    if (! impl.m_tunerOn)
        return MBoxResult::ok();

    impl.m_tunerOn = false;
    impl.getRenderer().setTunerInput (-1);
    juce::Logger::writeToLog ("MBoxCoreAudio: tuner off");
    impl.emitTunerChanged();
    return MBoxResult::ok();
}

MBoxResult MBoxCoreAudio::selectTunerInput (int input)
{
    MBOX_REQUIRE_API_THREAD();

    if (m_impl->audioChangesBlocked())
        return MBoxResult::fail (analysisBlocksChanges);

    auto& impl = *m_impl;

    if (! impl.m_tunerOn)
        return MBoxResult::fail ("The tuner is off");

    const auto numInputs = impl.m_audioEngine->getChannelNames (true).size();

    if (input < 1 || input > numInputs)
        return MBoxResult::fail ("No input " + std::to_string (input) + " (the device has " + std::to_string (numInputs) + ")");

    if (input == impl.m_tunerInput)
        return MBoxResult::ok();

    impl.m_tunerInput = input;
    impl.m_tuner.reset (impl.m_audioEngine->getSampleRate());
    impl.getRenderer().setTunerInput (input - 1);
    impl.emitTunerChanged();
    return MBoxResult::ok();
}

bool MBoxCoreAudio::isTunerOn() const    { MBOX_CHECK_API_THREAD(); return m_impl->m_tunerOn; }
int MBoxCoreAudio::getTunerInput() const { MBOX_CHECK_API_THREAD(); return m_impl->m_tunerInput; }

//==============================================================================
// Analysis
//==============================================================================
std::vector<MBoxAnalysisProfile> MBoxCoreAudio::getAnalysisProfiles() const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    return MBoxAnalysisProfileRepository (m_impl->m_analysisDatabase->getConnection()).getProfiles();
}

std::optional<MBoxAnalysisProfile> MBoxCoreAudio::getAnalysisProfile (std::int64_t profileId, int version) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return std::nullopt;

    return MBoxAnalysisProfileRepository (m_impl->m_analysisDatabase->getConnection()).getProfile (profileId, version);
}

std::vector<MBoxAnalysisProfile> MBoxCoreAudio::getApplicableAnalysisProfiles (MBoxInstrumentType instrument, MBoxAnalysisPoint point) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    return MBoxAnalysisProfileRepository (m_impl->m_analysisDatabase->getConnection()).getApplicableProfiles (instrument, point);
}

MBoxResult MBoxCoreAudio::createAnalysisProfile (MBoxAnalysisProfile& profile)
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    return toResult (MBoxAnalysisProfileRepository (m_impl->m_analysisDatabase->getConnection()).createProfile (profile, supportedSampleRate));
}

MBoxResult MBoxCoreAudio::updateAnalysisProfile (MBoxAnalysisProfile& profile)
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    return toResult (MBoxAnalysisProfileRepository (m_impl->m_analysisDatabase->getConnection())
                         .createProfileVersion (profile, supportedSampleRate));
}

MBoxAnalysisConfiguration MBoxCoreAudio::getAnalysisConfiguration (const std::string& playlistName, const std::string& songName) const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->loadAnalysisConfiguration (playlistName, songName, true).value_or (MBoxAnalysisConfiguration {});
}

MBoxResult MBoxCoreAudio::setAnalysisConfiguration (MBoxAnalysisConfiguration& configuration)
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    if (m_impl->m_analyzer->isBusy())
        return MBoxResult::fail ("An analysis is running: its configuration can't change until it completes");

    if (const auto result = m_impl->validateAnalysisConfiguration (configuration); ! result.wasOk())
        return result;

    return toResult (MBoxAnalysisConfigurationRepository (m_impl->m_analysisDatabase->getConnection()).saveConfiguration (configuration));
}

MBoxResult MBoxCoreAudio::setAnalysisRange (const std::string& playlistName, const std::string& songName,
                                            const std::string& start, const std::string& end)
{
    MBOX_REQUIRE_API_THREAD();

    auto configuration = m_impl->loadAnalysisConfiguration (playlistName, songName, true);

    if (! configuration.has_value())
        return m_impl->analysisAvailable() ? MBoxResult::fail ("No song " + songName + " in playlist " + playlistName)
                                           : m_impl->analysisUnavailable();

    configuration->m_start = start;
    configuration->m_end = end;
    return setAnalysisConfiguration (*configuration);
}

MBoxResult MBoxCoreAudio::resetAnalysisConfiguration (const std::string& playlistName, const std::string& songName)
{
    MBOX_REQUIRE_API_THREAD();

    auto current = m_impl->loadAnalysisConfiguration (playlistName, songName, true);

    if (! current.has_value())
        return m_impl->analysisAvailable() ? MBoxResult::fail ("No song " + songName + " in playlist " + playlistName)
                                           : m_impl->analysisUnavailable();

    if (m_impl->m_analyzer->isBusy())
        return MBoxResult::fail ("An analysis is running: its configuration can't change until it completes");

    auto* song = getSongInstance (current->m_playlistName, current->m_songName);

    if (song == nullptr)
        return MBoxResult::fail ("No song " + songName + " in playlist " + playlistName);

    auto configuration = m_impl->m_analyzer->makeDefaultConfiguration (juce::String (current->m_playlistName), *song);
    configuration.m_configurationId = current->m_configurationId;
    configuration.m_name = current->m_name;
    configuration.m_enabled = false;

    // The same capture points keep their ids (they are unique per configuration)
    for (auto& tap : configuration.m_taps)
        for (const auto& old : current->m_taps)
            if (old.m_trackId == tap.m_trackId && old.m_bus == tap.m_bus && old.m_analysisPoint == tap.m_analysisPoint)
                tap.m_tapId = old.m_tapId;

    if (const auto result = setAnalysisConfiguration (configuration); ! result.wasOk())
        return result;

    MBoxAnalyzer::addDefaultCrossTrack (configuration);
    return setAnalysisConfiguration (configuration);
}

std::vector<MBoxAnalysisTapConfiguration> MBoxCoreAudio::getAvailableAnalysisTaps (const std::string& playlistName,
                                                                                   const std::string& songName) const
{
    MBOX_CHECK_API_THREAD();

    auto* song = const_cast<MBoxCoreAudio*> (this)->getSongInstance (playlistName, songName);

    if (song == nullptr || ! m_impl->analysisAvailable())
        return {};

    return m_impl->m_analyzer->getAvailableTaps (*song);
}

MBoxResult MBoxCoreAudio::setAnalysisTapProfile (const std::string& playlistName, const std::string& songName, std::int64_t tapId,
                                                 MBoxInstrumentType instrument, std::int64_t profileId, int profileVersion)
{
    MBOX_REQUIRE_API_THREAD();

    auto configuration = m_impl->loadAnalysisConfiguration (playlistName, songName, true);

    if (! configuration.has_value())
        return m_impl->analysisAvailable() ? MBoxResult::fail ("No song " + songName + " in playlist " + playlistName)
                                           : m_impl->analysisUnavailable();

    for (auto& tap : configuration->m_taps)
    {
        if (tap.m_tapId == tapId)
        {
            tap.m_instrumentType = instrument;
            tap.m_profileId = profileId;   // 0: the instrument's default (validation fills it)
            tap.m_profileVersion = profileVersion;
            return setAnalysisConfiguration (*configuration);
        }
    }

    return MBoxResult::fail ("No tap " + std::to_string (tapId) + " in the analysis configuration of " + songName);
}

MBoxResult MBoxCoreAudio::setAnalysisTapEnabled (const std::string& playlistName, const std::string& songName, std::int64_t tapId, bool enabled)
{
    MBOX_REQUIRE_API_THREAD();

    auto configuration = m_impl->loadAnalysisConfiguration (playlistName, songName, true);

    if (! configuration.has_value())
        return m_impl->analysisAvailable() ? MBoxResult::fail ("No song " + songName + " in playlist " + playlistName)
                                           : m_impl->analysisUnavailable();

    for (auto& tap : configuration->m_taps)
    {
        if (tap.m_tapId == tapId)
        {
            tap.m_enabled = enabled;
            return setAnalysisConfiguration (*configuration);
        }
    }

    return MBoxResult::fail ("No tap " + std::to_string (tapId) + " in the analysis configuration of " + songName);
}

MBoxResult MBoxCoreAudio::setAnalysisEnabled (bool enabled)
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    if (m_impl->m_loadedPlaylist.isEmpty() || m_impl->m_selectedSong.isEmpty())
        return MBoxResult::fail ("No song selected");

    auto configuration = m_impl->loadAnalysisConfiguration (m_impl->m_loadedPlaylist, m_impl->m_selectedSong, true);

    if (! configuration.has_value())
        return MBoxResult::fail ("No song selected");

    configuration->m_enabled = enabled;
    return setAnalysisConfiguration (*configuration);
}

bool MBoxCoreAudio::isAnalysisEnabled() const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->isSelectedSongArmed();
}

MBoxResult MBoxCoreAudio::startAnalysis()
{
    MBOX_REQUIRE_API_THREAD();

    auto& impl = *m_impl;

    if (! impl.analysisAvailable())
        return impl.analysisUnavailable();

    if (impl.m_loading)
        return MBoxResult::fail ("A playlist is loading");

    auto* playlist = impl.findPlaylist (impl.m_loadedPlaylist);
    auto* song = impl.getSelectedSong();
    auto* player = impl.getRenderer().getPublishedPlayer();

    if (playlist == nullptr || song == nullptr || player == nullptr)
        return MBoxResult::fail ("No playlist loaded: select a song first");

    if (impl.m_tunerOn)
        return MBoxResult::fail ("Switch the tuner off first: it silences its input for every track");

    const auto songIndex = playlist->getSongIndex (song->getName());

    if (! juce::isPositiveAndBelow (songIndex, (int) player->m_songs.size()) || ! player->m_songs[(size_t) songIndex]->m_name.equalsIgnoreCase (song->getName()))
        return MBoxResult::fail ("The song isn't loaded yet");

    auto configuration = impl.loadAnalysisConfiguration (playlist->getName(), song->getName(), true);

    if (! configuration.has_value())
        return MBoxResult::fail ("No analysis configuration");

    MBoxAnalyzer::StartRequest request;
    request.m_playlist = playlist->getName();
    request.m_song = song->getName();
    request.m_songModel = song;
    request.m_player = player;
    request.m_songIndex = songIndex;
    request.m_configuration = *configuration;
    request.m_deviceBlockSize = impl.m_audioEngine->getCurrentDeviceSettings().m_bufferSize;
    request.m_processingSnapshotJson = impl.makeProcessingSnapshot (*song);
    return toResult (impl.m_analyzer->start (request));
}

MBoxResult MBoxCoreAudio::cancelAnalysis()
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    if (! m_impl->m_analyzer->isBusy())
        return MBoxResult::fail ("No analysis is running");

    if (m_impl->m_analyzer->getState() == MBoxAnalysisState::Persisting)
        return MBoxResult::fail ("The analysis is saving its results: it can't be cancelled any more");

    m_impl->m_analyzer->cancel ("Cancelled");
    return MBoxResult::ok();
}

MBoxAnalysisProgress MBoxCoreAudio::getAnalysisProgress() const
{
    MBOX_CHECK_API_THREAD();

    return m_impl->m_analyzer != nullptr ? m_impl->m_analyzer->getProgress() : MBoxAnalysisProgress {};
}

std::vector<MBoxAnalysisSessionInfo> MBoxCoreAudio::getAnalysisSessions (const std::string& playlistName, const std::string& songName) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getSessionHistory (playlistName, songName);
}

std::optional<MBoxAnalysisSessionInfo> MBoxCoreAudio::getAnalysisSession (std::int64_t sessionId) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return std::nullopt;

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getSessionInfo (sessionId);
}

std::vector<MBoxAnalysisResult> MBoxCoreAudio::getAnalysisResults (std::int64_t sessionId, const MBoxAnalysisResultFilter& filter) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getSessionResults (sessionId, filter);
}

std::optional<MBoxAnalysisResult> MBoxCoreAudio::getAnalysisResult (std::int64_t resultId, const MBoxAnalysisResultFilter& filter) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return std::nullopt;

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getResult (resultId, filter);
}

std::vector<MBoxAnalysisFrame> MBoxCoreAudio::getAnalysisFrames (std::int64_t resultId, const MBoxAnalysisFrameQuery& query, int* total) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    int count = 0;
    auto frames = MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getResultFrames (resultId, query, count);

    if (total != nullptr)
        *total = count;

    return frames;
}

std::optional<MBoxSpectrumMeasurement> MBoxCoreAudio::getAnalysisSpectrum (std::int64_t spectrumId) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return std::nullopt;

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getSpectrum (spectrumId);
}

std::vector<MBoxCrossTrackAnalysisResult> MBoxCoreAudio::getCrossTrackResults (std::int64_t sessionId) const
{
    MBOX_CHECK_API_THREAD();

    if (! m_impl->analysisAvailable())
        return {};

    return MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).getCrossTrackResults (sessionId);
}

MBoxResult MBoxCoreAudio::deleteAnalysisSession (std::int64_t sessionId)
{
    MBOX_REQUIRE_API_THREAD();

    if (! m_impl->analysisAvailable())
        return m_impl->analysisUnavailable();

    if (m_impl->m_analyzer->isBusy() && m_impl->m_analyzer->getProgress().m_sessionId == sessionId)
        return MBoxResult::fail ("That session is running");

    return toResult (MBoxAnalysisResultRepository (m_impl->m_analysisDatabase->getConnection()).deleteSession (sessionId));
}

//==============================================================================
// Events
//==============================================================================
int MBoxCoreAudio::addEventListener (std::function<void (const MBoxEvent&)> listener)
{
    MBOX_CHECK_API_THREAD();

    const auto id = m_impl->m_nextListenerId++;
    m_impl->m_listeners[id] = std::move (listener);
    return id;
}

void MBoxCoreAudio::removeEventListener (int listenerId)
{
    MBOX_CHECK_API_THREAD();

    m_impl->m_listeners.erase (listenerId);
}
