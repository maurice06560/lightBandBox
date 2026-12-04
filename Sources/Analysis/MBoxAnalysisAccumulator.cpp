#include "MBoxAnalysisAccumulator.h"

#include <cmath>

namespace
{
    double clampDb (double db)
    {
        return std::isfinite (db) ? juce::jmax (analysisSilenceFloorDb, db) : analysisSilenceFloorDb;
    }

    double powerToDb (double power)       { return power > 0.0 ? clampDb (10.0 * std::log10 (power)) : analysisSilenceFloorDb; }
    double amplitudeToDb (double value)   { return value > 0.0 ? clampDb (20.0 * std::log10 (value)) : analysisSilenceFloorDb; }

    // Linear interpolation between closest ranks; values must be sorted
    double percentile (const std::vector<double>& sorted, double fraction)
    {
        if (sorted.size() == 1)
            return sorted.front();

        const auto position = fraction * (double) (sorted.size() - 1);
        const auto lower = (size_t) std::floor (position);
        const auto upper = juce::jmin (lower + 1, sorted.size() - 1);
        return sorted[lower] + (sorted[upper] - sorted[lower]) * (position - (double) lower);
    }

    bool isMaxRule (MBoxAggregationRule rule)
    {
        return rule == MBoxAggregationRule::MaxAmplitudeDb || rule == MBoxAggregationRule::MaxLoudness;
    }

}

double loudnessOf (double power)
{
    return power > 0.0 ? clampDb (-0.691 + 10.0 * std::log10 (power)) : analysisSilenceFloorDb;
}

std::optional<double> integratedLoudness (const std::vector<double>& blockPowers)
{
    double sum = 0.0;
    int count = 0;

    for (auto power : blockPowers)
        if (loudnessOf (power) > -70.0)
        {
            sum += power;
            ++count;
        }

    if (count == 0)
        return std::nullopt;

    const auto relativeGate = loudnessOf (sum / count) - 10.0;
    double gatedSum = 0.0;
    int gatedCount = 0;

    for (auto power : blockPowers)
        if (const auto l = loudnessOf (power); l > -70.0 && l > relativeGate)
        {
            gatedSum += power;
            ++gatedCount;
        }

    return gatedCount > 0 ? std::optional<double> (loudnessOf (gatedSum / gatedCount)) : std::nullopt;
}

std::optional<double> loudnessRange (const std::vector<double>& shortTermPowers)
{
    double sum = 0.0;
    int count = 0;

    for (auto power : shortTermPowers)
        if (loudnessOf (power) > -70.0)
        {
            sum += power;
            ++count;
        }

    if (count < 2)
        return std::nullopt;

    const auto relativeGate = loudnessOf (sum / count) - 20.0;
    std::vector<double> loudness;

    for (auto power : shortTermPowers)
        if (const auto l = loudnessOf (power); l > -70.0 && l > relativeGate)
            loudness.push_back (l);

    if (loudness.size() < 2)
        return std::nullopt;

    std::sort (loudness.begin(), loudness.end());
    return percentile (loudness, 0.95) - percentile (loudness, 0.10);
}

//==============================================================================
void MBoxAnalysisResultAccumulator::prepare (std::int64_t start, std::int64_t end, std::int64_t startTick, std::int64_t endTick,
                                             double sampleRate, std::vector<Layout> layouts,
                                             const MBoxAnalysisAggregationConfiguration& summaryStorage)
{
    m_sampleRate = sampleRate;
    m_startTick = startTick;
    m_endTick = endTick;
    m_sets.clear();
    m_declarations.clear();
    m_rules.clear();
    m_slots.clear();
    m_discontinuous = false;

    FrameSet summary;
    summary.m_configuration = summaryStorage;
    summary.m_boundaries = { start, end };
    summary.m_frames.resize (1);
    summary.m_frames[0].m_start = start;
    summary.m_frames[0].m_end = end;
    summary.m_frames[0].m_startTick = (double) startTick;
    summary.m_frames[0].m_endTick = (double) endTick;
    m_sets.push_back (std::move (summary));

    for (auto& layout : layouts)
    {
        if (layout.m_boundaries.size() < 2)
            continue;

        FrameSet set;
        set.m_configuration = layout.m_configuration;
        set.m_boundaries = layout.m_boundaries;
        set.m_frames.resize (layout.m_boundaries.size() - 1);

        for (size_t i = 0; i < set.m_frames.size(); ++i)
        {
            auto& frame = set.m_frames[i];
            frame.m_start = layout.m_boundaries[i];
            frame.m_end = layout.m_boundaries[i + 1];
            frame.m_startTick = i < layout.m_tickBoundaries.size() ? layout.m_tickBoundaries[i] : 0.0;
            frame.m_endTick = i + 1 < layout.m_tickBoundaries.size() ? layout.m_tickBoundaries[i + 1] : 0.0;
        }

        m_sets.push_back (std::move (set));
    }
}

void MBoxAnalysisResultAccumulator::declare (MBoxMeasurementType type, MBoxMeasurementUnit unit, MBoxChannelScope scope,
                                             std::int64_t algorithmId, MBoxAggregationRule rule, MBoxAnalysisQuality qualityWhenMissing)
{
    const Key key { (int) type, (int) scope, algorithmId };

    if (m_rules.count (key) > 0)
        return;

    m_rules[key] = rule;
    m_declarations.push_back ({ type, unit, scope, algorithmId, rule, qualityWhenMissing });
}

template <typename Function>
void MBoxAnalysisResultAccumulator::forEachFrame (std::int64_t position, Function&& function)
{
    for (auto& set : m_sets)
    {
        const auto& b = set.m_boundaries;
        const auto clamped = juce::jlimit (b.front(), b.back() - 1, position);
        const auto it = std::upper_bound (b.begin(), b.end(), clamped);
        const auto index = juce::jlimit<std::ptrdiff_t> (0, (std::ptrdiff_t) set.m_frames.size() - 1, std::distance (b.begin(), it) - 1);
        function (set.m_frames[(size_t) index]);
    }
}

void MBoxAnalysisResultAccumulator::add (const MBoxObservation& o)
{
    const Key key { (int) o.m_type, (int) o.m_scope, o.m_algorithmId };
    const auto rule = m_rules.count (key) > 0 ? m_rules[key] : MBoxAggregationRule::Mean;

    forEachFrame ((o.m_start + o.m_end) / 2, [&] (Frame& frame)
    {
        auto& stat = frame.m_stats[key];

        if (isMaxRule (rule))
        {
            stat.m_a = stat.m_count == 0 ? o.m_a : juce::jmax (stat.m_a, o.m_a);
        }
        else
        {
            stat.m_a += o.m_a;
            stat.m_b += o.m_b;
            stat.m_c += o.m_c;
        }

        ++stat.m_count;
        stat.m_start = juce::jmin (stat.m_start, o.m_start);
        stat.m_end = juce::jmax (stat.m_end, o.m_end);
        frame.m_hasData = true;
    });
}

void MBoxAnalysisResultAccumulator::addValue (const MBoxObservation& o, double value)
{
    const Key key { (int) o.m_type, (int) o.m_scope, o.m_algorithmId };

    forEachFrame ((o.m_start + o.m_end) / 2, [&] (Frame& frame)
    {
        auto& stat = frame.m_stats[key];
        stat.m_values.push_back (value);
        ++stat.m_count;
        stat.m_start = juce::jmin (stat.m_start, o.m_start);
        stat.m_end = juce::jmax (stat.m_end, o.m_end);
        frame.m_hasData = true;
    });
}

void MBoxAnalysisResultAccumulator::addBand (std::int64_t algorithmId, const MBoxFrequencyBand& band, MBoxChannelScope scope,
                                             double power, double totalPower, std::int64_t start, std::int64_t end)
{
    forEachFrame ((start + end) / 2, [&] (Frame& frame)
    {
        auto& stat = frame.m_bands[{ algorithmId, band.m_bandId }];
        stat.m_band = band;
        stat.m_scope = scope;
        stat.m_power += power;
        stat.m_total += totalPower;
        ++stat.m_count;
        frame.m_hasData = true;
    });
}

void MBoxAnalysisResultAccumulator::addSpectrum (std::int64_t algorithmId, int fftSize, double sampleRate, MBoxAnalysisWindowFunction window,
                                                 MBoxChannelScope scope, const float* power, int numBins, std::int64_t start, std::int64_t end)
{
    const auto position = (start + end) / 2;

    for (auto& set : m_sets)
    {
        if (! set.m_configuration.m_storeFullSpectrum)
            continue;

        const auto& b = set.m_boundaries;
        const auto clamped = juce::jlimit (b.front(), b.back() - 1, position);
        const auto index = juce::jlimit<std::ptrdiff_t> (0, (std::ptrdiff_t) set.m_frames.size() - 1,
                                                         std::distance (b.begin(), std::upper_bound (b.begin(), b.end(), clamped)) - 1);
        auto& stat = set.m_frames[(size_t) index].m_spectra[algorithmId];

        if (stat.m_sum.empty())
        {
            stat.m_sum.assign ((size_t) numBins, 0.0);
            stat.m_fftSize = fftSize;
            stat.m_sampleRate = sampleRate;
            stat.m_window = window;
            stat.m_scope = scope;
        }

        for (int i = 0; i < numBins && i < (int) stat.m_sum.size(); ++i)
            stat.m_sum[(size_t) i] += power[i];

        ++stat.m_count;
        stat.m_start = juce::jmin (stat.m_start, start);
        stat.m_end = juce::jmax (stat.m_end, end);
    }
}

void MBoxAnalysisResultAccumulator::markDiscontinuity (std::int64_t position)
{
    m_discontinuous = true;
    forEachFrame (position, [] (Frame& frame) { frame.m_discontinuous = true; });
}

void MBoxAnalysisResultAccumulator::setSlotAt (std::int64_t position, int bank, int slot)
{
    if (! m_slots.empty() && std::get<1> (m_slots.back()) == bank && std::get<2> (m_slots.back()) == slot)
        return;

    m_slots.emplace_back (position, bank, slot);
}

std::pair<int, int> MBoxAnalysisResultAccumulator::getSlotAt (std::int64_t position) const
{
    std::pair<int, int> result { 0, 0 };

    for (const auto& [from, bank, slot] : m_slots)
    {
        if (from > position && result.first != 0)
            break;

        result = { bank, slot };   // the first change also covers what comes before it
    }

    return result;
}

//==============================================================================
void MBoxAnalysisResultAccumulator::fill (const Frame& frame, const MBoxAnalysisAggregationConfiguration& storage,
                                          std::vector<MBoxMeasurement>& measurements, std::vector<MBoxFrequencyBandMeasurement>& bands,
                                          std::vector<MBoxSpectrumMeasurement>& spectra) const
{
    if (storage.m_storeScalarMeasurements)
    {
        for (const auto& d : m_declarations)
        {
            MBoxMeasurement m;
            m.m_measurementType = d.m_type;
            m.m_algorithmConfigurationId = d.m_algorithmId;
            m.m_unit = d.m_unit;
            m.m_channelScope = d.m_scope;
            m.m_measurementStartSample = frame.m_start;
            m.m_measurementEndSample = frame.m_end;

            const auto it = frame.m_stats.find ({ (int) d.m_type, (int) d.m_scope, d.m_algorithmId });

            if (d.m_rule == MBoxAggregationRule::Derived)
            {
                measurements.push_back (m);   // computed below
                continue;
            }

            if (it == frame.m_stats.end() || it->second.m_count == 0)
            {
                // A count with nothing counted, over audio that was analysed, is zero
                if (d.m_rule == MBoxAggregationRule::Sum && frame.m_hasData)
                {
                    m.m_integerValue = 0;
                    m.m_quality = frame.m_discontinuous ? MBoxAnalysisQuality::Discontinuous : MBoxAnalysisQuality::Valid;
                }
                else
                {
                    m.m_quality = d.m_qualityWhenMissing;
                }

                measurements.push_back (m);
                continue;
            }

            const auto& s = it->second;
            m.m_measurementStartSample = s.m_start;
            m.m_measurementEndSample = s.m_end;
            auto quality = MBoxAnalysisQuality::Valid;

            switch (d.m_rule)
            {
                case MBoxAggregationRule::MaxAmplitudeDb:  m.m_value = amplitudeToDb (s.m_a); break;
                case MBoxAggregationRule::MeanSquareDb:
                    if (s.m_b > 0.0) m.m_value = powerToDb (s.m_a / s.m_b); else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::Sum:             m.m_integerValue = (std::int64_t) std::llround (s.m_a); break;
                case MBoxAggregationRule::Mean:
                    if (s.m_b > 0.0) m.m_value = s.m_a / s.m_b; else quality = MBoxAnalysisQuality::Invalid;
                    break;
                case MBoxAggregationRule::MeanLog2Hz:
                    if (s.m_b > 0.0) m.m_value = std::exp2 (s.m_a / s.m_b); else quality = MBoxAnalysisQuality::Invalid;
                    break;
                case MBoxAggregationRule::DeviationCents:
                    if (s.m_b > 0.0)
                    {
                        const auto mean = s.m_a / s.m_b;
                        m.m_value = 1200.0 * std::sqrt (juce::jmax (0.0, s.m_c / s.m_b - mean * mean));
                    }
                    else
                    {
                        quality = MBoxAnalysisQuality::Invalid;
                    }
                    break;
                case MBoxAggregationRule::Correlation:
                    if (s.m_b > 0.0 && s.m_c > 0.0) m.m_value = juce::jlimit (-1.0, 1.0, s.m_a / std::sqrt (s.m_b * s.m_c));
                    else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::RatioDb:
                    if (s.m_b > 0.0) m.m_value = powerToDb (s.m_a / s.m_b); else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::Ratio:
                    if (s.m_b > 0.0) m.m_value = s.m_a / s.m_b; else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::MaxLoudness:     m.m_value = loudnessOf (s.m_a); break;
                case MBoxAggregationRule::GatedLoudness:
                    if (const auto value = integratedLoudness (s.m_values)) m.m_value = value; else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::LoudnessRange:
                    if (const auto value = loudnessRange (s.m_values)) m.m_value = value; else quality = MBoxAnalysisQuality::InsufficientData;
                    break;
                case MBoxAggregationRule::PercentileSpread:
                    if (s.m_values.size() >= 2)
                    {
                        auto sorted = s.m_values;
                        std::sort (sorted.begin(), sorted.end());
                        m.m_value = percentile (sorted, 0.95) - percentile (sorted, 0.10);
                    }
                    else
                    {
                        quality = MBoxAnalysisQuality::InsufficientData;
                    }
                    break;
                case MBoxAggregationRule::Derived:
                    break;
            }

            if (quality == MBoxAnalysisQuality::Valid && frame.m_discontinuous)
                quality = MBoxAnalysisQuality::Discontinuous;

            m.m_quality = quality;
            measurements.push_back (m);
        }

        // Derived values, from measurements of the same frame
        auto find = [&] (MBoxMeasurementType type, std::optional<MBoxChannelScope> scope) -> const MBoxMeasurement*
        {
            for (const auto& m : measurements)
                if (m.m_measurementType == type && (! scope.has_value() || m.m_channelScope == *scope) && m.m_value.has_value())
                    return &m;

            return nullptr;
        };

        for (auto& m : measurements)
        {
            const auto it = std::find_if (m_declarations.begin(), m_declarations.end(), [&] (const auto& d)
            {
                return d.m_type == m.m_measurementType && d.m_scope == m.m_channelScope && d.m_algorithmId == m.m_algorithmConfigurationId;
            });

            if (it == m_declarations.end() || it->m_rule != MBoxAggregationRule::Derived)
                continue;

            const MBoxMeasurement* first = nullptr;
            const MBoxMeasurement* second = nullptr;

            if (m.m_measurementType == MBoxMeasurementType::CrestFactor)
            {
                first = find (MBoxMeasurementType::SamplePeak, m.m_channelScope);
                second = find (MBoxMeasurementType::Rms, m.m_channelScope);
            }
            else if (m.m_measurementType == MBoxMeasurementType::PeakToLoudnessRatio)
            {
                first = find (MBoxMeasurementType::TruePeak, std::nullopt);
                first = first != nullptr ? first : find (MBoxMeasurementType::SamplePeak, std::nullopt);
                second = find (MBoxMeasurementType::IntegratedLoudness, std::nullopt);
            }
            else if (m.m_measurementType == MBoxMeasurementType::SignalToNoiseRatio)
            {
                first = find (MBoxMeasurementType::Rms, std::nullopt);
                second = find (MBoxMeasurementType::NoiseFloor, std::nullopt);
            }

            // Silence on both sides gives no meaningful difference
            if (first != nullptr && second != nullptr && *second->m_value > analysisSilenceFloorDb)
            {
                m.m_value = *first->m_value - *second->m_value;
                m.m_measurementStartSample = juce::jmin (first->m_measurementStartSample, second->m_measurementStartSample);
                m.m_measurementEndSample = juce::jmax (first->m_measurementEndSample, second->m_measurementEndSample);
                m.m_quality = frame.m_discontinuous ? MBoxAnalysisQuality::Discontinuous : MBoxAnalysisQuality::Valid;
            }
            else
            {
                m.m_quality = it->m_qualityWhenMissing;
            }
        }
    }

    if (storage.m_storeFrequencyBands)
    {
        for (const auto& [key, stat] : frame.m_bands)
        {
            MBoxFrequencyBandMeasurement b;
            b.m_algorithmConfigurationId = key.first;
            b.m_bandId = stat.m_band.m_bandId;
            b.m_name = stat.m_band.m_name;
            b.m_minFrequency = stat.m_band.m_minFrequency;
            b.m_maxFrequency = stat.m_band.m_maxFrequency;
            b.m_channelScope = stat.m_scope;

            if (stat.m_count > 0)
            {
                const auto power = stat.m_power / (double) stat.m_count;
                b.m_linearEnergy = power;
                b.m_levelDb = powerToDb (power);

                if (stat.m_total > 0.0)
                    b.m_relativeEnergy = stat.m_power / stat.m_total;
            }

            b.m_quality = frame.m_discontinuous ? MBoxAnalysisQuality::Discontinuous : MBoxAnalysisQuality::Valid;
            bands.push_back (b);
        }
    }

    if (storage.m_storeFullSpectrum)
    {
        for (const auto& [algorithmId, stat] : frame.m_spectra)
        {
            MBoxSpectrumMeasurement s;
            s.m_algorithmConfigurationId = algorithmId;
            s.m_fftSize = stat.m_fftSize;
            s.m_sampleRate = stat.m_sampleRate;
            s.m_frequencyResolution = stat.m_sampleRate / (double) stat.m_fftSize;
            s.m_windowFunction = stat.m_window;
            s.m_channelScope = stat.m_scope;
            s.m_measurementStartSample = stat.m_start;
            s.m_measurementEndSample = stat.m_end;
            s.m_bins.resize (stat.m_sum.size());

            for (size_t i = 0; i < stat.m_sum.size(); ++i)
                s.m_bins[i] = (float) (stat.m_sum[i] / (double) juce::jmax<std::int64_t> (1, stat.m_count));

            s.m_quality = frame.m_discontinuous ? MBoxAnalysisQuality::Discontinuous : MBoxAnalysisQuality::Valid;
            spectra.push_back (std::move (s));
        }
    }
}

void MBoxAnalysisResultAccumulator::truncate (std::int64_t end, double endTick)
{
    for (auto& set : m_sets)
    {
        // The summary keeps its one frame, empty if need be
        const size_t keep = &set == &m_sets.front() ? 1 : 0;

        while (set.m_frames.size() > keep && set.m_frames.back().m_start >= end)
            set.m_frames.pop_back();

        if (! set.m_frames.empty() && set.m_frames.back().m_end > end)
        {
            auto& frame = set.m_frames.back();
            frame.m_end = juce::jmax (frame.m_start, end);
            frame.m_endTick = endTick;
            frame.m_truncated = true;
        }

        while (set.m_boundaries.size() > set.m_frames.size() + 1)
            set.m_boundaries.pop_back();

        if (! set.m_boundaries.empty() && ! set.m_frames.empty())
            set.m_boundaries.back() = set.m_frames.back().m_end;
    }

    m_endTick = juce::jmin (m_endTick, (std::int64_t) std::llround (endTick));
}

MBoxAnalysisSummary MBoxAnalysisResultAccumulator::makeSummary() const
{
    MBoxAnalysisSummary summary;

    if (m_sets.empty())
        return summary;

    const auto& frame = m_sets[0].m_frames[0];
    summary.m_startSample = frame.m_start;
    summary.m_endSample = frame.m_end;
    summary.m_startTick = m_startTick;
    summary.m_endTick = m_endTick;
    fill (frame, m_sets[0].m_configuration, summary.m_measurements, summary.m_frequencyBands, summary.m_spectra);
    return summary;
}

std::vector<MBoxAnalysisFrame> MBoxAnalysisResultAccumulator::makeFrames() const
{
    std::vector<MBoxAnalysisFrame> frames;

    for (size_t s = 1; s < m_sets.size(); ++s)
    {
        const auto& set = m_sets[s];

        for (const auto& frame : set.m_frames)
        {
            MBoxAnalysisFrame out;
            out.m_startSample = frame.m_start;
            out.m_endSample = frame.m_end;
            out.m_startTick = frame.m_startTick;
            out.m_endTick = frame.m_endTick;
            out.m_aggregationMode = set.m_configuration.m_mode;
            std::tie (out.m_bank, out.m_slot) = getSlotAt (frame.m_start);
            out.m_quality = frame.m_discontinuous ? MBoxAnalysisQuality::Discontinuous
                          : frame.m_truncated     ? MBoxAnalysisQuality::Incomplete
                          : frame.m_hasData       ? MBoxAnalysisQuality::Valid
                                                  : MBoxAnalysisQuality::InsufficientData;
            fill (frame, set.m_configuration, out.m_measurements, out.m_frequencyBands, out.m_spectra);
            frames.push_back (std::move (out));
        }
    }

    return frames;
}
