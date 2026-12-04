#pragma once

#include "MBoxAnalysisAlgorithms.h"
#include "MBoxAnalysisCapture.h"
#include "../Model/MBoxTimeline.h"

#include <optional>

//==============================================================================
// The independent DSP state of one tap for one session (spec §7.9): its own algorithm
// instances (two taps sharing a profile share nothing at runtime), its accumulator, counters.
// Worker thread while the session runs; the message thread reads it once the worker is done.
//==============================================================================
class MBoxAnalysisContext
{
public:
    MBoxAnalysisContext (MBoxAnalysisTap& tap, const MBoxAnalysisProfile& profile, double sampleRate,
                         std::int64_t startTick, std::int64_t endTick,
                         std::vector<MBoxAnalysisResultAccumulator::Layout> layouts,
                         const MBoxAnalysisAggregationConfiguration& summaryStorage);

    // Worker: processes up to maxBlocks captured blocks; returns how many it did
    int processAvailable (int maxBlocks);
    // Worker: reports what the algorithms hold, once the buffer is drained
    void finalize();

    MBoxAnalysisTap& getTap() noexcept  { return m_tap; }
    const MBoxAnalysisProfile& getProfile() const noexcept  { return m_profile; }
    std::uint64_t getProcessedSamples() const noexcept  { return m_processed.load (std::memory_order_relaxed); }

    // After the worker finished: the capture ended early at song frame end (see
    // MBoxAnalysisResultAccumulator::truncate)
    void truncate (std::int64_t end, double endTick)  { m_accumulator.truncate (end, endTick); }

    // After finalize(): the tap's result (ids filled in by the session)
    MBoxAnalysisResult makeResult() const;

private:
    MBoxAnalysisTap& m_tap;
    MBoxAnalysisProfile m_profile;
    std::vector<std::unique_ptr<MBoxAnalysisAlgorithm>> m_algorithms;
    MBoxAnalysisResultAccumulator m_accumulator;
    std::vector<std::vector<float>> m_scratch;
    std::vector<float*> m_scratchPointers;
    std::int64_t m_expectedNext { -1 };
    std::atomic<std::uint64_t> m_processed { 0 };
    std::uint64_t m_discontinuities { 0 };
    bool m_finalized { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalysisContext)
};

//==============================================================================
// The analysis worker (spec §7.10): one thread that consumes every context fairly (a few blocks
// each in turn), never waits on the audio thread, and polls every 5 ms when there's nothing to
// do (signalling it from the audio thread could take a lock). Once drain is requested (after
// the audio thread published the end of capture), it empties the buffers, finalizes every
// context and stops.
//==============================================================================
class MBoxAnalysisWorker final : private juce::Thread
{
public:
    MBoxAnalysisWorker();
    ~MBoxAnalysisWorker() override;

    // Message thread
    void start (std::vector<MBoxAnalysisContext*> contexts);
    void requestDrain() noexcept   { m_drainRequested = true; }
    void requestCancellation();    // stops and joins: nothing is finalized
    bool isFinished() const noexcept  { return m_finished.load(); }

private:
    void run() override;

    std::vector<MBoxAnalysisContext*> m_contexts;
    std::atomic<bool> m_drainRequested { false }, m_finished { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalysisWorker)
};

//==============================================================================
// One execution of an analysis configuration (spec §7.11): the snapshot it was started with,
// its taps (with their buffers), contexts, worker and capture plan. Built and owned on the
// message thread by MBoxAnalyzer; the capture plan points into it, so it lives until the
// renderer has released the plan.
//==============================================================================
struct MBoxAnalysisSession
{
    MBoxAnalysisSessionInfo m_info;
    MBoxAnalysisConfiguration m_configuration;   // the snapshot used
    std::vector<std::unique_ptr<MBoxAnalysisTap>> m_taps;
    std::vector<std::int64_t> m_sessionTapIds;   // parallel to m_taps
    std::vector<std::string> m_sourceNames;      // parallel to m_taps
    std::vector<std::unique_ptr<MBoxAnalysisContext>> m_contexts;   // parallel to m_taps
    MBoxAnalysisCapturePlan m_plan;
    MBoxAnalysisWorker m_worker;
    std::uint64_t m_expectedSamples { 0 };   // every tap's range, summed
    std::optional<MBoxTimeline> m_timeline;   // the song's, for frames <-> ticks
    juce::uint32 m_startedMs { 0 };
    bool m_drainRequested { false };
};

// Cross-track results (spec §11), from the tap results of a session: frequency-band overlap and
// the correlation of band levels between the sources, per frame and over the whole range. The
// sources' bands are matched by frequency range; a band only one source measures is skipped.
// bandOverlap is the weighted Jaccard index of the sources' shares of energy per band (sum of
// the smallest shares over sum of the largest): 1 for the same spectral balance, 0 for none in
// common. spectralCorrelation is the Pearson correlation of the first two sources' band levels.
// Per band: linearEnergy is the energy the sources share (the smallest), relativeEnergy the
// smallest share of the total, levelDb the level of the first source minus the second.
MBoxCrossTrackAnalysisResult makeCrossTrackResult (const MBoxCrossTrackAnalysisConfiguration& configuration,
                                                   const std::vector<const MBoxAnalysisResult*>& sources);
