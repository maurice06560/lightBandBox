#pragma once

#include "AnalysisResultsModel.h"
#include "AnalysisTable.h"
#include "UIHelpers.h"

/** What the results views share: the resolution and measurement the Timeline shows, the frame
    clicked there (the Spectrum view shows its bands), and the masking pair clicked. Owned by
    the results window, which refreshes every view after a change.
*/
struct AnalysisResultsSelection
{
    MBoxAnalysisAggregationMode m_resolution { MBoxAnalysisAggregationMode::TimeInterval };
    MBoxMeasurementType m_measurement { MBoxMeasurementType::ShortTermLoudness };
    std::optional<std::int64_t> m_frameStart;            // in m_resolution's frames
    std::optional<std::pair<size_t, size_t>> m_pair;     // source indexes

    std::function<void()> onChange;
    void changed()  { if (onChange != nullptr) onChange(); }
};

/** A results view: it reads the model and the selection, and draws the checked sources. */
class AnalysisResultsView : public juce::Component
{
public:
    AnalysisResultsView (AnalysisResultsModel& model, AnalysisResultsSelection& selection)
        : m_model (&model), m_selection (selection) {}

    // A new session (model), or the checked sources or the selection changed
    void setModel (AnalysisResultsModel& model)  { m_model = &model; refresh(); }
    virtual void refresh() = 0;

protected:
    AnalysisResultsModel* m_model;
    AnalysisResultsSelection& m_selection;
};

//==============================================================================
/** Overview: one row per source with its whole-range values; problems in red. */
class AnalysisOverviewView final : public AnalysisResultsView
{
public:
    AnalysisOverviewView (AnalysisResultsModel&, AnalysisResultsSelection&);
    void refresh() override;
    void resized() override;

private:
    AnalysisTable m_table;
    ui::Label m_legend { "Whole range. Red: clipping, true peak above -1 dBTP, dropped samples; yellow: out-of-phase stereo. "
                         "Hover a value for its quality; click a header to sort.", ui::Label::Style::Caption };
};

//==============================================================================
/** Timeline: one measurement over time for the checked sources, bars along the x axis. */
class AnalysisTimelineView final : public AnalysisResultsView
{
public:
    AnalysisTimelineView (AnalysisResultsModel&, AnalysisResultsSelection&);
    void refresh() override;
    void resized() override;
    void paint (juce::Graphics&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;

private:
    void fillMeasurements();
    float xForSample (std::int64_t sample) const;
    std::int64_t sampleForX (float x) const;

    juce::ComboBox m_measurement;
    ui::SegmentedControl m_resolution { { "250 ms", "Per bar" } };
    ui::Label m_hint { "Click a frame to see its band levels in Spectrum.", ui::Label::Style::Caption };
    juce::Rectangle<int> m_plot;
    std::optional<float> m_hoverX;
};

//==============================================================================
/** Spectrum: the whole-range spectra of the checked sources (log frequency), with their bands
    beneath; or, after a click in the Timeline, the band levels of that frame.
*/
class AnalysisSpectrumView final : public AnalysisResultsView
{
public:
    AnalysisSpectrumView (AnalysisResultsModel&, AnalysisResultsSelection&);
    void refresh() override;
    void resized() override;
    void paint (juce::Graphics&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;

private:
    float xForFrequency (double hz) const;
    double frequencyForX (float x) const;

    ui::Label m_caption { {}, ui::Label::Style::Caption };
    ui::Button m_back { "Whole range" };
    juce::Rectangle<int> m_plot;
    std::optional<float> m_hoverX;
};

//==============================================================================
/** Masking: band overlap between the checked tracks (after inserts) as a matrix; a clicked
    pair shows its bands and its overlap per bar.
*/
class AnalysisMaskingView final : public AnalysisResultsView
{
public:
    AnalysisMaskingView (AnalysisResultsModel&, AnalysisResultsSelection&);
    void refresh() override;
    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;

private:
    std::vector<size_t> pairedSources() const;
    juce::Rectangle<float> cellBounds (size_t row, size_t column, size_t count) const;
    juce::Rectangle<int> matrixArea() const;
    juce::Rectangle<int> detailArea() const;
    void paintDetail (juce::Graphics&, juce::Rectangle<int> area, size_t a, size_t b);
};
