#pragma once

#include <Model/MBoxTimeline.h>
#include <Model/MBoxTypes.h>

#include <juce_core/juce_core.h>

#include <atomic>
#include <optional>
#include <vector>

//==============================================================================
// WAV sync: how far each WAV of a song should move so that its transients fall on the song's
// grid (the metronome's bars, beats and sixteenths).
//
// The analysis looks at a window around the edit cursor (2 bars each way, less where a WAV has
// no audio), finds each WAV's transients (attacks) and searches the shift, within half a
// beat-unit, that puts them on the grid best: downbeats weigh most, then beats, eighths and
// sixteenths, and among near-equal shifts the smaller one wins. So a WAV that is off by a
// whole beat or more cannot be corrected.
//
// analyse() reads the files and runs on a worker thread: it only uses the Request, never the model.
//==============================================================================
namespace WavSync
{
    // One WAV to analyse, copied from the model on the message thread
    struct Input
    {
        int m_trackId { 0 };
        juce::String m_name;
        juce::File m_file;
        Bar m_start;
        std::int64_t m_lengthInFrames { 0 };
    };

    struct Request
    {
        MBoxTimeline m_timeline;
        Bar m_cursor;
        int m_barsEachWay { 2 };
        std::vector<Input> m_tracks;
    };

    struct TrackResult
    {
        int m_trackId { 0 };
        juce::String m_name;
        Bar m_originalStart;
        int m_numTransients { 0 };
        // The share (0 to 1, weighted by strength) of the transients on a grid line after the move
        double m_onGrid { 0.0 };
        // Where the WAV should start, and how far that is (in ticks and ms; negative: earlier,
        // to the left). Set when the analysis found something reliable.
        std::optional<Bar> m_newStart;
        std::int64_t m_deltaTicks { 0 };
        double m_deltaMs { 0.0 };
        // Why there is no suggestion (no audio near the cursor, too few transients, unclear), or a
        // note on the suggestion (limited by bar 1)
        juce::String m_note;

        bool shouldMove() const noexcept  { return m_newStart.has_value() && *m_newStart != m_originalStart; }
    };

    // Reads and analyses every track. Returns early (with what it has) when cancel becomes true.
    std::vector<TrackResult> analyse (const Request& request, const std::atomic<bool>* cancel = nullptr);

    //==========================================================================
    // The steps, exposed for the tests

    struct Transient
    {
        double m_frame { 0.0 };     // where the attack starts, in the buffer's frames
        float m_strength { 0.0f };  // its energy rise, in dB
    };

    // Finds the attacks in a mono signal
    std::vector<Transient> detectTransients (const float* samples, int numSamples, double sampleRate);

    struct GridLine
    {
        double m_frame { 0.0 };   // song frames
        float m_weight { 1.0f };  // 1 on downbeats, then less for beats, eighths, sixteenths
    };

    // The grid lines (every sixteenth) between two tick positions, in song frames
    std::vector<GridLine> makeGrid (const MBoxTimeline& timeline, std::int64_t fromTicks, std::int64_t toTicks);

    struct Estimate
    {
        double m_shiftFrames { 0.0 };  // to add to the transients (and so to the WAV's start)
        double m_onGrid { 0.0 };       // as TrackResult::m_onGrid
    };

    // The shift (within +/- maxShiftFrames) that puts the transients (in song frames) on the grid
    // best; nullopt without transients
    std::optional<Estimate> estimateShift (const std::vector<Transient>& transients, const std::vector<GridLine>& grid,
                                           double maxShiftFrames, double sampleRate);

    // A tick distance as a signed position delta in the signature: "-0 0 0 5", "+0 1 2 30"
    // (bars, beat-units, divisions, ticks)
    juce::String deltaText (std::int64_t ticks, const Signature& signature);
}
