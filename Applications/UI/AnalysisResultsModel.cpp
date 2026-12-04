#include "AnalysisResultsModel.h"
#include "AnalysisHelpers.h"

namespace
{
    // Signal order of the points of a track
    int pointOrder (MBoxAnalysisPoint point)
    {
        switch (point)
        {
            case MBoxAnalysisPoint::DIInput:           return 0;
            case MBoxAnalysisPoint::PostBankSlot:      return 1;
            case MBoxAnalysisPoint::WAVSource:         return 2;
            case MBoxAnalysisPoint::PostTrackInserts:  return 3;
            case MBoxAnalysisPoint::PostFader:         return 4;
            case MBoxAnalysisPoint::PostSubmixInserts: return 5;
            case MBoxAnalysisPoint::PostMasterInserts: return 6;
        }

        return 7;
    }

    juce::String shortPosition (const Bar& bar)
    {
        if (bar.m_beat == 1 && bar.m_division == 1 && bar.m_tick == 0)
            return juce::String (bar.m_bar);

        return juce::String (bar.m_bar) + "." + juce::String (bar.m_beat);
    }
}

//==============================================================================
AnalysisResultsModel::AnalysisResultsModel (Session& session, std::int64_t sessionId)
    : m_session (session), m_sessionId (sessionId)
{
    auto& core = m_session.getCore();
    m_info = core.getAnalysisSession (sessionId);

    if (! m_info.has_value())
        return;

    const auto* song = core.getSongInstance (m_info->m_playlistName, m_info->m_songName);

    if (song != nullptr)
        m_timeline = song->getTimeline();

    MBoxAnalysisResultFilter filter;
    filter.m_includeFrequencyBands = true;
    filter.m_includeSpectra = true;
    m_results = core.getAnalysisResults (sessionId, filter);
    m_crossTrack = core.getCrossTrackResults (sessionId);

    // The track order of the song (a removed track goes after the others)
    std::map<int, int> trackOrder;

    if (song != nullptr)
        for (size_t i = 0; i < song->getTracks().size(); ++i)
            trackOrder[song->getTracks()[i]->getId()] = (int) i;

    std::map<std::int64_t, juce::String> profileNames;

    for (const auto& profile : core.getAnalysisProfiles())
        profileNames[profile.m_profileId] = juce::String (profile.m_name);

    for (size_t i = 0; i < m_results.size(); ++i)
    {
        const auto& r = m_results[i];
        Source source;
        source.m_resultIndex = i;
        source.m_resultId = r.m_resultId;
        source.m_tapId = r.m_tapId;
        source.m_trackId = r.m_trackId;
        source.m_bus = r.m_bus;
        source.m_point = r.m_analysisPoint;
        source.m_type = r.m_sourceType;
        source.m_instrument = r.m_instrumentType;
        source.m_name = juce::String (r.m_sourceName);
        source.m_profileName = profileNames.count (r.m_profileId) > 0 ? profileNames[r.m_profileId] : juce::String();
        source.m_label = r.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts ? source.m_name
                                                                                     : source.m_name + " / " + AnalysisHelpers::pointName (r.m_analysisPoint);
        source.m_checked = r.m_analysisPoint == MBoxAnalysisPoint::PostTrackInserts || r.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts;
        m_sources.push_back (source);
    }

    std::stable_sort (m_sources.begin(), m_sources.end(), [&] (const Source& a, const Source& b)
    {
        const auto masterA = a.m_type == MBoxAnalysisSourceType::Master, masterB = b.m_type == MBoxAnalysisSourceType::Master;

        if (masterA != masterB)
            return masterB;

        if (masterA)
            return a.m_bus < b.m_bus;

        const auto orderA = trackOrder.count (a.m_trackId) > 0 ? trackOrder[a.m_trackId] : 10000 + a.m_trackId;
        const auto orderB = trackOrder.count (b.m_trackId) > 0 ? trackOrder[b.m_trackId] : 10000 + b.m_trackId;

        if (orderA != orderB)
            return orderA < orderB;

        if (a.m_point != b.m_point)
            return pointOrder (a.m_point) < pointOrder (b.m_point);

        return a.m_bus < b.m_bus;
    });

    // The sources checked at first get the first (most distinct) colours, the others the next
    int colour = 0;

    for (auto& source : m_sources)
        if (source.m_checked)
            source.m_colour = AnalysisHelpers::sourceColour (colour++);

    for (auto& source : m_sources)
        if (! source.m_checked)
            source.m_colour = AnalysisHelpers::sourceColour (colour++);
}

//==============================================================================
juce::String AnalysisResultsModel::getTitle() const
{
    if (! m_info.has_value())
        return "No such analysis";

    const auto range = m_timeline.has_value() ? "bars " + shortPosition (m_timeline->ticksToBar (m_info->m_startTick)) + " to "
                                                    + shortPosition (m_timeline->ticksToBar (m_info->m_endTick))
                                              : juce::String();

    return juce::String (m_info->m_songName) + "   " + AnalysisHelpers::dateText (m_info->m_createdAt) + "   " + range;
}

juce::String AnalysisResultsModel::getBanner() const
{
    if (! m_info.has_value())
        return {};

    if (m_info->m_state != MBoxAnalysisState::Completed)
        return "This analysis didn't complete" + (m_info->m_errorMessage.empty() ? juce::String() : ": " + juce::String (m_info->m_errorMessage));

    switch (m_info->m_quality)
    {
        case MBoxAnalysisQuality::Incomplete:
            return "Stopped early: the results end where the analysis was stopped, and the last frame is partial.";
        case MBoxAnalysisQuality::Discontinuous:
            return juce::String ((juce::int64) m_info->m_droppedSampleCount) + " samples were dropped (the computer was too busy): "
                   "the marked frames have gaps.";
        case MBoxAnalysisQuality::Valid:
            return {};
        case MBoxAnalysisQuality::InsufficientData:
        case MBoxAnalysisQuality::NotApplicable:
        case MBoxAnalysisQuality::Invalid:
            break;
    }

    return AnalysisHelpers::qualityName (m_info->m_quality);
}

std::vector<size_t> AnalysisResultsModel::getCheckedSources() const
{
    std::vector<size_t> checked;

    for (size_t i = 0; i < m_sources.size(); ++i)
        if (m_sources[i].m_checked)
            checked.push_back (i);

    return checked;
}

Bar AnalysisResultsModel::barAtSample (std::int64_t sample) const
{
    return m_timeline.has_value() ? m_timeline->ticksToBar ((std::int64_t) std::llround (m_timeline->framesToTicks (sample))) : Bar {};
}

//==============================================================================
AnalysisResultsModel::Series AnalysisResultsModel::loadSeries (std::int64_t resultId, MBoxAnalysisAggregationMode mode, MBoxMeasurementType type)
{
    Series series;
    MBoxAnalysisFrameQuery query;
    query.m_aggregationMode = mode;
    query.m_measurementTypes = { type };
    query.m_includeFrequencyBands = false;
    query.m_limit = 500;
    int total = 0;
    bool unitSet = false;

    do
    {
        const auto frames = m_session.getCore().getAnalysisFrames (resultId, query, &total);

        for (const auto& frame : frames)
        {
            Point point;
            point.m_start = frame.m_startSample;
            point.m_end = frame.m_endSample;
            point.m_quality = frame.m_quality;
            point.m_bank = frame.m_bank;
            point.m_slot = frame.m_slot;

            for (const auto& m : frame.m_measurements)
            {
                if (m.m_measurementType != type || ! preferredScope (m.m_channelScope))
                    continue;

                if (! unitSet)
                {
                    series.m_unit = m.m_unit;
                    unitSet = true;
                }

                if (m.m_value.has_value())
                    point.m_value = *m.m_value;
                else if (m.m_integerValue.has_value())
                    point.m_value = (double) *m.m_integerValue;

                break;
            }

            series.m_points.push_back (point);
        }

        query.m_offset += (int) frames.size();

        if (frames.empty())
            break;
    }
    while (query.m_offset < total);

    return series;
}

const AnalysisResultsModel::Series& AnalysisResultsModel::getSeries (size_t source, MBoxAnalysisAggregationMode mode, MBoxMeasurementType type)
{
    const auto resultId = m_sources[source].m_resultId;
    const auto key = std::make_tuple (resultId, (int) mode, (int) type);

    if (auto it = m_series.find (key); it != m_series.end())
        return it->second;

    return m_series[key] = loadSeries (resultId, mode, type);
}

std::set<MBoxMeasurementType> AnalysisResultsModel::getMeasurementTypes (size_t source) const
{
    std::set<MBoxMeasurementType> types;

    for (const auto& m : getResult (m_sources[source]).m_summary.m_measurements)
        if (preferredScope (m.m_channelScope) && m.m_measurementType != MBoxMeasurementType::Discontinuities)
            types.insert (m.m_measurementType);

    return types;
}

const MBoxMeasurement* AnalysisResultsModel::getSummaryMeasurement (size_t source, MBoxMeasurementType type) const
{
    for (const auto& m : getResult (m_sources[source]).m_summary.m_measurements)
        if (m.m_measurementType == type && preferredScope (m.m_channelScope))
            return &m;

    return nullptr;
}

namespace
{
    std::vector<MBoxFrequencyBandMeasurement> pickBands (const std::vector<MBoxFrequencyBandMeasurement>& all, bool preferMixBands)
    {
        const auto hasMix = std::any_of (all.begin(), all.end(), [] (const auto& b) { return b.m_algorithmConfigurationId == analysisMixBandsAlgorithmId; });
        const auto mix = preferMixBands && hasMix;
        std::vector<MBoxFrequencyBandMeasurement> bands;

        for (const auto& b : all)
            if ((b.m_algorithmConfigurationId == analysisMixBandsAlgorithmId) == mix
                && (b.m_channelScope == MBoxChannelScope::Mono || b.m_channelScope == MBoxChannelScope::StereoPair))
                bands.push_back (b);

        std::sort (bands.begin(), bands.end(), [] (const auto& a, const auto& b) { return a.m_minFrequency < b.m_minFrequency; });
        return bands;
    }
}

std::vector<MBoxFrequencyBandMeasurement> AnalysisResultsModel::getSummaryBands (size_t source, bool preferMixBands) const
{
    return pickBands (getResult (m_sources[source]).m_summary.m_frequencyBands, preferMixBands);
}

std::vector<MBoxFrequencyBandMeasurement> AnalysisResultsModel::getFrameBands (size_t source, MBoxAnalysisAggregationMode mode, std::int64_t frameStart)
{
    const auto resultId = m_sources[source].m_resultId;
    const auto key = std::make_tuple (resultId, (int) mode, frameStart);

    if (auto it = m_frameBands.find (key); it == m_frameBands.end())
    {
        MBoxAnalysisFrameQuery query;
        query.m_aggregationMode = mode;
        query.m_measurementTypes = { MBoxMeasurementType::Rms };
        query.m_fromSample = frameStart;
        query.m_toSample = frameStart + 1;
        query.m_limit = 4;
        const auto frames = m_session.getCore().getAnalysisFrames (resultId, query);

        std::vector<MBoxFrequencyBandMeasurement> bands;

        for (const auto& frame : frames)
            if (frame.m_startSample <= frameStart && frame.m_endSample > frameStart)
                bands = frame.m_frequencyBands;

        m_frameBands[key] = std::move (bands);
    }

    return pickBands (m_frameBands[key], true);
}

const MBoxSpectrumMeasurement* AnalysisResultsModel::getSummarySpectrum (size_t source) const
{
    const auto& spectra = getResult (m_sources[source]).m_summary.m_spectra;
    const MBoxSpectrumMeasurement* best = nullptr;

    // The profile's own FFT (the one added for the mix bands only if there's no other); its
    // stereo-pair or mono spectrum
    for (const auto& s : spectra)
    {
        if (s.m_bins.empty() || ! preferredScope (s.m_channelScope))
            continue;

        if (best == nullptr || (best->m_algorithmConfigurationId == analysisMixBandsFftAlgorithmId
                                && s.m_algorithmConfigurationId != analysisMixBandsFftAlgorithmId))
            best = &s;
    }

    return best;
}

//==============================================================================
const MBoxCrossTrackAnalysisResult* AnalysisResultsModel::findCrossTrack (size_t a, size_t b) const
{
    const auto tapA = m_sources[a].m_tapId, tapB = m_sources[b].m_tapId;

    for (const auto& x : m_crossTrack)
    {
        if (x.m_sourceTapIds.size() != 2)
            continue;

        if ((x.m_sourceTapIds[0] == tapA && x.m_sourceTapIds[1] == tapB) || (x.m_sourceTapIds[0] == tapB && x.m_sourceTapIds[1] == tapA))
            return &x;
    }

    return nullptr;
}

const AnalysisResultsModel::Series& AnalysisResultsModel::getCrossTrackSeries (const MBoxCrossTrackAnalysisResult& result,
                                                                              MBoxAnalysisAggregationMode mode)
{
    const auto key = std::make_tuple (result.m_resultId, (int) mode, (int) MBoxMeasurementType::BandOverlap);

    if (auto it = m_series.find (key); it != m_series.end())
        return it->second;

    return m_series[key] = loadSeries (result.m_resultId, mode, MBoxMeasurementType::BandOverlap);
}
