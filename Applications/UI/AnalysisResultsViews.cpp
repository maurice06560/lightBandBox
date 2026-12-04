#include "AnalysisResultsViews.h"
#include "AnalysisHelpers.h"

namespace
{
    const ui::LookAndFeel::Palette& palette()  { return ui::LookAndFeel::getShared().getPalette(); }

    constexpr int maxCurves = 8;
    constexpr double minHz = 20.0, maxHz = 20000.0;

    void drawEmpty (juce::Graphics& g, juce::Rectangle<int> area, const juce::String& text)
    {
        g.setColour (palette().textDim);
        g.setFont (ui::LookAndFeel::makeFont (14.0f));
        g.drawFittedText (text, area.reduced (30), juce::Justification::centred, 4);
    }

    void fillPlot (juce::Graphics& g, juce::Rectangle<int> plot)
    {
        g.setColour (palette().arcTrack.withAlpha (0.7f));
        g.fillRoundedRectangle (plot.toFloat(), 4.0f);
        g.setColour (palette().panelBorder);
        g.drawRoundedRectangle (plot.toFloat(), 4.0f, 1.0f);
    }

    // Values the graphs leave out: none, or the silence floor of the dB units
    bool drawable (std::optional<double> value, MBoxMeasurementUnit unit)
    {
        if (! value.has_value() || ! std::isfinite (*value))
            return false;

        const auto db = unit == MBoxMeasurementUnit::Dbfs || unit == MBoxMeasurementUnit::Dbtp || unit == MBoxMeasurementUnit::Lufs;
        return ! db || *value > analysisSilenceFloorDb + 1.0;
    }

    // Round axis steps: 1, 2 or 5 times a power of ten
    double niceStep (double range, int wanted)
    {
        const auto raw = range / juce::jmax (1, wanted);
        const auto power = std::pow (10.0, std::floor (std::log10 (juce::jmax (raw, 1.0e-12))));

        for (const auto m : { 1.0, 2.0, 5.0, 10.0 })
            if (raw <= m * power)
                return m * power;

        return 10.0 * power;
    }

    juce::String hzText (double hz)
    {
        if (hz < 1000.0)
            return juce::String ((int) hz);

        auto text = AnalysisHelpers::number (hz / 1000.0, hz >= 10000.0 ? 0 : 1);
        return (text.endsWith (".0") ? text.dropLastCharacters (2) : text) + "k";
    }

    // A source's legend chip: colour square and label
    void drawLegend (juce::Graphics& g, juce::Rectangle<int> area, const AnalysisResultsModel& model, const std::vector<size_t>& sources)
    {
        g.setFont (ui::LookAndFeel::makeFont (11.5f));
        auto x = (float) area.getX();

        for (auto index : sources)
        {
            const auto& source = model.getSources()[index];
            const auto width = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), source.m_label) + 22.0f;

            if (x + width > (float) area.getRight())
                break;

            g.setColour (source.m_colour);
            g.fillRoundedRectangle (juce::Rectangle<float> (x, (float) area.getCentreY() - 4.0f, 8.0f, 8.0f), 2.0f);
            g.setColour (palette().text);
            g.drawText (source.m_label, juce::Rectangle<float> (x + 12.0f, (float) area.getY(), width - 12.0f, (float) area.getHeight()),
                        juce::Justification::centredLeft, false);
            x += width + 6.0f;
        }
    }

    std::vector<size_t> firstChecked (const AnalysisResultsModel& model)
    {
        auto checked = model.getCheckedSources();

        if ((int) checked.size() > maxCurves)
            checked.resize ((size_t) maxCurves);

        return checked;
    }
}

//==============================================================================
// Overview
//==============================================================================
namespace
{
    struct OverviewColumn
    {
        const char* m_name;
        MBoxMeasurementType m_type;
        int m_width;
    };

    const OverviewColumn overviewColumns[] {
        { "Peak", MBoxMeasurementType::SamplePeak, 62 },          { "True peak", MBoxMeasurementType::TruePeak, 66 },
        { "RMS", MBoxMeasurementType::Rms, 62 },                  { "LUFS-I", MBoxMeasurementType::IntegratedLoudness, 62 },
        { "LRA", MBoxMeasurementType::LoudnessRange, 50 },        { "PLR", MBoxMeasurementType::PeakToLoudnessRatio, 50 },
        { "Crest", MBoxMeasurementType::CrestFactor, 50 },        { "Clips", MBoxMeasurementType::ClippedSamples, 46 },
        { "Noise floor", MBoxMeasurementType::NoiseFloor, 70 },   { "SNR", MBoxMeasurementType::SignalToNoiseRatio, 54 },
        { "Centroid", MBoxMeasurementType::SpectralCentroid, 62 }, { "Pitch", MBoxMeasurementType::FundamentalFrequency, 58 },
        { "Corr.", MBoxMeasurementType::StereoCorrelation, 50 },
    };

    std::vector<AnalysisTable::Column> makeOverviewColumns()
    {
        std::vector<AnalysisTable::Column> columns { { "Source", 150 } };

        for (const auto& c : overviewColumns)
            columns.push_back ({ c.m_name, c.m_width, true });

        return columns;
    }
}

AnalysisOverviewView::AnalysisOverviewView (AnalysisResultsModel& model, AnalysisResultsSelection& selection)
    : AnalysisResultsView (model, selection), m_table (makeOverviewColumns(), true)
{
    addAndMakeVisible (m_table);
    addAndMakeVisible (m_legend);
    m_table.setEmptyText ("No results");
}

void AnalysisOverviewView::refresh()
{
    const auto& p = palette();
    std::vector<AnalysisTable::Row> rows;
    const auto& sources = m_model->getSources();

    for (size_t i = 0; i < sources.size(); ++i)
    {
        const auto& source = sources[i];
        const auto& result = m_model->getResult (source);
        AnalysisTable::Row row;
        row.m_id = source.m_resultId;
        row.m_highlighted = source.m_checked;
        row.m_marker = source.m_colour;

        auto tooltip = AnalysisHelpers::instrumentName (source.m_instrument) + " profile: " + source.m_profileName + ". Measures "
                     + AnalysisHelpers::pointDescription (source.m_point) + ".";

        if (result.m_quality != MBoxAnalysisQuality::Valid)
            tooltip << "\n" << AnalysisHelpers::qualityName (result.m_quality);

        row.m_cells.push_back ({ source.m_label, result.m_quality == MBoxAnalysisQuality::Discontinuous ? std::optional (p.accentWarm) : std::nullopt,
                                 tooltip, std::optional<double> ((double) i) });

        for (const auto& column : overviewColumns)
        {
            AnalysisTable::Cell cell;
            const auto* m = m_model->getSummaryMeasurement (i, column.m_type);

            if (m == nullptr)
            {
                cell.m_text = {};
                cell.m_tooltip = "Not measured by this profile";
            }
            else
            {
                std::optional<double> value = m->m_value;

                if (! value.has_value() && m->m_integerValue.has_value())
                    value = (double) *m->m_integerValue;

                cell.m_text = value.has_value() ? AnalysisHelpers::valueText (*value, m->m_unit) : juce::String ("-");
                cell.m_tooltip = AnalysisHelpers::measurementName (column.m_type) + ": "
                               + (value.has_value() ? cell.m_text : AnalysisHelpers::qualityName (m->m_quality));
                cell.m_sortValue = value;

                // Problems
                const auto red = (column.m_type == MBoxMeasurementType::ClippedSamples && value.value_or (0.0) > 0.0)
                              || (column.m_type == MBoxMeasurementType::TruePeak && value.value_or (-100.0) > -1.0);
                const auto amber = column.m_type == MBoxMeasurementType::StereoCorrelation && value.value_or (1.0) < 0.0;

                if (red)
                    cell.m_colour = p.accentWarm;
                else if (amber)
                    cell.m_colour = p.solo;
                else if (! value.has_value())
                    cell.m_colour = p.textDim;
            }

            row.m_cells.push_back (cell);
        }

        rows.push_back (std::move (row));
    }

    m_table.setRows (std::move (rows));
}

void AnalysisOverviewView::resized()
{
    auto area = getLocalBounds();
    m_legend.setBounds (area.removeFromBottom (22));
    area.removeFromBottom (4);
    m_table.setBounds (area);
}

//==============================================================================
// Timeline
//==============================================================================
AnalysisTimelineView::AnalysisTimelineView (AnalysisResultsModel& model, AnalysisResultsSelection& selection)
    : AnalysisResultsView (model, selection)
{
    addAndMakeVisible (m_measurement);
    addAndMakeVisible (m_resolution);
    addAndMakeVisible (m_hint);

    m_measurement.setTooltip ("The measurement to draw over time");
    m_measurement.onChange = [this]
    {
        if (const auto id = m_measurement.getSelectedId(); id > 0 && (MBoxMeasurementType) (id - 1) != m_selection.m_measurement)
        {
            m_selection.m_measurement = (MBoxMeasurementType) (id - 1);
            m_selection.changed();
        }
    };

    m_resolution.onChange = [this] (int index)
    {
        m_selection.m_resolution = index == 0 ? MBoxAnalysisAggregationMode::TimeInterval : MBoxAnalysisAggregationMode::Measure;
        m_selection.m_frameStart.reset();
        m_selection.changed();
    };
}

void AnalysisTimelineView::fillMeasurements()
{
    std::set<MBoxMeasurementType> available;
    auto sources = m_model->getCheckedSources();

    if (sources.empty())
        for (size_t i = 0; i < m_model->getSources().size(); ++i)
            sources.push_back (i);

    for (auto i : sources)
        for (auto type : m_model->getMeasurementTypes (i))
            available.insert (type);

    // The shown measurement must exist: else a sensible default
    if (available.count (m_selection.m_measurement) == 0)
    {
        for (const auto type : { MBoxMeasurementType::ShortTermLoudness, MBoxMeasurementType::Rms, MBoxMeasurementType::SamplePeak })
        {
            if (available.count (type) > 0)
            {
                m_selection.m_measurement = type;
                break;
            }
        }
    }

    m_measurement.clear (juce::dontSendNotification);

    for (const auto& group : AnalysisHelpers::measurementGroups())
    {
        bool headed = false;

        for (auto type : group.m_types)
        {
            if (available.count (type) == 0)
                continue;

            if (! headed)
            {
                m_measurement.addSectionHeading (group.m_name);
                headed = true;
            }

            m_measurement.addItem (AnalysisHelpers::measurementName (type), (int) type + 1);
        }
    }

    m_measurement.setSelectedId ((int) m_selection.m_measurement + 1, juce::dontSendNotification);
}

void AnalysisTimelineView::refresh()
{
    fillMeasurements();
    m_resolution.setSelectedIndex (m_selection.m_resolution == MBoxAnalysisAggregationMode::TimeInterval ? 0 : 1, juce::dontSendNotification);
    repaint();
}

void AnalysisTimelineView::resized()
{
    auto area = getLocalBounds();
    auto bar = area.removeFromTop (30);
    m_measurement.setBounds (bar.removeFromLeft (220).reduced (0, 2));
    bar.removeFromLeft (10);
    m_resolution.setBounds (bar.removeFromLeft (160).reduced (0, 2));
    bar.removeFromLeft (10);
    m_hint.setBounds (bar);
    area.removeFromTop (28);   // the legend
    m_plot = area.withTrimmedLeft (64).withTrimmedBottom (24).withTrimmedRight (8);
}

float AnalysisTimelineView::xForSample (std::int64_t sample) const
{
    const auto& info = m_model->getInfo();
    const auto* timeline = m_model->getTimeline();
    double proportion;

    if (timeline != nullptr)
    {
        const auto start = timeline->framesToTicks (info.m_startSample), end = timeline->framesToTicks (info.m_endSample);
        proportion = (timeline->framesToTicks (sample) - start) / juce::jmax (1.0, end - start);
    }
    else
    {
        proportion = (double) (sample - info.m_startSample) / (double) juce::jmax<std::int64_t> (1, info.m_endSample - info.m_startSample);
    }

    return (float) m_plot.getX() + (float) proportion * (float) m_plot.getWidth();
}

std::int64_t AnalysisTimelineView::sampleForX (float x) const
{
    const auto& info = m_model->getInfo();
    const auto* timeline = m_model->getTimeline();
    const auto proportion = juce::jlimit (0.0, 1.0, (double) (x - (float) m_plot.getX()) / juce::jmax (1.0, (double) m_plot.getWidth()));

    if (timeline != nullptr)
    {
        const auto start = timeline->framesToTicks (info.m_startSample), end = timeline->framesToTicks (info.m_endSample);
        return timeline->ticksToFrames ((std::int64_t) std::llround (start + proportion * (end - start)));
    }

    return info.m_startSample + (std::int64_t) std::llround (proportion * (double) (info.m_endSample - info.m_startSample));
}

void AnalysisTimelineView::paint (juce::Graphics& g)
{
    if (! m_model->isValid())
        return;

    const auto& p = palette();
    const auto sources = firstChecked (*m_model);
    fillPlot (g, m_plot);

    drawLegend (g, getLocalBounds().withTrimmedTop (34).withHeight (20).withTrimmedLeft (64), *m_model, sources);

    if (sources.empty())
    {
        drawEmpty (g, m_plot, "Check sources on the left to draw them");
        return;
    }

    const auto type = m_selection.m_measurement;
    const auto mode = m_selection.m_resolution;
    std::vector<const AnalysisResultsModel::Series*> series;

    for (auto i : sources)
        series.push_back (&m_model->getSeries (i, mode, type));

    // The value range of what's drawable
    const auto unit = series.front()->m_unit;
    double lo = std::numeric_limits<double>::max(), hi = std::numeric_limits<double>::lowest();

    for (const auto* s : series)
        for (const auto& point : s->m_points)
            if (drawable (point.m_value, unit))
                lo = juce::jmin (lo, *point.m_value), hi = juce::jmax (hi, *point.m_value);

    if (lo > hi)
    {
        drawEmpty (g, m_plot, AnalysisHelpers::measurementName (type) + ": no value at this resolution for the checked sources");
        return;
    }

    const auto logScale = unit == MBoxMeasurementUnit::Hz && lo > 0.0;
    const auto dbLike = unit == MBoxMeasurementUnit::Dbfs || unit == MBoxMeasurementUnit::Dbtp || unit == MBoxMeasurementUnit::Lufs
                     || unit == MBoxMeasurementUnit::Db || unit == MBoxMeasurementUnit::Lu;

    if (type == MBoxMeasurementType::StereoCorrelation || type == MBoxMeasurementType::StereoBalance)
    {
        lo = -1.0;
        hi = 1.0;
    }
    else if (logScale)
    {
        lo = juce::jmax (20.0, lo / 1.2);
        hi = juce::jmax (lo * 2.0, hi * 1.2);
    }
    else
    {
        if (dbLike)
        {
            lo = juce::jmax (lo, hi - 90.0);
            const auto span = juce::jmax (12.0, hi - lo);
            lo = hi - span;
        }

        const auto pad = juce::jmax ((hi - lo) * 0.08, dbLike ? 1.0 : 1.0e-6);
        lo -= pad;
        hi += pad;
    }

    const auto plot = m_plot.toFloat().reduced (0.0f, 6.0f);
    auto yFor = [&] (double v)
    {
        const auto t = logScale ? (std::log (v) - std::log (lo)) / (std::log (hi) - std::log (lo)) : (v - lo) / (hi - lo);
        return plot.getBottom() - (float) juce::jlimit (0.0, 1.0, t) * plot.getHeight();
    };

    // Y grid
    g.setFont (ui::LookAndFeel::makeFont (10.5f));

    if (logScale)
    {
        for (const auto hz : { 30.0, 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0 })
        {
            if (hz < lo || hz > hi)
                continue;

            const auto y = yFor (hz);
            g.setColour (juce::Colours::white.withAlpha (0.05f));
            g.fillRect (juce::Rectangle<float> (plot.getX(), y, plot.getWidth(), 1.0f));
            g.setColour (p.textDim.brighter (0.3f));
            g.drawText (hzText (hz) + " Hz", juce::Rectangle<float> (0.0f, y - 7.0f, (float) m_plot.getX() - 6.0f, 14.0f), juce::Justification::centredRight, false);
        }
    }
    else
    {
        const auto step = niceStep (hi - lo, 5);

        for (auto v = std::ceil (lo / step) * step; v <= hi; v += step)
        {
            const auto y = yFor (v);
            g.setColour (juce::Colours::white.withAlpha (0.05f));
            g.fillRect (juce::Rectangle<float> (plot.getX(), y, plot.getWidth(), 1.0f));
            g.setColour (p.textDim.brighter (0.3f));
            g.drawText (AnalysisHelpers::valueText (std::abs (v) < step * 1.0e-6 ? 0.0 : v, unit),
                        juce::Rectangle<float> (0.0f, y - 7.0f, (float) m_plot.getX() - 6.0f, 14.0f), juce::Justification::centredRight, false);
        }
    }

    // Bars along x
    const auto& info = m_model->getInfo();

    if (const auto* timeline = m_model->getTimeline())
    {
        const auto first = m_model->barAtSample (info.m_startSample).m_bar;
        const auto last = m_model->barAtSample (info.m_endSample).m_bar;
        const auto pixelsPerBar = (float) m_plot.getWidth() / (float) juce::jmax (1, last - first + 1);
        int labelEvery = 1;

        while (pixelsPerBar * (float) labelEvery < 32.0f)
            labelEvery *= 2;

        for (int bar = first; bar <= last + 1; ++bar)
        {
            const auto sample = timeline->barToFrames (Bar { bar, 1, 1, 0 });

            if (sample < info.m_startSample || sample > info.m_endSample)
                continue;

            const auto x = xForSample (sample);
            g.setColour (juce::Colours::white.withAlpha (0.07f));
            g.fillRect (juce::Rectangle<float> (x, plot.getY(), 1.0f, plot.getHeight()));

            if ((bar - first) % labelEvery == 0)
            {
                g.setColour (p.textDim.brighter (0.3f));
                g.drawText (juce::String (bar), juce::Rectangle<float> (x - 20.0f, (float) m_plot.getBottom() + 4.0f, 40.0f, 14.0f),
                            juce::Justification::centred, false);
            }
        }
    }

    // The selected frame
    if (m_selection.m_frameStart.has_value())
    {
        for (const auto& point : series.front()->m_points)
        {
            if (point.m_start == *m_selection.m_frameStart)
            {
                const auto x0 = xForSample (point.m_start), x1 = xForSample (point.m_end);
                g.setColour (p.accent.withAlpha (0.16f));
                g.fillRect (juce::Rectangle<float> (x0, plot.getY(), juce::jmax (2.0f, x1 - x0), plot.getHeight()));
            }
        }
    }

    // Frames with dropped samples, marked along the bottom
    for (const auto* s : series)
    {
        for (const auto& point : s->m_points)
        {
            if (point.m_quality == MBoxAnalysisQuality::Discontinuous)
            {
                const auto x0 = xForSample (point.m_start), x1 = xForSample (point.m_end);
                g.setColour (p.accentWarm.withAlpha (0.5f));
                g.fillRect (juce::Rectangle<float> (x0, plot.getBottom() - 4.0f, juce::jmax (2.0f, x1 - x0), 4.0f));
            }
        }
    }

    // Bank slot changes of the first physical source
    for (size_t k = 0; k < sources.size(); ++k)
    {
        if (m_model->getSources()[sources[k]].m_type != MBoxAnalysisSourceType::PhysicalTrack)
            continue;

        int bank = -1, slot = -1;
        g.setFont (ui::LookAndFeel::makeFont (9.5f));

        for (const auto& point : series[k]->m_points)
        {
            if (point.m_bank > 0 && (point.m_bank != bank || point.m_slot != slot))
            {
                bank = point.m_bank;
                slot = point.m_slot;
                const auto x = xForSample (point.m_start);
                g.setColour (UIHelpers::bankColour (bank));
                g.fillRect (juce::Rectangle<float> (x, plot.getBottom() - 10.0f, 1.5f, 10.0f));
                g.drawText (juce::String (bank) + "/" + juce::String (slot), juce::Rectangle<float> (x + 3.0f, plot.getBottom() - 12.0f, 30.0f, 11.0f),
                            juce::Justification::centredLeft, false);
            }
        }

        break;
    }

    // The curves: a point per frame (at its middle), broken where there's no value
    {
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (m_plot);

        for (size_t k = 0; k < series.size(); ++k)
        {
            juce::Path path;
            bool drawing = false;
            const auto colour = m_model->getSources()[sources[k]].m_colour;

            for (const auto& point : series[k]->m_points)
            {
                if (! drawable (point.m_value, unit))
                {
                    drawing = false;
                    continue;
                }

                const auto x = (xForSample (point.m_start) + xForSample (point.m_end)) * 0.5f;
                const auto y = yFor (*point.m_value);

                if (drawing)
                {
                    path.lineTo (x, y);
                }
                else
                {
                    path.startNewSubPath (x, y);
                    drawing = true;
                }

                g.setColour (colour);
                g.fillEllipse (x - 1.5f, y - 1.5f, 3.0f, 3.0f);
            }

            g.setColour (colour);
            g.strokePath (path, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
    }

    // Hover: a line, and every source's value there
    if (m_hoverX.has_value())
    {
        const auto x = *m_hoverX;
        const auto sample = sampleForX (x);
        g.setColour (juce::Colours::white.withAlpha (0.5f));
        g.fillRect (juce::Rectangle<float> (x, plot.getY(), 1.0f, plot.getHeight()));

        juce::StringArray lines;
        lines.add ("Bar " + UIHelpers::positionText (m_model->barAtSample (sample)));
        std::vector<juce::Colour> colours { p.text };

        for (size_t k = 0; k < series.size(); ++k)
        {
            for (const auto& point : series[k]->m_points)
            {
                if (sample >= point.m_start && sample < point.m_end)
                {
                    lines.add (m_model->getSources()[sources[k]].m_label + ":  "
                               + (point.m_value.has_value() ? AnalysisHelpers::valueText (*point.m_value, unit) : AnalysisHelpers::qualityName (point.m_quality)));
                    colours.push_back (m_model->getSources()[sources[k]].m_colour);
                    break;
                }
            }
        }

        g.setFont (ui::LookAndFeel::makeFont (11.5f));
        const auto width = 260.0f, height = 16.0f * (float) lines.size() + 8.0f;
        auto box = juce::Rectangle<float> (x + 12.0f, plot.getY() + 6.0f, width, height);

        if (box.getRight() > plot.getRight())
            box.setX (x - 12.0f - width);

        g.setColour (p.panelFill.withAlpha (0.94f));
        g.fillRoundedRectangle (box, 4.0f);
        g.setColour (p.panelBorder);
        g.drawRoundedRectangle (box, 4.0f, 1.0f);

        for (int i = 0; i < lines.size(); ++i)
        {
            g.setColour (colours[(size_t) i]);
            g.drawText (lines[i], box.reduced (8.0f, 4.0f).withHeight (16.0f).translated (0.0f, 16.0f * (float) i), juce::Justification::centredLeft, true);
        }
    }
}

void AnalysisTimelineView::mouseMove (const juce::MouseEvent& e)
{
    m_hoverX = m_plot.contains (e.getPosition()) ? std::optional<float> (e.position.x) : std::nullopt;
    repaint (m_plot.expanded (300, 0));
}

void AnalysisTimelineView::mouseExit (const juce::MouseEvent&)
{
    m_hoverX.reset();
    repaint();
}

void AnalysisTimelineView::mouseDown (const juce::MouseEvent& e)
{
    if (! m_plot.contains (e.getPosition()) || ! m_model->isValid())
        return;

    const auto sources = firstChecked (*m_model);

    if (sources.empty())
        return;

    const auto sample = sampleForX (e.position.x);

    for (const auto& point : m_model->getSeries (sources.front(), m_selection.m_resolution, m_selection.m_measurement).m_points)
    {
        if (sample >= point.m_start && sample < point.m_end)
        {
            m_selection.m_frameStart = point.m_start;
            m_selection.changed();
            return;
        }
    }
}

//==============================================================================
// Spectrum
//==============================================================================
AnalysisSpectrumView::AnalysisSpectrumView (AnalysisResultsModel& model, AnalysisResultsSelection& selection)
    : AnalysisResultsView (model, selection)
{
    addAndMakeVisible (m_caption);
    addChildComponent (m_back);
    m_back.setTooltip ("Back to the whole range's spectra");
    m_back.onClick = [this]
    {
        m_selection.m_frameStart.reset();
        m_selection.changed();
    };
}

void AnalysisSpectrumView::refresh()
{
    if (m_selection.m_frameStart.has_value() && m_model->isValid())
    {
        const auto bar = m_model->barAtSample (*m_selection.m_frameStart);
        m_caption.setText ("Band levels of the " + juce::String (m_selection.m_resolution == MBoxAnalysisAggregationMode::Measure ? "bar" : "250 ms frame")
                               + " at " + UIHelpers::positionText (bar) + " (common mix bands where measured)",
                           juce::dontSendNotification);
        m_back.setVisible (true);
    }
    else
    {
        m_caption.setText ("Whole range: long-term spectrum (1/6 octave) above, each source's band levels below. "
                           "Click a frame in Timeline for its band levels.", juce::dontSendNotification);
        m_back.setVisible (false);
    }

    resized();
    repaint();
}

void AnalysisSpectrumView::resized()
{
    auto area = getLocalBounds();
    auto top = area.removeFromTop (30);

    if (m_back.isVisible())
        m_back.setBounds (top.removeFromRight (120).reduced (0, 2));

    m_caption.setBounds (top);
    area.removeFromTop (28);   // the legend
    m_plot = area.withTrimmedLeft (64).withTrimmedBottom (24).withTrimmedRight (8);
}

float AnalysisSpectrumView::xForFrequency (double hz) const
{
    const auto t = (std::log (juce::jlimit (minHz, maxHz, hz)) - std::log (minHz)) / (std::log (maxHz) - std::log (minHz));
    return (float) m_plot.getX() + (float) t * (float) m_plot.getWidth();
}

double AnalysisSpectrumView::frequencyForX (float x) const
{
    const auto t = juce::jlimit (0.0, 1.0, (double) (x - (float) m_plot.getX()) / juce::jmax (1.0, (double) m_plot.getWidth()));
    return std::exp (std::log (minHz) + t * (std::log (maxHz) - std::log (minHz)));
}

void AnalysisSpectrumView::paint (juce::Graphics& g)
{
    if (! m_model->isValid())
        return;

    const auto& p = palette();
    const auto sources = firstChecked (*m_model);
    drawLegend (g, getLocalBounds().withTrimmedTop (34).withHeight (20).withTrimmedLeft (64), *m_model, sources);
    fillPlot (g, m_plot);

    if (sources.empty())
    {
        drawEmpty (g, m_plot, "Check sources on the left to draw them");
        return;
    }

    const auto frameMode = m_selection.m_frameStart.has_value();

    // Whole range: spectra on top (60%), bands below; a frame: its bands only
    auto spectrumArea = frameMode ? juce::Rectangle<float>() : m_plot.toFloat().withHeight ((float) m_plot.getHeight() * 0.6f).reduced (0.0f, 4.0f);
    auto bandArea = frameMode ? m_plot.toFloat().reduced (0.0f, 6.0f)
                              : m_plot.toFloat().withTrimmedTop ((float) m_plot.getHeight() * 0.6f + 8.0f).reduced (0.0f, 4.0f);

    // Frequency grid, through both areas
    g.setFont (ui::LookAndFeel::makeFont (10.5f));

    for (const auto hz : { 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0 })
    {
        const auto x = xForFrequency (hz);
        g.setColour (juce::Colours::white.withAlpha (0.06f));
        g.fillRect (juce::Rectangle<float> (x, (float) m_plot.getY(), 1.0f, (float) m_plot.getHeight()));
        g.setColour (p.textDim.brighter (0.3f));
        g.drawText (hzText (hz), juce::Rectangle<float> (x - 20.0f, (float) m_plot.getBottom() + 4.0f, 40.0f, 14.0f), juce::Justification::centred, false);
    }

    if (! frameMode)
    {
        g.setColour (p.panelBorder);
        g.fillRect (juce::Rectangle<float> ((float) m_plot.getX(), bandArea.getY() - 6.0f, (float) m_plot.getWidth(), 1.0f));
    }

    // Spectra: each column's power, averaged over 1/6 octave around its frequency
    std::vector<std::vector<float>> curves;   // dB per pixel column, per source
    float top = -200.0f;

    if (! frameMode)
    {
        const auto width = juce::jmax (1, (int) spectrumArea.getWidth());

        for (auto index : sources)
        {
            std::vector<float> curve ((size_t) width, -200.0f);

            if (const auto* spectrum = m_model->getSummarySpectrum (index); spectrum != nullptr && spectrum->m_frequencyResolution > 0.0)
            {
                const auto& bins = spectrum->m_bins;

                for (int x = 0; x < width; ++x)
                {
                    const auto hz = frequencyForX ((float) m_plot.getX() + (float) x);
                    auto lo = (int) std::floor (hz * std::pow (2.0, -1.0 / 12.0) / spectrum->m_frequencyResolution);
                    auto hi = (int) std::ceil (hz * std::pow (2.0, 1.0 / 12.0) / spectrum->m_frequencyResolution);
                    lo = juce::jlimit (1, (int) bins.size() - 1, lo);
                    hi = juce::jlimit (lo, (int) bins.size() - 1, hi);
                    double sum = 0.0;

                    for (int b = lo; b <= hi; ++b)
                        sum += (double) bins[(size_t) b];

                    const auto db = (float) (10.0 * std::log10 (juce::jmax (sum / (double) (hi - lo + 1), 1.0e-20)));
                    curve[(size_t) x] = db;
                    top = juce::jmax (top, db);
                }
            }

            curves.push_back (std::move (curve));
        }

        const auto ceiling = std::ceil ((top + 3.0f) / 6.0f) * 6.0f;
        const auto floor = ceiling - 84.0f;
        auto yFor = [&] (float db) { return spectrumArea.getBottom() - juce::jlimit (0.0f, 1.0f, (db - floor) / (ceiling - floor)) * spectrumArea.getHeight(); };

        for (auto db = floor; db <= ceiling; db += 12.0f)
        {
            g.setColour (juce::Colours::white.withAlpha (0.05f));
            g.fillRect (juce::Rectangle<float> (spectrumArea.getX(), yFor (db), spectrumArea.getWidth(), 1.0f));
            g.setColour (p.textDim.brighter (0.3f));
            g.drawText (juce::String ((int) db) + " dB", juce::Rectangle<float> (0.0f, yFor (db) - 7.0f, (float) m_plot.getX() - 6.0f, 14.0f),
                        juce::Justification::centredRight, false);
        }

        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (spectrumArea.toNearestInt());

        for (size_t k = 0; k < curves.size(); ++k)
        {
            juce::Path path;
            bool started = false;

            for (size_t x = 0; x < curves[k].size(); ++x)
            {
                if (curves[k][x] <= -199.0f)
                    continue;

                const auto px = spectrumArea.getX() + (float) x, py = yFor (curves[k][x]);

                if (started)
                    path.lineTo (px, py);
                else
                    path.startNewSubPath (px, py), started = true;
            }

            g.setColour (m_model->getSources()[sources[k]].m_colour);
            g.strokePath (path, juce::PathStrokeType (1.5f));
        }
    }

    // Bands: a level step across each band's frequencies, per source
    std::vector<std::vector<MBoxFrequencyBandMeasurement>> bandsPerSource;
    double bandTop = -200.0;

    for (auto index : sources)
    {
        auto bands = frameMode ? m_model->getFrameBands (index, m_selection.m_resolution, *m_selection.m_frameStart)
                               : m_model->getSummaryBands (index, false);

        for (const auto& b : bands)
            if (b.m_levelDb.has_value() && *b.m_levelDb > analysisSilenceFloorDb + 1.0)
                bandTop = juce::jmax (bandTop, *b.m_levelDb);

        bandsPerSource.push_back (std::move (bands));
    }

    if (bandTop <= -199.0)
    {
        drawEmpty (g, bandArea.toNearestInt(), frameMode ? "No band levels in this frame" : "No band levels");
    }
    else
    {
        const auto ceiling = std::ceil ((bandTop + 3.0) / 6.0) * 6.0;
        const auto floor = ceiling - 60.0;
        auto yFor = [&] (double db) { return bandArea.getBottom() - (float) juce::jlimit (0.0, 1.0, (db - floor) / (ceiling - floor)) * bandArea.getHeight(); };

        for (auto db = floor; db <= ceiling; db += 12.0)
        {
            g.setColour (juce::Colours::white.withAlpha (0.05f));
            g.fillRect (juce::Rectangle<float> (bandArea.getX(), yFor (db), bandArea.getWidth(), 1.0f));
            g.setColour (p.textDim.brighter (0.3f));
            g.drawText (juce::String ((int) db) + " dB", juce::Rectangle<float> (0.0f, yFor (db) - 7.0f, (float) m_plot.getX() - 6.0f, 14.0f),
                        juce::Justification::centredRight, false);
        }

        // In a frame the sources share the mix bands: side by side within each band
        const auto count = (float) sources.size();

        for (size_t k = 0; k < bandsPerSource.size(); ++k)
        {
            const auto colour = m_model->getSources()[sources[k]].m_colour;

            for (const auto& b : bandsPerSource[k])
            {
                if (! b.m_levelDb.has_value() || *b.m_levelDb <= analysisSilenceFloorDb + 1.0)
                    continue;

                auto x0 = xForFrequency (b.m_minFrequency), x1 = xForFrequency (b.m_maxFrequency);

                if (frameMode)
                {
                    const auto slot = (x1 - x0 - 2.0f) / count;
                    x0 = x0 + 1.0f + slot * (float) k;
                    x1 = x0 + juce::jmax (1.0f, slot - 1.0f);
                }

                const auto y = yFor (*b.m_levelDb);
                g.setColour (colour.withAlpha (frameMode ? 0.55f : 0.12f));
                g.fillRect (juce::Rectangle<float> (x0, y, x1 - x0, bandArea.getBottom() - y));
                g.setColour (colour);
                g.fillRect (juce::Rectangle<float> (x0, y - 1.0f, x1 - x0, 2.5f));
            }
        }
    }

    // Hover: the frequency
    if (m_hoverX.has_value())
    {
        const auto x = *m_hoverX;
        g.setColour (juce::Colours::white.withAlpha (0.45f));
        g.fillRect (juce::Rectangle<float> (x, (float) m_plot.getY(), 1.0f, (float) m_plot.getHeight()));
        const auto hz = frequencyForX (x);
        juce::StringArray lines { AnalysisHelpers::number (hz, hz < 100.0 ? 1 : 0) + " Hz" };
        std::vector<juce::Colour> colours { p.text };

        for (size_t k = 0; k < sources.size(); ++k)
        {
            juce::String text;

            if (! curves.empty())
            {
                const auto column = (size_t) juce::jlimit (0, (int) curves[k].size() - 1, (int) (x - spectrumArea.getX()));

                if (curves[k][column] > -199.0f)
                    text = juce::String (curves[k][column], 1) + " dB";
            }

            for (const auto& b : bandsPerSource[k])
                if (hz >= b.m_minFrequency && hz < b.m_maxFrequency && b.m_levelDb.has_value())
                    text << (text.isEmpty() ? "" : ",  ") << juce::String (b.m_name) << " " << juce::String (*b.m_levelDb, 1) << " dB";

            if (text.isNotEmpty())
            {
                lines.add (m_model->getSources()[sources[k]].m_label + ":  " + text);
                colours.push_back (m_model->getSources()[sources[k]].m_colour);
            }
        }

        g.setFont (ui::LookAndFeel::makeFont (11.5f));
        const auto width = 300.0f, height = 16.0f * (float) lines.size() + 8.0f;
        auto box = juce::Rectangle<float> (x + 12.0f, (float) m_plot.getY() + 6.0f, width, height);

        if (box.getRight() > (float) m_plot.getRight())
            box.setX (x - 12.0f - width);

        g.setColour (p.panelFill.withAlpha (0.94f));
        g.fillRoundedRectangle (box, 4.0f);
        g.setColour (p.panelBorder);
        g.drawRoundedRectangle (box, 4.0f, 1.0f);

        for (int i = 0; i < lines.size(); ++i)
        {
            g.setColour (colours[(size_t) i]);
            g.drawText (lines[i], box.reduced (8.0f, 4.0f).withHeight (16.0f).translated (0.0f, 16.0f * (float) i), juce::Justification::centredLeft, true);
        }
    }
}

void AnalysisSpectrumView::mouseMove (const juce::MouseEvent& e)
{
    m_hoverX = m_plot.contains (e.getPosition()) ? std::optional<float> (e.position.x) : std::nullopt;
    repaint();
}

void AnalysisSpectrumView::mouseExit (const juce::MouseEvent&)
{
    m_hoverX.reset();
    repaint();
}

//==============================================================================
// Masking
//==============================================================================
AnalysisMaskingView::AnalysisMaskingView (AnalysisResultsModel& model, AnalysisResultsSelection& selection)
    : AnalysisResultsView (model, selection)
{
}

std::vector<size_t> AnalysisMaskingView::pairedSources() const
{
    std::vector<size_t> paired;

    for (auto i : m_model->getCheckedSources())
    {
        if (m_model->getSources()[i].m_point != MBoxAnalysisPoint::PostTrackInserts)
            continue;

        for (auto j : m_model->getCheckedSources())
        {
            if (j != i && m_model->findCrossTrack (i, j) != nullptr)
            {
                paired.push_back (i);
                break;
            }
        }
    }

    return paired;
}

void AnalysisMaskingView::refresh()
{
    const auto paired = pairedSources();
    const auto inPaired = [&] (size_t i) { return std::find (paired.begin(), paired.end(), i) != paired.end(); };

    // A pair to detail: the clicked one while it's shown, else the most overlapping
    if (! m_selection.m_pair.has_value() || ! inPaired (m_selection.m_pair->first) || ! inPaired (m_selection.m_pair->second))
    {
        m_selection.m_pair.reset();
        double best = -1.0;

        for (size_t a = 0; a < paired.size(); ++a)
        {
            for (size_t b = a + 1; b < paired.size(); ++b)
            {
                if (const auto* x = m_model->findCrossTrack (paired[a], paired[b]))
                {
                    const auto* overlap = AnalysisHelpers::find (x->m_summary.m_measurements, MBoxMeasurementType::BandOverlap);

                    if (overlap != nullptr && overlap->m_value.value_or (-1.0) > best)
                    {
                        best = *overlap->m_value;
                        m_selection.m_pair = std::make_pair (paired[a], paired[b]);
                    }
                }
            }
        }
    }

    repaint();
}

juce::Rectangle<int> AnalysisMaskingView::matrixArea() const
{
    auto area = getLocalBounds().withTrimmedTop (30);
    return area.removeFromLeft (juce::jmin (area.getWidth() * 45 / 100, area.getHeight() + 140));
}

juce::Rectangle<int> AnalysisMaskingView::detailArea() const
{
    return getLocalBounds().withTrimmedTop (30).withTrimmedLeft (matrixArea().getWidth() + 20);
}

juce::Rectangle<float> AnalysisMaskingView::cellBounds (size_t row, size_t column, size_t count) const
{
    const auto area = matrixArea().withTrimmedLeft (140).withTrimmedTop (22).toFloat();
    const auto size = juce::jmin (area.getWidth(), area.getHeight()) / (float) juce::jmax<size_t> (1, count);
    return { area.getX() + size * (float) column, area.getY() + size * (float) row, size, size };
}

void AnalysisMaskingView::paint (juce::Graphics& g)
{
    if (! m_model->isValid())
        return;

    const auto& p = palette();
    g.setColour (p.text);
    g.setFont (ui::LookAndFeel::makeFont (13.0f));
    g.drawText ("Band overlap between the tracks after their inserts (bus 1), on common bands: 1 is the same spectral balance, "
                "0 nothing in common. Click a cell for its bands.",
                getLocalBounds().removeFromTop (26), juce::Justification::centredLeft, true);

    const auto paired = pairedSources();

    if (paired.size() < 2)
    {
        drawEmpty (g, getLocalBounds().withTrimmedTop (30),
                   m_model->getCrossTrack().empty() ? "No masking data in this session: it compares the tracks after their inserts, "
                                                      "and needs at least two of them. Run the analysis again to get it."
                                                    : "Check two or more tracks after their inserts (\"Inserts\") on the left to compare them.");
        return;
    }

    // The matrix
    const auto count = paired.size();
    const auto first = cellBounds (0, 0, count);
    g.setFont (ui::LookAndFeel::makeFont (11.5f));

    for (size_t r = 0; r < count; ++r)
    {
        const auto& source = m_model->getSources()[paired[r]];
        const auto row = cellBounds (r, 0, count);
        g.setColour (source.m_colour);
        g.fillRoundedRectangle (juce::Rectangle<float> ((float) matrixArea().getX(), row.getCentreY() - 4.0f, 8.0f, 8.0f), 2.0f);
        g.setColour (p.text);
        g.drawText (juce::String ((int) r + 1) + "  " + source.m_name,
                    juce::Rectangle<float> ((float) matrixArea().getX() + 12.0f, row.getY(), 124.0f, row.getHeight()), juce::Justification::centredLeft, true);
        g.drawText (juce::String ((int) r + 1), juce::Rectangle<float> (cellBounds (0, r, count).getX(), first.getY() - 20.0f, first.getWidth(), 18.0f),
                    juce::Justification::centred, false);

        for (size_t c = 0; c < count; ++c)
        {
            const auto cell = cellBounds (r, c, count).reduced (1.5f);

            if (r == c)
            {
                g.setColour (source.m_colour.withAlpha (0.25f));
                g.fillRoundedRectangle (cell, 3.0f);
                continue;
            }

            const auto* x = m_model->findCrossTrack (paired[r], paired[c]);
            const auto* overlap = x != nullptr ? AnalysisHelpers::find (x->m_summary.m_measurements, MBoxMeasurementType::BandOverlap) : nullptr;
            const auto value = overlap != nullptr ? overlap->m_value : std::nullopt;

            g.setColour (value.has_value() ? p.panelFill.interpolatedWith (p.accentWarm, (float) juce::jlimit (0.0, 1.0, *value)) : p.panelFill);
            g.fillRoundedRectangle (cell, 3.0f);

            const auto selected = m_selection.m_pair.has_value()
                               && ((m_selection.m_pair->first == paired[r] && m_selection.m_pair->second == paired[c])
                                   || (m_selection.m_pair->first == paired[c] && m_selection.m_pair->second == paired[r]));

            if (selected)
            {
                g.setColour (juce::Colours::white);
                g.drawRoundedRectangle (cell, 3.0f, 2.0f);
            }

            if (cell.getWidth() >= 26.0f)
            {
                g.setColour (value.value_or (0.0) > 0.55 ? p.textOnAccent : p.text);
                g.drawText (value.has_value() ? juce::String (*value, 2) : juce::String ("-"), cell, juce::Justification::centred, false);
            }
        }
    }

    if (m_selection.m_pair.has_value())
        paintDetail (g, detailArea(), m_selection.m_pair->first, m_selection.m_pair->second);
}

void AnalysisMaskingView::paintDetail (juce::Graphics& g, juce::Rectangle<int> area, size_t a, size_t b)
{
    const auto& p = palette();
    const auto* x = m_model->findCrossTrack (a, b);

    if (x == nullptr || area.getWidth() < 120)
        return;

    const auto& sa = m_model->getSources()[a];
    const auto& sb = m_model->getSources()[b];
    const auto* overlap = AnalysisHelpers::find (x->m_summary.m_measurements, MBoxMeasurementType::BandOverlap);
    const auto* correlation = AnalysisHelpers::find (x->m_summary.m_measurements, MBoxMeasurementType::SpectralCorrelation);

    g.setFont (ui::LookAndFeel::makeFont (13.0f, true));
    g.setColour (p.text);
    g.drawText (sa.m_name + "  vs  " + sb.m_name, area.removeFromTop (20), juce::Justification::centredLeft, true);
    g.setFont (ui::LookAndFeel::makeFont (12.0f));
    g.setColour (p.textDim.brighter (0.4f));
    g.drawText ("Overlap " + (overlap != nullptr && overlap->m_value.has_value() ? juce::String (*overlap->m_value, 2) : juce::String ("-"))
                    + "   |   spectral correlation "
                    + (correlation != nullptr && correlation->m_value.has_value() ? juce::String (*correlation->m_value, 2) : juce::String ("-"))
                    + "   |   bars: each one's share of its energy; white: the share both have",
                area.removeFromTop (18), juce::Justification::centredLeft, true);
    area.removeFromTop (8);

    // Each band: the two sources' shares of their own energy, and the part they share
    auto strip = area.removeFromBottom (46);
    auto chart = area.withTrimmedBottom (22);
    const auto bandsA = m_model->getSummaryBands (a, true);
    const auto bandsB = m_model->getSummaryBands (b, true);
    const auto& bands = x->m_summary.m_frequencyBands;

    auto shareOf = [] (const std::vector<MBoxFrequencyBandMeasurement>& list, const MBoxFrequencyBandMeasurement& band)
    {
        for (const auto& item : list)
            if (std::abs (item.m_minFrequency - band.m_minFrequency) < 0.01 && std::abs (item.m_maxFrequency - band.m_maxFrequency) < 0.01)
                return item.m_relativeEnergy.value_or (0.0);

        return 0.0;
    };

    double top = 0.05;

    for (const auto& band : bands)
        top = juce::jmax (top, shareOf (bandsA, band), shareOf (bandsB, band));

    fillPlot (g, chart);
    const auto plot = chart.toFloat().reduced (6.0f, 6.0f);
    const auto slot = plot.getWidth() / (float) juce::jmax<size_t> (1, bands.size());
    g.setFont (ui::LookAndFeel::makeFont (10.5f));

    for (size_t i = 0; i < bands.size(); ++i)
    {
        const auto x0 = plot.getX() + slot * (float) i;
        const auto shareA = shareOf (bandsA, bands[i]), shareB = shareOf (bandsB, bands[i]);
        const auto barWidth = slot * 0.36f;
        auto heightOf = [&] (double share) { return (float) (share / top) * plot.getHeight(); };

        g.setColour (sa.m_colour.withAlpha (0.8f));
        g.fillRect (juce::Rectangle<float> (x0 + slot * 0.12f, plot.getBottom() - heightOf (shareA), barWidth, heightOf (shareA)));
        g.setColour (sb.m_colour.withAlpha (0.8f));
        g.fillRect (juce::Rectangle<float> (x0 + slot * 0.52f, plot.getBottom() - heightOf (shareB), barWidth, heightOf (shareB)));

        // The shared part, across both bars
        const auto shared = juce::jmin (shareA, shareB);
        g.setColour (juce::Colours::white.withAlpha (0.85f));
        g.fillRect (juce::Rectangle<float> (x0 + slot * 0.12f, plot.getBottom() - heightOf (shared) - 1.0f, slot * 0.76f, 2.0f));

        g.setColour (p.textDim.brighter (0.3f));
        g.drawText (juce::String (bands[i].m_name), juce::Rectangle<float> (x0, (float) chart.getBottom() + 3.0f, slot, 14.0f),
                    juce::Justification::centred, true);
    }

    // Overlap per bar
    const auto& series = m_model->getCrossTrackSeries (*x, MBoxAnalysisAggregationMode::Measure);

    if (series.m_points.empty())
        return;

    g.setColour (p.textDim.brighter (0.3f));
    g.drawText ("Overlap per bar", strip.removeFromTop (16), juce::Justification::centredLeft, false);
    const auto info = m_model->getInfo();
    const auto span = (double) juce::jmax<std::int64_t> (1, info.m_endSample - info.m_startSample);
    const auto row = strip.toFloat().withHeight (18.0f);

    for (const auto& point : series.m_points)
    {
        const auto x0 = row.getX() + (float) ((double) (point.m_start - info.m_startSample) / span) * row.getWidth();
        const auto x1 = row.getX() + (float) ((double) (point.m_end - info.m_startSample) / span) * row.getWidth();
        g.setColour (point.m_value.has_value() ? p.panelFill.interpolatedWith (p.accentWarm, (float) juce::jlimit (0.0, 1.0, *point.m_value))
                                               : p.panelFill.darker (0.3f));
        g.fillRect (juce::Rectangle<float> (x0, row.getY(), juce::jmax (1.0f, x1 - x0 - 1.0f), row.getHeight()));
    }

    g.setColour (p.textDim);
    g.setFont (ui::LookAndFeel::makeFont (10.0f));
    g.drawText ("bar " + juce::String (m_model->barAtSample (info.m_startSample).m_bar), row.translated (0.0f, 18.0f).withHeight (12.0f),
                juce::Justification::centredLeft, false);
    g.drawText ("bar " + juce::String (m_model->barAtSample (info.m_endSample - 1).m_bar), row.translated (0.0f, 18.0f).withHeight (12.0f),
                juce::Justification::centredRight, false);
}

void AnalysisMaskingView::mouseDown (const juce::MouseEvent& e)
{
    const auto paired = pairedSources();

    for (size_t r = 0; r < paired.size(); ++r)
    {
        for (size_t c = 0; c < paired.size(); ++c)
        {
            if (r != c && cellBounds (r, c, paired.size()).contains (e.position) && m_model->findCrossTrack (paired[r], paired[c]) != nullptr)
            {
                m_selection.m_pair = std::make_pair (paired[r], paired[c]);
                m_selection.changed();
                return;
            }
        }
    }
}
