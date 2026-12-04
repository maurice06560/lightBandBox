#include "MBoxAnalysisSession.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>

//==============================================================================
// MBoxAnalysisContext
//==============================================================================
MBoxAnalysisContext::MBoxAnalysisContext (MBoxAnalysisTap& tap, const MBoxAnalysisProfile& profile, double sampleRate,
                                          std::int64_t startTick, std::int64_t endTick,
                                          std::vector<MBoxAnalysisResultAccumulator::Layout> layouts,
                                          const MBoxAnalysisAggregationConfiguration& summaryStorage)
    : m_tap (tap), m_profile (profile)
{
    const auto numChannels = tap.getNumChannels();
    m_accumulator.prepare (tap.getStart(), tap.getEnd(), startTick, endTick, sampleRate, std::move (layouts), summaryStorage);
    m_accumulator.declare (MBoxMeasurementType::Discontinuities, MBoxMeasurementUnit::Count,
                           numChannels >= 2 ? MBoxChannelScope::StereoPair : MBoxChannelScope::Mono, 0, MBoxAggregationRule::Sum);

    m_algorithms = createAnalysisAlgorithms (profile);

    for (auto& algorithm : m_algorithms)
        algorithm->prepare (sampleRate, numChannels, m_accumulator);

    m_scratch.assign ((size_t) numChannels, std::vector<float> ((size_t) MBoxCaptureBuffer::maxBlockFrames, 0.0f));

    for (auto& channel : m_scratch)
        m_scratchPointers.push_back (channel.data());
}

int MBoxAnalysisContext::processAvailable (int maxBlocks)
{
    MBoxCaptureBlock block;
    int done = 0;
    const auto scope = m_tap.getNumChannels() >= 2 ? MBoxChannelScope::StereoPair : MBoxChannelScope::Mono;

    while (done < maxBlocks && m_tap.getBuffer().tryPop (block, m_scratchPointers.data()))
    {
        ++done;

        // Samples were lost, or the position jumped: windows must not span the gap
        if (block.m_discontinuity || (m_expectedNext >= 0 && block.m_songSample != m_expectedNext))
        {
            for (auto& algorithm : m_algorithms)
            {
                algorithm->finalize (m_accumulator);
                algorithm->reset();
            }

            m_accumulator.markDiscontinuity (block.m_songSample);
            m_accumulator.add ({ MBoxMeasurementType::Discontinuities, scope, 0, block.m_songSample, block.m_songSample + 1, 1.0 });
            ++m_discontinuities;
        }

        if (block.m_bank > 0)
            m_accumulator.setSlotAt (block.m_songSample, block.m_bank, block.m_slot);

        const MBoxAudioView view { m_scratchPointers.data(), m_tap.getNumChannels(), block.m_numFrames, block.m_songSample };

        for (auto& algorithm : m_algorithms)
            algorithm->process (view, m_accumulator);

        m_expectedNext = block.m_songSample + block.m_numFrames;
        m_processed.fetch_add ((std::uint64_t) block.m_numFrames, std::memory_order_relaxed);
    }

    return done;
}

void MBoxAnalysisContext::finalize()
{
    if (m_finalized)
        return;

    m_finalized = true;

    for (auto& algorithm : m_algorithms)
        algorithm->finalize (m_accumulator);
}

MBoxAnalysisResult MBoxAnalysisContext::makeResult() const
{
    MBoxAnalysisResult result;
    const auto& tap = m_tap.getConfiguration();
    result.m_sourceType = tap.m_sourceType;
    result.m_trackId = tap.m_trackId;
    result.m_bus = tap.m_bus;
    result.m_analysisPoint = tap.m_analysisPoint;
    result.m_instrumentType = tap.m_instrumentType;
    result.m_profileId = m_profile.m_profileId;
    result.m_profileVersion = m_profile.m_version;
    result.m_channelCount = m_tap.getNumChannels();
    result.m_effectiveLatencySamples = m_tap.getLatencyOffset();
    result.m_summary = m_accumulator.makeSummary();
    result.m_frames = m_accumulator.makeFrames();

    const auto dropped = m_tap.getBuffer().getDroppedSamples();
    const auto captured = m_tap.getCapturedSamples();
    const auto expected = (std::uint64_t) juce::jmax<std::int64_t> (0, m_tap.getEnd() - m_tap.getStart());
    result.m_summary.m_capturedSampleCount = captured;
    result.m_summary.m_processedSampleCount = getProcessedSamples();
    result.m_summary.m_droppedSampleCount = dropped;

    if (captured == 0)
        result.m_quality = MBoxAnalysisQuality::InsufficientData;
    else if (dropped > 0 || captured < expected)
        result.m_quality = MBoxAnalysisQuality::Incomplete;
    else
        result.m_quality = m_accumulator.getQuality();

    return result;
}

//==============================================================================
// MBoxAnalysisWorker
//==============================================================================
MBoxAnalysisWorker::MBoxAnalysisWorker()
    : juce::Thread ("MBox analysis")
{
}

MBoxAnalysisWorker::~MBoxAnalysisWorker()
{
    stopThread (10000);
}

void MBoxAnalysisWorker::start (std::vector<MBoxAnalysisContext*> contexts)
{
    m_contexts = std::move (contexts);
    m_drainRequested = false;
    m_finished = false;
    startThread (juce::Thread::Priority::normal);
}

void MBoxAnalysisWorker::requestCancellation()
{
    stopThread (10000);
}

void MBoxAnalysisWorker::run()
{
    constexpr int blocksPerTurn = 16;

    while (! threadShouldExit())
    {
        // Read before draining: whatever the audio thread pushed before it published the end
        // of capture is then visible below
        const auto draining = m_drainRequested.load();
        int done = 0;

        for (auto* context : m_contexts)
            done += context->processAvailable (blocksPerTurn);

        if (done > 0)
            continue;

        if (draining)
        {
            for (auto* context : m_contexts)
                context->finalize();

            m_finished = true;
            return;
        }

        wait (5);
    }
}

//==============================================================================
// Cross-track
//==============================================================================
namespace
{
    struct BandKey
    {
        double m_min, m_max;
        bool operator< (const BandKey& other) const  { return std::tie (m_min, m_max) < std::tie (other.m_min, other.m_max); }
    };

    // The cross-track measurements of one frame (or the summary) from each source's bands
    void crossTrackOf (const std::vector<const std::vector<MBoxFrequencyBandMeasurement>*>& sourceBands,
                       std::vector<MBoxMeasurement>& measurements, std::vector<MBoxFrequencyBandMeasurement>& bands,
                       std::int64_t start, std::int64_t end)
    {
        // Bands every source measured, by frequency range
        std::map<BandKey, std::vector<const MBoxFrequencyBandMeasurement*>> matched;

        for (const auto* list : sourceBands)
        {
            std::map<BandKey, const MBoxFrequencyBandMeasurement*> firstOfRange;

            for (const auto& band : *list)
                if (band.m_linearEnergy.has_value() && firstOfRange.count ({ band.m_minFrequency, band.m_maxFrequency }) == 0)
                    firstOfRange[{ band.m_minFrequency, band.m_maxFrequency }] = &band;

            for (const auto& [key, band] : firstOfRange)
                matched[key].push_back (band);
        }

        double sharedShare = 0.0, largestShare = 0.0;
        std::vector<double> first, second;

        for (const auto& [key, list] : matched)
        {
            if (list.size() != sourceBands.size())
                continue;

            MBoxFrequencyBandMeasurement b;
            b.m_name = list[0]->m_name;
            b.m_bandId = list[0]->m_bandId;
            b.m_minFrequency = key.m_min;
            b.m_maxFrequency = key.m_max;
            double shared = std::numeric_limits<double>::max(), share = std::numeric_limits<double>::max(), largest = 0.0;

            for (const auto* band : list)
            {
                shared = juce::jmin (shared, *band->m_linearEnergy);
                share = juce::jmin (share, band->m_relativeEnergy.value_or (0.0));
                largest = juce::jmax (largest, band->m_relativeEnergy.value_or (0.0));
            }

            b.m_linearEnergy = shared;
            b.m_relativeEnergy = share;

            if (list[0]->m_levelDb.has_value() && list[1]->m_levelDb.has_value())
                b.m_levelDb = *list[0]->m_levelDb - *list[1]->m_levelDb;

            sharedShare += share;
            largestShare += largest;
            first.push_back (list[0]->m_levelDb.value_or (analysisSilenceFloorDb));
            second.push_back (list[1]->m_levelDb.value_or (analysisSilenceFloorDb));
            bands.push_back (b);
        }

        MBoxMeasurement m;
        m.m_measurementType = MBoxMeasurementType::BandOverlap;
        m.m_unit = MBoxMeasurementUnit::Ratio;
        m.m_channelScope = MBoxChannelScope::Mono;
        m.m_measurementStartSample = start;
        m.m_measurementEndSample = end;

        // Weighted Jaccard of the spectral distributions: 1 when they are the same, 0 when no
        // band holds energy of both
        if (bands.empty() || largestShare <= 0.0)
            m.m_quality = MBoxAnalysisQuality::InsufficientData;
        else
            m.m_value = juce::jlimit (0.0, 1.0, sharedShare / largestShare);

        measurements.push_back (m);

        // Pearson correlation of the band levels of the first two sources
        m.m_measurementType = MBoxMeasurementType::SpectralCorrelation;
        m.m_value.reset();
        m.m_quality = MBoxAnalysisQuality::InsufficientData;

        if (first.size() >= 3)
        {
            const auto n = (double) first.size();
            double ma = 0.0, mb = 0.0;

            for (size_t i = 0; i < first.size(); ++i)
            {
                ma += first[i] / n;
                mb += second[i] / n;
            }

            double ab = 0.0, aa = 0.0, bb = 0.0;

            for (size_t i = 0; i < first.size(); ++i)
            {
                ab += (first[i] - ma) * (second[i] - mb);
                aa += (first[i] - ma) * (first[i] - ma);
                bb += (second[i] - mb) * (second[i] - mb);
            }

            if (aa > 0.0 && bb > 0.0)
            {
                m.m_value = ab / std::sqrt (aa * bb);
                m.m_quality = MBoxAnalysisQuality::Valid;
            }
        }

        measurements.push_back (m);
    }
}

MBoxCrossTrackAnalysisResult makeCrossTrackResult (const MBoxCrossTrackAnalysisConfiguration& configuration,
                                                   const std::vector<const MBoxAnalysisResult*>& sources)
{
    MBoxCrossTrackAnalysisResult result;
    result.m_name = configuration.m_name;

    for (const auto* source : sources)
        result.m_sourceTapIds.push_back (source->m_tapId);

    if (sources.size() < 2)
    {
        result.m_quality = MBoxAnalysisQuality::InsufficientData;
        return result;
    }

    auto& summary = result.m_summary;
    summary.m_startSample = sources[0]->m_summary.m_startSample;
    summary.m_endSample = sources[0]->m_summary.m_endSample;
    summary.m_startTick = sources[0]->m_summary.m_startTick;
    summary.m_endTick = sources[0]->m_summary.m_endTick;

    // The common mix bands when every source measured them; otherwise the bands the sources'
    // profiles have in common
    const auto hasMixBands = [] (const std::vector<MBoxFrequencyBandMeasurement>& list)
    {
        return std::any_of (list.begin(), list.end(), [] (const auto& b) { return b.m_algorithmConfigurationId == analysisMixBandsAlgorithmId; });
    };

    const auto useMixBands = std::all_of (sources.begin(), sources.end(), [&] (const auto* source) { return hasMixBands (source->m_summary.m_frequencyBands); });
    std::deque<std::vector<MBoxFrequencyBandMeasurement>> filtered;   // stable addresses

    const auto bandsOf = [&] (const std::vector<MBoxFrequencyBandMeasurement>& list) -> const std::vector<MBoxFrequencyBandMeasurement>*
    {
        if (! useMixBands)
            return &list;

        auto& out = filtered.emplace_back();

        for (const auto& b : list)
            if (b.m_algorithmConfigurationId == analysisMixBandsAlgorithmId)
                out.push_back (b);

        return &out;
    };

    std::vector<const std::vector<MBoxFrequencyBandMeasurement>*> bands;

    for (const auto* source : sources)
        bands.push_back (bandsOf (source->m_summary.m_frequencyBands));

    crossTrackOf (bands, summary.m_measurements, summary.m_frequencyBands, summary.m_startSample, summary.m_endSample);

    // Frames at the same song positions (every tap is latency compensated, so they align)
    for (const auto& frame : sources[0]->m_frames)
    {
        std::vector<const std::vector<MBoxFrequencyBandMeasurement>*> frameBands { bandsOf (frame.m_frequencyBands) };

        for (size_t s = 1; s < sources.size(); ++s)
        {
            const auto& others = sources[s]->m_frames;
            const auto it = std::find_if (others.begin(), others.end(), [&] (const auto& f)
            {
                return f.m_aggregationMode == frame.m_aggregationMode && f.m_startSample == frame.m_startSample;
            });

            if (it == others.end())
                break;

            frameBands.push_back (bandsOf (it->m_frequencyBands));
        }

        if (frameBands.size() != sources.size())
            continue;

        MBoxAnalysisFrame out;
        out.m_startSample = frame.m_startSample;
        out.m_endSample = frame.m_endSample;
        out.m_startTick = frame.m_startTick;
        out.m_endTick = frame.m_endTick;
        out.m_aggregationMode = frame.m_aggregationMode;
        crossTrackOf (frameBands, out.m_measurements, out.m_frequencyBands, out.m_startSample, out.m_endSample);
        out.m_quality = out.m_frequencyBands.empty() ? MBoxAnalysisQuality::InsufficientData : MBoxAnalysisQuality::Valid;
        result.m_frames.push_back (std::move (out));
    }

    result.m_quality = summary.m_frequencyBands.empty() ? MBoxAnalysisQuality::InsufficientData : MBoxAnalysisQuality::Valid;

    for (const auto* source : sources)
        if (source->m_quality != MBoxAnalysisQuality::Valid && result.m_quality == MBoxAnalysisQuality::Valid)
            result.m_quality = source->m_quality;

    return result;
}
