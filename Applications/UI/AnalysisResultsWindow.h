#pragma once

#include "AnalysisResultsViews.h"

/** The Analysis Results window's content (Docs/AnalysisUIPlan.md §3):

        [ session picker: song, date, range ]                 [Overview][Timeline][Spectrum][Masking]
        [ banner: stopped early, dropouts                                                       ]
        [ sources, by track (check to draw) ][ the view                                          ]

    It shows one session at a time; showSession() switches (the same song's sessions are in
    the picker). Checking a source draws it in every graph, in its own colour.
*/
class AnalysisResultsPanel final : public juce::Component,
                                   private Session::Listener,
                                   private juce::ListBoxModel
{
public:
    explicit AnalysisResultsPanel (Session& session);
    ~AnalysisResultsPanel() override;

    void showSession (std::int64_t sessionId);
    std::int64_t getSessionId() const noexcept  { return m_model != nullptr ? m_model->getSessionId() : 0; }
    // Shows a tab: 0 Overview, 1 Timeline, 2 Spectrum, 3 Masking
    void showTab (int index);

    void resized() override;
    void paint (juce::Graphics&) override;

private:
    void sessionChanged() override {}
    void sessionMixChanged() override {}
    void sessionAnalysisCompleted (std::int64_t) override  { fillSessionPicker(); }

    void fillSessionPicker();
    void rebuildSourceRows();
    void refreshViews();
    void setChecked (const std::function<bool (const AnalysisResultsModel::Source&)>& predicate);

    // Sources list
    int getNumRows() override  { return (int) m_rows.size(); }
    void paintListBoxItem (int row, juce::Graphics&, int width, int height, bool selected) override;
    void listBoxItemClicked (int row, const juce::MouseEvent&) override;

    struct SourceRow
    {
        bool m_header { false };
        size_t m_source { 0 };
        juce::String m_text, m_detail;
    };

    Session& m_session;
    std::unique_ptr<AnalysisResultsModel> m_model;
    AnalysisResultsSelection m_selection;
    std::vector<SourceRow> m_rows;
    std::vector<std::int64_t> m_pickerSessions;

    juce::ComboBox m_sessionPicker;
    ui::Label m_banner { {}, ui::Label::Style::Body };
    ui::SegmentedControl m_tabs { { "Overview", "Timeline", "Spectrum", "Masking" } };
    juce::ListBox m_sources { {}, this };
    // Bottom left: check the sources of one capture point only, or none
    ui::Button m_inputs { "Inputs" }, m_slots { "Slots" }, m_inserts { "Inserts" }, m_wav { "WAV" }, m_none { "None" };

    std::unique_ptr<AnalysisOverviewView> m_overview;
    std::unique_ptr<AnalysisTimelineView> m_timeline;
    std::unique_ptr<AnalysisSpectrumView> m_spectrum;
    std::unique_ptr<AnalysisMaskingView> m_masking;
    std::vector<AnalysisResultsView*> m_views;
    juce::TooltipWindow m_tooltips { this, 500 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AnalysisResultsPanel)
};
