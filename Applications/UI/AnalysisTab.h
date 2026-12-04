#pragma once

#include "AnalysisTable.h"
#include "Session.h"

/** The list editor's Analysis tab (Docs/AnalysisUIPlan.md §5), for the selected song:

        Configuration (read-only): the range, the aggregations, the masking pairs, and the
            taps (track, point, instrument, profile, bus); a profile opens in the Profiles window
        [Profiles...]
        Sessions: date, range, state; Open (the results window), Delete, Delete all

    It reads the library's database only while visible, and again after a change (a song
    selected, an analysis completed, a session deleted).
*/
class AnalysisTab final : public juce::Component,
                          private Session::Listener
{
public:
    explicit AnalysisTab (Session& session);
    ~AnalysisTab() override;

    void resized() override;
    void visibilityChanged() override;

private:
    void sessionChanged() override;
    void sessionMixChanged() override {}
    void sessionAnalysisChanged() override;
    void sessionAnalysisCompleted (std::int64_t) override;

    void markDirty();
    void refresh();
    void openSelected();
    void deleteSelected();
    void deleteAll();

    Session& m_session;
    juce::String m_shownPlaylist, m_shownSong;
    MBoxAnalysisState m_shownState { MBoxAnalysisState::Idle };
    bool m_dirty { true };

    ui::Label m_configurationTitle { "CONFIGURATION", ui::Label::Style::Heading };
    ui::Label m_summary { {}, ui::Label::Style::Caption };   // several lines: Caption keeps a small font
    AnalysisTable m_taps { { { "Track", 110 }, { "Point", 64 }, { "Instrument", 100 }, { "Profile", 110 }, { "Bus", 36, true } }, false };
    std::vector<std::int64_t> m_tapProfiles;   // per m_taps row
    ui::Button m_profiles { "Profiles..." };

    ui::Label m_sessionsTitle { "SESSIONS", ui::Label::Style::Heading };
    AnalysisTable m_sessions { { { "Date", 96 }, { "Bars", 70 }, { "State", 120 } }, false };
    ui::Button m_open { "Open" };
    ui::Button m_delete { "Delete", ui::Button::Variant::Warm };
    ui::Button m_deleteAll { "Delete all" };
    ui::Label m_placeholder { "Select a song", ui::Label::Style::Caption };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AnalysisTab)
};
