#include "WavSync.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <cmath>

namespace
{
    // Onset detection: log energy of the pre-emphasised signal in short windows, compared with
    // the windows just before
    constexpr int hopSize = 64;            // ~1.5 ms at 44.1 kHz
    constexpr int windowSize = 256;        // ~5.8 ms
    constexpr int riseLag = 3;             // hops back to the "before" windows
    constexpr float minRiseDb = 5.0f;      // a smaller energy rise isn't an attack
    constexpr float maxRiseDb = 30.0f;     // caps one attack's weight
    constexpr float rangeDb = 40.0f;       // ignores windows this far below the loudest
    constexpr double minGapSeconds = 0.05; // between two attacks
    constexpr int envelopeHalfWidth = 16;  // the refinement's energy window, each side

    // Alignment
    constexpr double sigmaSeconds = 0.008;     // how close to a line counts as on it
    constexpr double onGridSeconds = 0.015;    // for TrackResult::m_onGrid
    constexpr double maxShiftSeconds = 0.25;   // also at most half a beat-unit
    constexpr double smallShiftBias = 0.15;    // the score falls by this much at the largest shift
    constexpr int minTransients = 4;
    constexpr double minOnGrid = 0.5;
    constexpr double extraFramesRead = 2048;   // before and after the window, for the noise floor

    float gridWeight (int beatInBar, int division, int divisionsPerBeatUnit)
    {
        if (division == 0)
            return beatInBar == 1 ? 1.0f : 0.8f;

        // An eighth (half a quarter-note beat) when the beat-unit has an even number of sixteenths
        return (divisionsPerBeatUnit % 2 == 0 && division == divisionsPerBeatUnit / 2) ? 0.5f : 0.3f;
    }

    // The largest grid score of a position: the nearby lines' weights, by distance
    double lineScore (const std::vector<WavSync::GridLine>& grid, double frame, double sigma)
    {
        const auto reach = 3.0 * sigma;
        auto it = std::lower_bound (grid.begin(), grid.end(), frame - reach,
                                    [] (const WavSync::GridLine& line, double f) { return line.m_frame < f; });
        double best = 0.0;

        for (; it != grid.end() && it->m_frame <= frame + reach; ++it)
        {
            const auto d = (frame - it->m_frame) / sigma;
            best = std::max (best, (double) it->m_weight * std::exp (-0.5 * d * d));
        }

        return best;
    }

    double distanceToGrid (const std::vector<WavSync::GridLine>& grid, double frame)
    {
        auto it = std::lower_bound (grid.begin(), grid.end(), frame,
                                    [] (const WavSync::GridLine& line, double f) { return line.m_frame < f; });
        double best = std::numeric_limits<double>::max();

        if (it != grid.end())
            best = it->m_frame - frame;

        if (it != grid.begin())
            best = std::min (best, frame - std::prev (it)->m_frame);

        return best;
    }
}

namespace WavSync
{
//==============================================================================
std::vector<Transient> detectTransients (const float* samples, int numSamples, double sampleRate)
{
    std::vector<Transient> result;

    if (samples == nullptr || numSamples < windowSize * 4)
        return result;

    // Pre-emphasis favours attacks over sustained low notes
    std::vector<double> energy ((size_t) numSamples + 1, 0.0);   // prefix sums of the emphasised signal's squares

    for (int i = 0; i < numSamples; ++i)
    {
        const auto y = (double) samples[i] - (i > 0 ? 0.97 * (double) samples[i - 1] : 0.0);
        energy[(size_t) i + 1] = energy[(size_t) i] + y * y;
    }

    auto meanEnergy = [&] (int from, int to)
    {
        from = juce::jlimit (0, numSamples, from);
        to = juce::jlimit (from, numSamples, to);
        return to > from ? (energy[(size_t) to] - energy[(size_t) from]) / (double) (to - from) : 0.0;
    };

    const auto numFrames = (numSamples - windowSize) / hopSize + 1;
    std::vector<float> levelDb ((size_t) numFrames);

    for (int k = 0; k < numFrames; ++k)
        levelDb[(size_t) k] = (float) (10.0 * std::log10 (meanEnergy (k * hopSize, k * hopSize + windowSize) + 1.0e-12));

    const auto floorDb = *std::max_element (levelDb.begin(), levelDb.end()) - rangeDb;

    // The rise of each window over the quietest of the windows just before it
    std::vector<float> rise ((size_t) numFrames, 0.0f);

    for (int k = riseLag + 2; k < numFrames; ++k)
    {
        const auto before = std::min ({ levelDb[(size_t) (k - riseLag)], levelDb[(size_t) (k - riseLag - 1)], levelDb[(size_t) (k - riseLag - 2)] });
        rise[(size_t) k] = levelDb[(size_t) k] > floorDb ? std::max (0.0f, levelDb[(size_t) k] - before) : 0.0f;
    }

    const auto peakReach = juce::jmax (1, (int) (0.02 * sampleRate) / hopSize);
    const auto minGap = minGapSeconds * sampleRate;

    for (int k = 0; k < numFrames; ++k)
    {
        const auto r = rise[(size_t) k];

        if (r < minRiseDb)
            continue;

        bool isPeak = true;

        for (int j = std::max (0, k - peakReach); j <= std::min (numFrames - 1, k + peakReach) && isPeak; ++j)
            isPeak = j > k ? rise[(size_t) j] <= r : (j == k || rise[(size_t) j] < r);   // the first of equal peaks

        if (! isPeak)
            continue;

        // Refine to the sample: the loudest point near the window, then back to where the energy
        // first rose a tenth of the way from the floor before it to that peak
        const auto from = std::max (envelopeHalfWidth, k * hopSize - hopSize * riseLag);
        const auto to = std::min (numSamples - envelopeHalfWidth, k * hopSize + windowSize + hopSize);

        if (to <= from)
            continue;

        auto local = [&] (int i) { return meanEnergy (i - envelopeHalfWidth, i + envelopeHalfWidth); };
        auto peakIndex = from;
        auto peak = 0.0;

        for (int i = from; i < to; ++i)
            if (const auto e = local (i); e > peak)
            {
                peak = e;
                peakIndex = i;
            }

        const auto noise = meanEnergy (from - windowSize * 2, from);
        const auto threshold = noise + 0.1 * (peak - noise);
        auto onset = peakIndex;

        while (onset > from - windowSize && onset > envelopeHalfWidth && local (onset - 1) > threshold)
            --onset;

        if (! result.empty() && (double) onset - result.back().m_frame < minGap)
        {
            if (r > result.back().m_strength)   // keep the stronger of two close attacks
                result.back() = { (double) onset, std::min (r, maxRiseDb) };

            continue;
        }

        result.push_back ({ (double) onset, std::min (r, maxRiseDb) });
    }

    return result;
}

//==============================================================================
std::vector<GridLine> makeGrid (const MBoxTimeline& timeline, std::int64_t fromTicks, std::int64_t toTicks)
{
    std::vector<GridLine> grid;

    timeline.forEachBeatUnit (fromTicks, toTicks, [&] (const MBoxTimeline::BeatUnit& beat)
    {
        const auto signature = timeline.getSignatureAtBar (beat.bar);
        const auto divisions = juce::jmax (1, signature.divisionsPerBeatUnit());

        for (int d = 0; d < divisions; ++d)
        {
            const auto ticks = (double) beat.ticks + (double) d * ticksPerDivision;
            grid.push_back ({ timeline.ticksToSeconds (ticks) * timeline.getSampleRate(), gridWeight (beat.beatInBar, d, divisions) });
        }
    });

    std::sort (grid.begin(), grid.end(), [] (const GridLine& a, const GridLine& b) { return a.m_frame < b.m_frame; });
    return grid;
}

//==============================================================================
std::optional<Estimate> estimateShift (const std::vector<Transient>& transients, const std::vector<GridLine>& grid,
                                       double maxShiftFrames, double sampleRate)
{
    if (transients.empty() || grid.empty() || maxShiftFrames <= 0.0)
        return std::nullopt;

    const auto sigma = sigmaSeconds * sampleRate;

    auto score = [&] (double shift)
    {
        double total = 0.0;

        for (const auto& t : transients)
            total += (double) t.m_strength * lineScore (grid, t.m_frame + shift, sigma);

        return total * (1.0 - smallShiftBias * std::abs (shift) / maxShiftFrames);
    };

    // Coarse, then to the frame around the best
    auto search = [&] (double from, double to, double step, double best)
    {
        auto bestScore = score (best);

        for (auto shift = from; shift <= to; shift += step)
            if (const auto s = score (shift); s > bestScore + 1.0e-9 || (std::abs (s - bestScore) <= 1.0e-9 && std::abs (shift) < std::abs (best)))
            {
                bestScore = s;
                best = shift;
            }

        return best;
    };

    auto best = search (-maxShiftFrames, maxShiftFrames, 8.0, 0.0);
    best = search (std::max (-maxShiftFrames, best - 16.0), std::min (maxShiftFrames, best + 16.0), 1.0, best);

    double onGrid = 0.0, totalStrength = 0.0;

    for (const auto& t : transients)
    {
        totalStrength += t.m_strength;

        if (distanceToGrid (grid, t.m_frame + best) <= onGridSeconds * sampleRate)
            onGrid += t.m_strength;
    }

    return Estimate { best, totalStrength > 0.0 ? onGrid / totalStrength : 0.0 };
}

//==============================================================================
juce::String deltaText (std::int64_t ticks, const Signature& signature)
{
    auto remaining = std::abs (ticks);
    const auto bars = remaining / signature.ticksPerBar();
    remaining %= signature.ticksPerBar();
    const auto beats = remaining / signature.ticksPerBeatUnit();
    remaining %= signature.ticksPerBeatUnit();
    const auto divisions = remaining / ticksPerDivision;
    remaining %= ticksPerDivision;

    return juce::String (ticks < 0 ? "-" : "+") + juce::String (bars) + " " + juce::String (beats) + " "
         + juce::String (divisions) + " " + juce::String (remaining);
}

//==============================================================================
std::vector<TrackResult> analyse (const Request& request, const std::atomic<bool>* cancel)
{
    const auto& timeline = request.m_timeline;
    const auto sampleRate = timeline.getSampleRate();
    const auto cursorTicks = timeline.barToTicks (request.m_cursor);
    const auto cursorSignature = timeline.getSignatureAtBar (request.m_cursor.m_bar);
    const auto reachTicks = (std::int64_t) cursorSignature.ticksPerBar() * request.m_barsEachWay;
    const auto fromTicks = std::max<std::int64_t> (0, cursorTicks - reachTicks);
    const auto toTicks = cursorTicks + reachTicks;
    const auto fromFrame = timeline.ticksToFrames (fromTicks);
    const auto toFrame = timeline.ticksToFrames (toTicks);

    const auto maxShiftFrames = std::min (maxShiftSeconds * sampleRate, 0.5 * timeline.getBeatUnitLengthInFrames (cursorTicks));
    // Room for the largest shift on both sides (a quarter note is longer than it at any tempo up to 240)
    const auto grid = makeGrid (timeline, std::max<std::int64_t> (0, fromTicks - 2 * ticksPerQuarterNote),
                                toTicks + 2 * ticksPerQuarterNote);

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();

    std::vector<TrackResult> results;

    for (const auto& track : request.m_tracks)
    {
        if (cancel != nullptr && cancel->load())
            break;

        TrackResult result;
        result.m_trackId = track.m_trackId;
        result.m_name = track.m_name;
        result.m_originalStart = track.m_start;

        const auto startFrame = timeline.barToFrames (track.m_start);
        const auto endFrame = startFrame + track.m_lengthInFrames;
        const auto regionFrom = std::max (fromFrame, startFrame);
        const auto regionTo = std::min (toFrame, endFrame);

        if (regionTo - regionFrom < (std::int64_t) (0.5 * sampleRate))
        {
            result.m_note = "No audio near the edit cursor";
            results.push_back (std::move (result));
            continue;
        }

        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (track.m_file));

        if (reader == nullptr)
        {
            result.m_note = "Can't read " + track.m_file.getFileName();
            results.push_back (std::move (result));
            continue;
        }

        // A little more than the window, for the noise floor before the first attack
        const auto readFrom = std::max (startFrame, regionFrom - (std::int64_t) extraFramesRead);
        const auto readTo = std::min (endFrame, regionTo + (std::int64_t) extraFramesRead);
        const auto numFrames = (int) (readTo - readFrom);

        juce::AudioBuffer<float> buffer ((int) juce::jmax (1u, reader->numChannels), numFrames);
        reader->read (&buffer, 0, numFrames, readFrom - startFrame, true, true);

        std::vector<float> mono ((size_t) numFrames, 0.0f);

        for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
            juce::FloatVectorOperations::add (mono.data(), buffer.getReadPointer (channel), numFrames);

        // Attacks inside the window, in song frames
        std::vector<Transient> transients;

        for (auto t : detectTransients (mono.data(), numFrames, sampleRate))
        {
            t.m_frame += (double) readFrom;

            if (t.m_frame >= (double) regionFrom && t.m_frame < (double) regionTo)
                transients.push_back (t);
        }

        result.m_numTransients = (int) transients.size();

        if (result.m_numTransients < minTransients)
        {
            result.m_note = "Too few transients";
            results.push_back (std::move (result));
            continue;
        }

        const auto estimate = estimateShift (transients, grid, maxShiftFrames, sampleRate);
        result.m_onGrid = estimate.has_value() ? estimate->m_onGrid : 0.0;

        if (! estimate.has_value() || estimate->m_onGrid < minOnGrid)
        {
            result.m_note = "Unclear: the transients don't follow the grid";
            results.push_back (std::move (result));
            continue;
        }

        // The new start, to the nearest tick
        const auto startTicks = timeline.barToTicks (track.m_start);
        auto newTicks = (std::int64_t) std::llround (timeline.framesToTicks (startFrame + (std::int64_t) std::llround (estimate->m_shiftFrames)));

        if (newTicks < 0)
        {
            newTicks = 0;
            result.m_note = "Limited by bar 1";
        }

        result.m_deltaTicks = newTicks - startTicks;
        result.m_deltaMs = (timeline.ticksToSeconds ((double) newTicks) - timeline.ticksToSeconds ((double) startTicks)) * 1000.0;
        result.m_newStart = timeline.ticksToBar (newTicks);
        results.push_back (std::move (result));
    }

    return results;
}
}
