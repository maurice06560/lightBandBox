#include "MBoxTestUtilities.h"

#include "../Applications/UI/WavSync.h"

namespace
{
    constexpr double sampleRate = 44100.0;
    constexpr double beatFrames = sampleRate * 0.5;   // 120 BPM

    MBoxTimeline makeTimeline()
    {
        return MBoxTimeline ({ { Bar { 1, 1, 1, 0 }, 120 } }, { { Bar { 1, 1, 1, 0 }, Signature { 4, 4 } } });
    }

    // Drum-like hits (decaying noise) on every beat and on the "and" of beats 2 and 4, over a
    // quiet noise floor, displaced by offsetMs (positive: late). In the file's own frames: the
    // file is meant to start at song frame startFrame.
    std::function<std::pair<float, float> (std::int64_t)> makeHits (double offsetMs, std::int64_t startFrame)
    {
        return [offsetMs, startFrame] (std::int64_t frame)
        {
            const auto songFrame = (double) (frame + startFrame) - offsetMs * 0.001 * sampleRate;
            const auto eighth = beatFrames * 0.5;
            const auto index = (std::int64_t) std::floor (songFrame / eighth);
            const auto sinceHit = songFrame - (double) index * eighth;
            const auto isHit = index % 2 == 0 || index % 8 == 3 || index % 8 == 7;

            juce::Random random (frame * 7919 + 13);
            const auto noise = random.nextFloat() * 2.0f - 1.0f;
            auto value = 0.002f * noise;

            if (isHit && sinceHit >= 0.0)
                value += (float) (0.8 * std::exp (-sinceHit / (0.03 * sampleRate))) * noise;

            return std::pair<float, float> { value, value };
        };
    }
}

//==============================================================================
// WAV sync (Applications/UI/WavSync): transient detection, the grid, the shift estimate and the
// whole analysis on WAV files
//==============================================================================
class UIWavSyncTests final : public juce::UnitTest
{
public:
    UIWavSyncTests() : juce::UnitTest ("UIWavSync", "MBox") {}

    void runTest() override
    {
        beginTest ("Deltas read as bars, beats, divisions and ticks");
        {
            expectEquals (WavSync::deltaText (-5, { 4, 4 }), juce::String ("-0 0 0 5"));
            expectEquals (WavSync::deltaText (4 * 960 + 960 + 240 + 7, { 4, 4 }), juce::String ("+1 1 1 7"));
            expectEquals (WavSync::deltaText (0, { 4, 4 }), juce::String ("+0 0 0 0"));
        }

        beginTest ("The grid has every sixteenth, downbeats weighing most");
        {
            const auto grid = WavSync::makeGrid (makeTimeline(), 0, 4 * 960);
            expectEquals ((int) grid.size(), 16);
            expectWithinAbsoluteError (grid[4].m_frame, beatFrames, 0.5);
            expect (grid[0].m_weight > grid[4].m_weight && grid[4].m_weight > grid[2].m_weight && grid[2].m_weight > grid[1].m_weight);
        }

        beginTest ("Transients are found at their attacks");
        {
            const auto numFrames = (int) (beatFrames * 8);
            std::vector<float> mono ((size_t) numFrames);
            const auto generator = makeHits (0.0, 0);

            for (int i = 0; i < numFrames; ++i)
                mono[(size_t) i] = generator (i).first;

            const auto transients = WavSync::detectTransients (mono.data(), numFrames, sampleRate);
            expectEquals ((int) transients.size(), 8 + 4 - 1);   // the first downbeat has no "before"

            for (const auto& t : transients)
            {
                const auto eighth = beatFrames * 0.5;
                const auto nearest = std::round (t.m_frame / eighth) * eighth;
                expectWithinAbsoluteError (t.m_frame, nearest, 0.002 * sampleRate);
            }
        }

        MBoxTest::TemporaryDirectory temp;
        const auto timeline = makeTimeline();
        const auto length = (std::int64_t) (beatFrames * 4 * 10);   // 10 bars

        auto makeTrack = [&] (int id, const juce::String& name, const Bar& start, double offsetMs, bool silent = false)
        {
            const auto file = temp.m_directory.getChildFile (name + ".wav");
            const auto startFrame = timeline.barToFrames (start);
            const auto hits = makeHits (offsetMs, startFrame);
            expect (MBoxTest::writeWav (file, length, [&] (std::int64_t f) { return silent ? std::pair<float, float> {} : hits (f); }).wasOk());
            return WavSync::Input { id, name, file, start, length };
        };

        WavSync::Request request;
        request.m_timeline = timeline;
        request.m_cursor = { 5, 1, 1, 0 };
        request.m_tracks = { makeTrack (1, "late", { 2, 1, 1, 0 }, 12.0),
                             makeTrack (2, "aligned", { 1, 1, 1, 0 }, 0.0),
                             makeTrack (3, "early", { 2, 1, 1, 0 }, -20.0),
                             makeTrack (4, "silent", { 1, 1, 1, 0 }, 0.0, true),
                             makeTrack (5, "far", { 20, 1, 1, 0 }, 0.0) };

        const auto results = WavSync::analyse (request);
        expectEquals ((int) results.size(), 5);

        auto msPerTick = timeline.ticksToSeconds (1.0) * 1000.0;

        beginTest ("A late WAV moves left, an early one right, by the offset");
        {
            expect (results[0].shouldMove(), results[0].m_note);
            expectWithinAbsoluteError (results[0].m_deltaMs, -12.0, 1.5);
            expect (results[0].m_onGrid > 0.9);
            expect (results[0].m_numTransients >= 20);

            expect (results[2].shouldMove());
            expectWithinAbsoluteError (results[2].m_deltaMs, 20.0, 1.5);
            expectEquals (results[2].m_newStart->m_bar, 2);
            expectWithinAbsoluteError ((double) results[2].m_deltaTicks * msPerTick, results[2].m_deltaMs, 0.01);
        }

        beginTest ("An aligned WAV stays");
        {
            expect (results[1].m_newStart.has_value());
            expect (std::abs (results[1].m_deltaMs) < 1.5, juce::String (results[1].m_deltaMs));
        }

        beginTest ("No suggestion without transients or audio near the cursor");
        {
            expect (! results[3].m_newStart.has_value());
            expectEquals (results[3].m_note, juce::String ("Too few transients"));
            expect (! results[4].m_newStart.has_value());
            expectEquals (results[4].m_note, juce::String ("No audio near the edit cursor"));
        }

        beginTest ("A late WAV at bar 1 can't start before it");
        {
            WavSync::Request atStart;
            atStart.m_timeline = timeline;
            atStart.m_cursor = { 2, 1, 1, 0 };
            atStart.m_tracks = { makeTrack (1, "starts-early", { 1, 1, 1, 30 }, 30.0) };   // 30 ticks + 30 ms late
            const auto r = WavSync::analyse (atStart);
            expect (r[0].m_newStart.has_value());
            expect (*r[0].m_newStart == (Bar { 1, 1, 1, 0 }));
            expectEquals (r[0].m_note, juce::String ("Limited by bar 1"));
        }
    }
};

static UIWavSyncTests uiWavSyncTests;
