#pragma once

#include "MBoxAnalysisSession.h"
#include "../Audio/MBoxRenderer.h"
#include "../Persistence/MBoxAnalysisDatabase.h"

#include <juce_events/juce_events.h>

//==============================================================================
// The analysis orchestrator (spec §7.2), on the message thread. It prepares a session from a
// song's configuration, hands its capture plan to the renderer and starts the analysis
// playback, follows the session through its states, has the results written on the
// persistence thread, and reports events. It never runs DSP (the worker does) nor drives the
// transport other than through the renderer's commands.
//
// States (independent of the transport): idle -> preparing -> ready -> capturing -> draining
// -> finalizing -> persisting -> completed, or cancelled (a transport command, a new player,
// cancel()) or failed (an error, a failed write). A session is completed only once its results
// are committed.
//
// Only one session runs at a time. While one is preparing, ready or capturing,
// blocksAudioChanges() is true: MBoxCoreAudio refuses structural changes (rebuilds, devices,
// effects, the tuner) so the measured audio graph stays the one recorded in the session.
//==============================================================================
class MBoxAnalyzer
{
public:
    using EventCallback = std::function<void (const char* name, const juce::var& data)>;

    MBoxAnalyzer (MBoxAnalysisDatabase& database, MBoxRenderer& renderer, EventCallback onEvent);
    ~MBoxAnalyzer();

    struct StartRequest
    {
        juce::String m_playlist, m_song;
        const MBoxSong* m_songModel { nullptr };
        const MBoxPlaylistPlayer* m_player { nullptr };   // the published player
        int m_songIndex { 0 };
        MBoxAnalysisConfiguration m_configuration;
        int m_deviceBlockSize { 0 };
        juce::String m_processingSnapshotJson;   // the plugins, slots and routing in use
    };

    // Validates the range and taps, creates the session (in the database too), publishes the
    // capture plan and starts the analysis playback
    juce::Result start (const StartRequest& request);
    void cancel (const juce::String& reason);

    // Message thread, regularly (the library's 50 ms timer): follows the session
    void update();
    // Before the audio engine stops: cancels a capture and waits for a write in progress. After
    // it, the renderer is never used again (it may be destroyed before this object).
    void shutdown();

    MBoxAnalysisState getState() const noexcept  { return m_state; }
    bool isBusy() const noexcept;
    bool blocksAudioChanges() const noexcept;
    MBoxAnalysisProgress getProgress() const;

    // Every tap a song offers: each physical track at its input, after its slot and after its
    // inserts in each bus; each audio track as played and after its inserts in each bus; each
    // bus's master. With the generic profile (the master profile for masters).
    std::vector<MBoxAnalysisTapConfiguration> getAvailableTaps (const MBoxSong& song);
    // A song's configuration when it has none saved: the locators, 250 ms / measure / whole
    // range aggregations, and the taps of bus 1 (inputs, slots, WAVs, inserts, master)
    MBoxAnalysisConfiguration makeDefaultConfiguration (const juce::String& playlist, const MBoxSong& song);
    // Replaces the masking analyses with one per pair of track taps after inserts in bus 1,
    // compared on the common mix bands. Only taps with a saved id (once the configuration is
    // saved) are paired.
    static void addDefaultCrossTrack (MBoxAnalysisConfiguration& configuration);

private:
    void setState (MBoxAnalysisState state, const juce::String& error = {});
    void finishCapture();
    void finalizeAndPersist();
    void persisted (std::int64_t sessionId, const juce::Result& result);
    void retireSession();
    void emitProgress();
    juce::Result fail (const juce::String& error);

    MBoxAnalysisDatabase& m_database;
    MBoxRenderer& m_renderer;
    EventCallback m_onEvent;

    std::unique_ptr<MBoxAnalysisSession> m_session;
    std::vector<std::unique_ptr<MBoxAnalysisSession>> m_retired;   // until the renderer released their plans
    MBoxAnalysisState m_state { MBoxAnalysisState::Idle };
    bool m_shutDown { false };
    juce::String m_error;
    juce::uint32 m_lastProgressMs { 0 };
    MBoxAnalysisProgress m_lastProgress;

    juce::ThreadPool m_persistence { juce::ThreadPoolOptions {}.withNumberOfThreads (1).withThreadName ("MBox analysis persistence") };

    JUCE_DECLARE_WEAK_REFERENCEABLE (MBoxAnalyzer)
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalyzer)
};
