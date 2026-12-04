#pragma once

#include <onebox_ui/onebox_ui.h>

#include <memory>

class MBoxCoreAudio;
class MBoxPluginScannerWorker;
class Session;
class StartupSplash;

//==============================================================================
// The JUCE UI app. It owns the single MBoxCoreAudio instance (the library compiled in) and
// the main window.
//
// Startup runs in steps on the message loop so the splash can redraw between them: show the
// splash, create MBoxCoreAudio (loads the data folder, opens the audio device, starts the TCP
// server), then open the main window. If another app (the rack, or a second OneBoxBand) already
// runs the library, it says so and quits.
//
// Command line: --snapshot <file.png> renders the main window into a PNG once the first song
// has loaded (or after 10 s), then quits; with --banks, the Banks window; with --track <n>, with
// the song's n-th track selected and the Track tab shown. For checking the layout without a screen.
// --no-audio runs the library without an audio device (its null device). Analysis snapshots:
// --analysis-mode (bars 2 to 6 set in analysis mode), --analysis-run [tab] (runs that analysis,
// then renders its results window at a tab: overview, timeline, spectrum or masking),
// --analysis-profiles (the Profiles window), --analysis-tab (the editor's Analysis tab).
//
// Plugin scans start the app again as a scanner worker (see MBoxPluginScanner.h): that copy
// shows nothing and quits when the scan is over.
//==============================================================================
class OneBoxBandApplication final : public juce::JUCEApplication
{
public:
    OneBoxBandApplication();
    ~OneBoxBandApplication() override;

    const juce::String getApplicationName() override;
    const juce::String getApplicationVersion() override;
    bool moreThanOneInstanceAllowed() override;

    void initialise (const juce::String& commandLine) override;
    void shutdown() override;

    void systemRequestedQuit() override;
    void anotherInstanceStarted (const juce::String& commandLine) override;

private:
    void createCore();
    void openMainWindowWhenLoaded();
    void openMainWindow();
    void takeSnapshotWhenReady (int attemptsLeft);

    juce::File m_snapshotFile;
    bool m_snapshotBanks = false;
    int m_snapshotTrack = 0;   // --track n: the selected song's n-th track (1-based) in the Track tab
    bool m_noAudio = false;
    juce::String m_snapshotAnalysis;   // "", "mode", "run", "profiles", "tab"
    int m_snapshotResultsTab = 0;
    void snapshotAnalysisWhenDone (int attemptsLeft);
    void writeSnapshot (juce::Component& content);
    std::unique_ptr<MBoxPluginScannerWorker> m_scannerWorker;  // only in a scanner worker process
    std::unique_ptr<StartupSplash> m_splash;
    std::unique_ptr<MBoxCoreAudio> m_core;
    std::unique_ptr<Session> m_session;
    std::unique_ptr<onebox::ui::Window> m_mainWindow;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (OneBoxBandApplication)
};
