#pragma once

#include "MBoxAnalysisTypes.h"

#include <juce_core/juce_core.h>

#include <limits>
#include <map>
#include <optional>
#include <tuple>

//==============================================================================
// How the observations of one measurement combine into a frame's value. Each keeps the
// underlying statistics (energies, maxima, counts, block powers), never averages of dB values,
// so a summary over a whole range is exact (spec §9.2).
//==============================================================================
enum class MBoxAggregationRule
{
    MaxAmplitudeDb,    // a: linear amplitude, max -> 20 log10
    MeanSquareDb,      // a: sum of squares, b: sample count -> 10 log10 (a / b)
    Sum,               // a: count -> integer
    Mean,              // a: sum of value x weight, b: sum of weights -> a / b
    MeanLog2Hz,        // a: sum of log2(f) x w, b: sum of w, c: sum of log2(f)^2 x w -> 2^(a / b)
    DeviationCents,    // same sums -> 1200 x standard deviation of log2(f)
    Correlation,       // a: sum LR, b: sum L^2, c: sum R^2 -> a / sqrt (b c)
    RatioDb,           // a, b: energies -> 10 log10 (a / b)
    Ratio,             // a / b
    MaxLoudness,       // a: K-weighted mean square, max -> LUFS
    GatedLoudness,     // values: 400 ms block powers -> integrated LUFS (BS.1770-4 gating)
    LoudnessRange,     // values: short-term powers -> LRA in LU (EBU Tech 3342)
    PercentileSpread,  // values: dB -> P95 - P10
    Derived            // computed from other measurements of the frame (crest factor, PLR, SNR)
};

// One measured quantity over [m_start, m_end) song frames
struct MBoxObservation
{
    MBoxMeasurementType m_type { MBoxMeasurementType::SamplePeak };
    MBoxChannelScope m_scope { MBoxChannelScope::Mono };
    std::int64_t m_algorithmId { 0 };
    std::int64_t m_start { 0 }, m_end { 0 };
    double m_a { 0.0 }, m_b { 0.0 }, m_c { 0.0 };
};

//==============================================================================
// Collects what a tap's algorithms measure and aggregates it into the frames of each
// aggregation configuration, plus the complete-range summary. Analysis worker thread only.
//
// Algorithms declare every measurement they produce first, so one that never got an
// observation is still reported, without a value and with the quality saying why.
//==============================================================================
class MBoxAnalysisResultAccumulator
{
public:
    // The frames of one aggregation configuration: boundaries[i] to boundaries[i + 1]
    struct Layout
    {
        MBoxAnalysisAggregationConfiguration m_configuration;
        std::vector<std::int64_t> m_boundaries;   // song frames, ascending, at least 2
        std::vector<double> m_tickBoundaries;     // the same positions in ticks
    };

    MBoxAnalysisResultAccumulator() = default;

    // The range [start, end) song frames (ticks for the summary), the frame layouts, and how
    // the summary is stored (from the configuration's completeRange aggregation if any)
    void prepare (std::int64_t start, std::int64_t end, std::int64_t startTick, std::int64_t endTick, double sampleRate,
                  std::vector<Layout> layouts, const MBoxAnalysisAggregationConfiguration& summaryStorage);

    void declare (MBoxMeasurementType type, MBoxMeasurementUnit unit, MBoxChannelScope scope, std::int64_t algorithmId,
                  MBoxAggregationRule rule, MBoxAnalysisQuality qualityWhenMissing = MBoxAnalysisQuality::InsufficientData);

    void add (const MBoxObservation& observation);
    // A value for value-list rules (block powers, dB values)
    void addValue (const MBoxObservation& observation, double value);
    void addBand (std::int64_t algorithmId, const MBoxFrequencyBand& band, MBoxChannelScope scope, double power, double totalPower,
                  std::int64_t start, std::int64_t end);
    void addSpectrum (std::int64_t algorithmId, int fftSize, double sampleRate, MBoxAnalysisWindowFunction window,
                      MBoxChannelScope scope, const float* power, int numBins, std::int64_t start, std::int64_t end);

    // Samples were lost at a position (capture overflow): the frames there are discontinuous
    void markDiscontinuity (std::int64_t position);
    // The bank slot playing from a position on (physical taps)
    void setSlotAt (std::int64_t position, int bank, int slot);

    // The capture ended early at song frame end (a Stop): the summary and the frames end there,
    // frames starting at or after it are dropped and the one it cuts is marked incomplete
    void truncate (std::int64_t end, double endTick);

    MBoxAnalysisSummary makeSummary() const;
    std::vector<MBoxAnalysisFrame> makeFrames() const;

    // The quality of the whole result: discontinuous when a frame is
    MBoxAnalysisQuality getQuality() const noexcept  { return m_discontinuous ? MBoxAnalysisQuality::Discontinuous : MBoxAnalysisQuality::Valid; }

private:
    struct Declaration
    {
        MBoxMeasurementType m_type;
        MBoxMeasurementUnit m_unit;
        MBoxChannelScope m_scope;
        std::int64_t m_algorithmId;
        MBoxAggregationRule m_rule;
        MBoxAnalysisQuality m_qualityWhenMissing;
    };

    using Key = std::tuple<int, int, std::int64_t>;   // type, scope, algorithm

    struct Stat
    {
        double m_a { 0.0 }, m_b { 0.0 }, m_c { 0.0 };
        std::int64_t m_count { 0 };
        std::vector<double> m_values;
        std::int64_t m_start { std::numeric_limits<std::int64_t>::max() }, m_end { std::numeric_limits<std::int64_t>::min() };
    };

    struct BandStat
    {
        MBoxFrequencyBand m_band;
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        double m_power { 0.0 }, m_total { 0.0 };
        std::int64_t m_count { 0 };
    };

    struct SpectrumStat
    {
        int m_fftSize { 0 };
        double m_sampleRate { 0.0 };
        MBoxAnalysisWindowFunction m_window { MBoxAnalysisWindowFunction::Hann };
        MBoxChannelScope m_scope { MBoxChannelScope::Mono };
        std::vector<double> m_sum;
        std::int64_t m_count { 0 };
        std::int64_t m_start { std::numeric_limits<std::int64_t>::max() }, m_end { std::numeric_limits<std::int64_t>::min() };
    };

    struct Frame
    {
        std::int64_t m_start { 0 }, m_end { 0 };
        double m_startTick { 0.0 }, m_endTick { 0.0 };
        std::map<Key, Stat> m_stats;
        std::map<std::pair<std::int64_t, std::int64_t>, BandStat> m_bands;   // (algorithm, band order)
        std::map<std::int64_t, SpectrumStat> m_spectra;
        bool m_discontinuous { false };
        bool m_hasData { false };
        bool m_truncated { false };
    };

    struct FrameSet
    {
        MBoxAnalysisAggregationConfiguration m_configuration;
        std::vector<std::int64_t> m_boundaries;
        std::vector<Frame> m_frames;
    };

    template <typename Function>
    void forEachFrame (std::int64_t position, Function&& function);
    void fill (const Frame& frame, const MBoxAnalysisAggregationConfiguration& storage,
               std::vector<MBoxMeasurement>& measurements, std::vector<MBoxFrequencyBandMeasurement>& bands,
               std::vector<MBoxSpectrumMeasurement>& spectra) const;
    std::pair<int, int> getSlotAt (std::int64_t position) const;

    std::vector<Declaration> m_declarations;
    std::map<Key, MBoxAggregationRule> m_rules;
    std::vector<FrameSet> m_sets;   // m_sets[0] is the summary
    std::vector<std::tuple<std::int64_t, int, int>> m_slots;   // (position, bank, slot)
    double m_sampleRate { 44100.0 };
    std::int64_t m_startTick { 0 }, m_endTick { 0 };
    bool m_discontinuous { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalysisResultAccumulator)
};

// LUFS of a K-weighted mean square (BS.1770: -0.691 + 10 log10)
double loudnessOf (double power);
// Integrated loudness of 400 ms block powers: absolute gate -70 LUFS, relative gate -10 LU
std::optional<double> integratedLoudness (const std::vector<double>& blockPowers);
// Loudness range of short-term powers: absolute gate -70, relative gate -20, P95 - P10
std::optional<double> loudnessRange (const std::vector<double>& shortTermPowers);
