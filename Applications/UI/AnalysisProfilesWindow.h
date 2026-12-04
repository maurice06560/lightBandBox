#pragma once

#include "AnalysisTable.h"
#include "Session.h"

/** The Profiles window's content (Docs/AnalysisUIPlan.md §6), read-only:

        [ profiles by instrument ][ name, key, version, instrument, points, description ]
        [  (built-ins locked)    ][ the bands on a log-frequency axis                     ]
        [                        ][ the algorithms and their parameters                   ]
        [                        ][ the selected song's taps using it                     ]
*/
class AnalysisProfilesPanel final : public juce::Component,
                                    private juce::ListBoxModel
{
public:
    explicit AnalysisProfilesPanel (Session& session);
    ~AnalysisProfilesPanel() override;

    // Selects a profile (0: keeps the current one, or the first)
    void showProfile (std::int64_t profileId);

    void resized() override;
    void paint (juce::Graphics&) override;

private:
    int getNumRows() override  { return (int) m_rows.size(); }
    void paintListBoxItem (int row, juce::Graphics&, int width, int height, bool selected) override;
    void selectedRowsChanged (int row) override;

    void showVersion (std::int64_t profileId, int version);
    void paintBands (juce::Graphics&, juce::Rectangle<int> area);

    struct ProfileRow
    {
        bool m_header { false };
        juce::String m_text;
        std::int64_t m_profileId { 0 };
        bool m_builtIn { false };
    };

    Session& m_session;
    std::vector<ProfileRow> m_rows;
    std::optional<MBoxAnalysisProfile> m_profile;
    std::vector<int> m_versions;

    juce::ListBox m_list { {}, this };
    ui::Label m_name { {}, ui::Label::Style::Title };
    ui::Label m_details { {}, ui::Label::Style::Body };
    ui::Label m_description { {}, ui::Label::Style::Caption };
    juce::ComboBox m_version;
    ui::Label m_bandsTitle { "BANDS", ui::Label::Style::Heading };
    ui::Label m_algorithmsTitle { "ALGORITHMS", ui::Label::Style::Heading };
    AnalysisTable m_algorithms { { { "Algorithm", 120 }, { "On", 36 }, { "Window / hop", 110 }, { "FFT", 60, true }, { "Window", 80 },
                                   { "Parameters", 260 } }, false };
    ui::Label m_usedBy { {}, ui::Label::Style::Caption };
    ui::Label m_readOnly { "Built-in profiles can't change. Editing (as a copy) will come later.", ui::Label::Style::Caption };
    juce::Rectangle<int> m_bandsArea;
    juce::TooltipWindow m_tooltips { this, 500 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AnalysisProfilesPanel)
};
