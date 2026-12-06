#pragma once

#include "ArrangementView.h"
#include "BrowserPanel.h"
#include "ControlSpaceMonitor.h"
#include "ListEditorPanel.h"
#include "LoadingOverlay.h"
#include "MixerPanel.h"
#include "PluginWindows.h"
#include "Session.h"
#include "SubmixPanel.h"
#include "TransportBar.h"

/** The OneBoxBand main window content:

        [                     transport bar                      ]
        [ browser ][ song arrangement            ][ list editor ]
        [         ][ mixer              ][ submixes ][             ]
        [                       status bar                       ]

    The status bar shows the last message on the left, and the data folder and the input to
    output latency (on the selected mix bus) on the right: the slowest live input's, with each
    input's figures and the live latency warnings in its tooltip (in the warning colour while
    there are warnings). It follows the library's latency events.

    While a playlist loads, a modal overlay shows its progress and blocks the rest of the app.

    The editor spans the full height on the right; the mixer and submixes sit below the arrangement.
    The browser, the editor and the mixer (with the submixes) can be hidden (transport bar toggles,
    Cmd-1 / Cmd-2 / Cmd-3); the arrangement and the mixer take the room.

    Shortcuts: space play (from the edit cursor) / pause / resume, Ctrl-Space (re)start from the
    edit cursor, S stop, Escape stop (while playing or paused), A / D / X show or hide the playlists / the
    editor / the mixer, G shows or collapses the Tempo and Signature lanes, Cmd/Ctrl-S save now (everything is also saved about a second after each
    change), Cmd-C / Cmd-V copy and paste the selected playlist.
*/
class MainComponent final : public juce::Component,
                            public juce::TooltipClient,
                            private Session::Listener
{
public:
    explicit MainComponent (Session& session);
    ~MainComponent() override;

    void showAudioDevice();
    void showBanks();
    /** Opens (or switches) the Analysis results window on a session. */
    void showAnalysisResults (std::int64_t sessionId) override;
    /** Opens the Profiles window on a profile (0: the current or first one). */
    void showAnalysisProfile (std::int64_t profileId) override;
    /** Switches the tuner on (opening its window) or off. */
    void toggleTuner();
    /** Shows the Input meters window (the Meters button in Submixes), or hides it (its close
        button). Shown, it floats over the app's windows while the app is in front. */
    void setInputMetersShown (bool shouldShow);
    /** The analysis windows' content, once shown (for snapshots). */
    juce::Component* getAnalysisResultsContent() const  { return m_resultsWindow != nullptr ? m_resultsWindow->getContent() : nullptr; }
    juce::Component* getAnalysisProfilesContent() const { return m_profilesWindow != nullptr ? m_profilesWindow->getContent() : nullptr; }
    /** The Banks window's content, once it has been shown (for snapshots). */
    juce::Component* getBanksContent() const  { return m_banksWindow != nullptr ? m_banksWindow->getContent() : nullptr; }

    void setBrowserShown (bool shouldShow);
    void setEditorShown (bool shouldShow);
    void setMixerShown (bool shouldShow);

    void paint (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;
    /** Over the latency in the status bar: every live input's figures and the warnings. */
    juce::String getTooltip() override;

private:
    void sessionChanged() override;
    void sessionLatencyChanged() override  { sessionChanged(); }
    void updateLatencyText();
    void showInList (Session::ListTab, const Bar&) override;
    /** Shows the Tuner window while the tuner is on, whoever switched it (this UI or TCP). */
    void sessionTunerChanged() override;
    /** A completed analysis of the selected song opens its results. */
    void sessionAnalysisCompleted (std::int64_t sessionId) override;

    Session& m_session;
    PluginWindows m_pluginWindows { m_session };   // before the panels that open them
    TransportBar m_transport;
    BrowserPanel m_browser;
    ArrangementView m_arrangement;
    ListEditorPanel m_editor;
    MixerPanel m_mixer;
    SubmixPanel m_submixes;
    LoadingOverlay m_loadingOverlay { m_session };   // over everything, while a playlist loads

    juce::String m_latencyText;   // bottom right of the status bar
    juce::String m_latencyDetails;                // its tooltip
    bool m_latencyWarning = false;                // there are live latency warnings
    juce::Rectangle<int> m_latencyBounds;         // where paint() drew it

    bool m_browserShown = true;
    bool m_editorShown = false;   // hidden at startup
    bool m_mixerShown = true;   // the mixer and the submixes

    std::unique_ptr<ui::Window> m_audioWindow, m_banksWindow, m_tunerWindow, m_metersWindow, m_resultsWindow, m_profilesWindow;
    juce::TooltipWindow m_tooltips { this, 600 };
    // Last, so it goes first: its callback uses the members above.
    ControlSpaceMonitor m_controlSpace { *this, [this] { m_session.playFromCursor(); } };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
