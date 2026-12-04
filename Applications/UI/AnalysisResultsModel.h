#pragma once

#include "Session.h"

#include <map>
#include <set>

/** The results of one analysis session, as the results window shows them (Docs/AnalysisUIPlan.md §3).
    Message thread only; it reads the analysis database through the library.

    Loads the session, its tap results (summaries with bands and full spectra) and its masking
    results at once; frame series (one measurement of one source at one resolution) and a
    frame's bands are read when first asked for, then cached.

    Sources are ordered like the song's tracks, each track's points in signal order (input,
    slot, WAV, inserts), the masters last; each has a fixed colour. "Checked" sources are those
    the graphs draw: by default each track after its inserts, and the masters.
*/
class AnalysisResultsModel
{
public:
    AnalysisResultsModel (Session& session, std::int64_t sessionId);

    struct Source
    {
        size_t m_resultIndex { 0 };
        std::int64_t m_resultId { 0 }, m_tapId { 0 };
        int m_trackId { 0 }, m_bus { 1 };
        MBoxAnalysisPoint m_point { MBoxAnalysisPoint::DIInput };
        MBoxAnalysisSourceType m_type { MBoxAnalysisSourceType::PhysicalTrack };
        juce::String m_name;       // the track (or "Master 1")
        juce::String m_label;      // "Kick / Inserts"
        juce::String m_profileName;
        MBoxInstrumentType m_instrument { MBoxInstrumentType::Unknown };
        juce::Colour m_colour;
        bool m_checked { false };
    };

    bool isValid() const noexcept  { return m_info.has_value(); }
    std::int64_t getSessionId() const noexcept  { return m_sessionId; }
    const MBoxAnalysisSessionInfo& getInfo() const  { return *m_info; }
    // "Kick Song, 3 Dec 14:32, bars 17 to 49"
    juce::String getTitle() const;
    // A warning about the session as a whole (stopped early, dropouts), or empty
    juce::String getBanner() const;

    std::vector<Source>& getSources() noexcept  { return m_sources; }
    const std::vector<Source>& getSources() const noexcept  { return m_sources; }
    const MBoxAnalysisResult& getResult (const Source& source) const  { return m_results[source.m_resultIndex]; }
    std::vector<size_t> getCheckedSources() const;

    // Song positions: the timeline of the session's song, as it is now
    const MBoxTimeline* getTimeline() const noexcept  { return m_timeline.has_value() ? &*m_timeline : nullptr; }
    Bar barAtSample (std::int64_t sample) const;

    //==========================================================================
    // Frame series: one measurement of one source at one resolution
    struct Point
    {
        std::int64_t m_start { 0 }, m_end { 0 };
        std::optional<double> m_value;
        MBoxAnalysisQuality m_quality { MBoxAnalysisQuality::Valid };
        int m_bank { 0 }, m_slot { 0 };
    };

    struct Series
    {
        MBoxMeasurementUnit m_unit { MBoxMeasurementUnit::Db };
        std::vector<Point> m_points;
    };

    const Series& getSeries (size_t source, MBoxAnalysisAggregationMode mode, MBoxMeasurementType type);
    // The measurements a source has (in its summary), for the measurement picker
    std::set<MBoxMeasurementType> getMeasurementTypes (size_t source) const;
    // The summary value of a measurement (mono or stereo-pair scope), or nullptr
    const MBoxMeasurement* getSummaryMeasurement (size_t source, MBoxMeasurementType type) const;

    // A source's bands in the frame starting at a sample: the common mix bands when it has them,
    // else its profile's
    std::vector<MBoxFrequencyBandMeasurement> getFrameBands (size_t source, MBoxAnalysisAggregationMode mode, std::int64_t frameStart);
    // A source's summary bands, the same way
    std::vector<MBoxFrequencyBandMeasurement> getSummaryBands (size_t source, bool preferMixBands) const;
    // A source's whole-range spectrum (its profile's FFT), or nullptr
    const MBoxSpectrumMeasurement* getSummarySpectrum (size_t source) const;

    //==========================================================================
    // Masking: the pairs of sources compared (by source index), and their results
    const std::vector<MBoxCrossTrackAnalysisResult>& getCrossTrack() const noexcept  { return m_crossTrack; }
    // The masking result of two sources (either order), or nullptr
    const MBoxCrossTrackAnalysisResult* findCrossTrack (size_t a, size_t b) const;
    // Band overlap per frame of a masking result, at a resolution
    const Series& getCrossTrackSeries (const MBoxCrossTrackAnalysisResult& result, MBoxAnalysisAggregationMode mode);

private:
    static bool preferredScope (MBoxChannelScope scope)  { return scope == MBoxChannelScope::Mono || scope == MBoxChannelScope::StereoPair; }
    Series loadSeries (std::int64_t resultId, MBoxAnalysisAggregationMode mode, MBoxMeasurementType type);

    Session& m_session;
    std::int64_t m_sessionId;
    std::optional<MBoxAnalysisSessionInfo> m_info;
    std::optional<MBoxTimeline> m_timeline;
    std::vector<MBoxAnalysisResult> m_results;
    std::vector<MBoxCrossTrackAnalysisResult> m_crossTrack;
    std::vector<Source> m_sources;

    std::map<std::tuple<std::int64_t, int, int>, Series> m_series;   // (result, mode, type)
    std::map<std::tuple<std::int64_t, int, std::int64_t>, std::vector<MBoxFrequencyBandMeasurement>> m_frameBands;   // (result, mode, start)
};
