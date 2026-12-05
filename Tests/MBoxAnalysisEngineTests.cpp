#include "MBoxTestUtilities.h"
#include "MBoxCoreAudio.h"
#include "Analysis/MBoxAnalysisCapture.h"
#include "Analysis/MBoxAnalysisJson.h"
#include "Persistence/MBoxSqlite.h"

//==============================================================================
// The analysis engine: capture buffers and taps (spec §21.2), the renderer's analysis playback
// (§21.3), and whole sessions through MBoxCoreAudio with the null device
//==============================================================================
class MBoxAnalysisEngineTests final : public juce::UnitTest
{
public:
    MBoxAnalysisEngineTests() : juce::UnitTest ("MBoxAnalysisEngine", "MBox") {}

    void runTest() override
    {
        testCaptureBuffer();
        testRendererCapture();
        testSessions();
        testMusicalAndCrossTrack();
        testInstruments();
        testCaptureOverhead();
        testDisabledAnalysis();
    }

private:
    //==========================================================================
    void testCaptureBuffer()
    {
        beginTest ("The capture buffer keeps samples in order across wrap-around");
        {
            MBoxCaptureBuffer buffer;
            buffer.prepare (2, 1024);
            std::vector<float> left (100), right (100), outLeft (256), outRight (256);
            const float* in[] = { left.data(), right.data() };
            float* out[] = { outLeft.data(), outRight.data() };
            float next = 0.0f, expected = 0.0f;

            for (int round = 0; round < 40; ++round)
            {
                for (int i = 0; i < 100; ++i)
                {
                    left[(size_t) i] = next;
                    right[(size_t) i] = -next;
                    next += 1.0f;
                }

                MBoxCaptureBlock block;
                block.m_songSample = round * 100;
                expect (buffer.tryPush (in, 0, 100, block));

                MBoxCaptureBlock popped;
                expect (buffer.tryPop (popped, out));
                expectEquals (popped.m_numFrames, 100);
                expectEquals ((int) popped.m_songSample, round * 100);

                for (int i = 0; i < 100; ++i)
                {
                    expectEquals (outLeft[(size_t) i], expected);
                    expectEquals (outRight[(size_t) i], -expected);
                    expected += 1.0f;
                }
            }

            MBoxCaptureBlock nothing;
            expect (! buffer.tryPop (nothing, out));
        }

        beginTest ("A full buffer drops whole blocks, counts them, and marks the next one discontinuous");
        {
            MBoxCaptureBuffer buffer;
            buffer.prepare (1, 1024);
            std::vector<float> samples (200, 0.5f), output (256);
            const float* in[] = { samples.data() };
            float* out[] = { output.data() };
            int pushed = 0;

            while (buffer.tryPush (in, 0, 200, {}))
                ++pushed;

            expectEquals (pushed, 5);   // 1000 of 1024 frames
            expectEquals ((int) buffer.getDroppedBlocks(), 1);
            expectEquals ((int) buffer.getDroppedSamples(), 200);

            MBoxCaptureBlock block;

            for (int i = 0; i < pushed; ++i)
            {
                expect (buffer.tryPop (block, out));
                expect (! block.m_discontinuity);   // what was kept is intact
            }

            expect (buffer.tryPush (in, 0, 200, {}));
            expect (buffer.tryPop (block, out));
            expect (block.m_discontinuity);
        }

        beginTest ("A tap keeps only the part of a block inside its range, latency compensated");
        {
            MBoxAnalysisTapConfiguration configuration;
            MBoxAnalysisTap tap (configuration, 1, 50, 1000, 1100, 4096);
            std::vector<float> samples (128);

            for (size_t i = 0; i < samples.size(); ++i)
                samples[i] = (float) i;

            const float* in[] = { samples.data() };
            tap.capture (in, 128, 1030, 0, 0, 0, 0);   // song frames 980 to 1108
            tap.capture (in, 128, 2000, 0, 0, 0, 0);   // outside

            std::vector<float> output (256);
            float* out[] = { output.data() };
            MBoxCaptureBlock block;
            expect (tap.getBuffer().tryPop (block, out));
            expectEquals ((int) block.m_songSample, 1000);
            expectEquals (block.m_numFrames, 100);
            expectEquals (output[0], 20.0f);
            expectEquals ((int) tap.getCapturedSamples(), 100);
            expect (! tap.getBuffer().tryPop (block, out));
        }
    }

    //==========================================================================
    void testRendererCapture()
    {
        MBoxTest::TemporaryDirectory temp;
        const auto wav = temp.m_directory.getChildFile ("dc.wav");
        expect (MBoxTest::writeWav (wav, 4 * 44100, [] (auto) { return std::pair { 0.5f, -0.25f }; }).wasOk());

        MBoxPlaylist playlist ("P");
        playlist.addSong ("Song");
        auto& song = *playlist.getSongInstance ("Song");
        int audioId = 0, physicalId = 0;
        expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &audioId).wasOk());
        expect (song.setAudioFile (audioId, wav).wasOk());
        expect (song.addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Guitar"), &physicalId).wasOk());
        bool playersChanged = false;
        expect (playlist.applySongEdit (song, playersChanged).wasOk());

        MBoxAudioClipCache clips;
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);

        MBoxRenderer renderer;
        const auto* published = player.get();
        renderer.publish (std::move (player));
        MBoxTest::render (renderer, 1);

        constexpr std::int64_t start = 22050 + 37, end = start + 30001;   // not aligned with the blocks

        auto makeTap = [&] (MBoxAnalysisPoint point, int channels)
        {
            MBoxAnalysisTapConfiguration configuration;
            configuration.m_analysisPoint = point;
            return std::make_unique<MBoxAnalysisTap> (configuration, channels, 0, start, end, 88200);
        };

        auto makePlan = [&] (MBoxAnalysisTap* wavTap, MBoxAnalysisTap* diTap, MBoxAnalysisTap* masterTap)
        {
            auto plan = std::make_unique<MBoxAnalysisCapturePlan>();
            plan->m_playerGeneration = published->m_generation;
            plan->m_songIndex = 0;
            plan->m_tracks.resize (published->m_songs[0]->m_tracks.size());

            for (size_t i = 0; i < plan->m_tracks.size(); ++i)
            {
                const auto& track = published->m_songs[0]->m_tracks[i];

                if (track.m_trackId == audioId)
                    plan->m_tracks[i].m_wavSource = wavTap;

                if (track.m_trackId == physicalId)
                    plan->m_tracks[i].m_diInput = diTap;
            }

            plan->m_masters[0] = masterTap;
            plan->m_playStartFrame = start - 441;
            plan->m_stopFrame = end;
            plan->m_returnFrame = start;
            return plan;
        };

        beginTest ("An analysis playback starts at the range, stops exactly at its end and waits paused at its start");
        {
            auto wavTap = makeTap (MBoxAnalysisPoint::WAVSource, 2);
            auto diTap = makeTap (MBoxAnalysisPoint::DIInput, 1);
            auto masterTap = makeTap (MBoxAnalysisPoint::PostMasterInserts, 2);
            auto plan = makePlan (wavTap.get(), diTap.get(), masterTap.get());

            renderer.setCapturePlan (plan.get());
            renderer.playAnalysis();
            MBoxTest::render (renderer, 128 * 260, 8, 0.3f, 2, 128);

            expect (plan->m_started.load());
            expect (plan->m_finished.load());
            expectEquals (plan->m_interruption.load(), (int) MBoxAnalysisCapturePlan::None);
            expect (renderer.getStatus().m_state == TransportState::Paused);
            expectEquals ((int) renderer.getStatus().m_position, (int) start);

            for (auto* tap : { wavTap.get(), diTap.get(), masterTap.get() })
                expectEquals ((int) tap->getCapturedSamples(), (int) (end - start));

            // Contiguous blocks with the right samples
            std::vector<float> left (256), right (256);
            float* out[] = { left.data(), right.data() };
            MBoxCaptureBlock block;
            std::int64_t expected = start;
            bool valuesOk = true;

            while (wavTap->getBuffer().tryPop (block, out))
            {
                expectEquals ((int) block.m_songSample, (int) expected);
                expected += block.m_numFrames;

                for (int i = 0; i < block.m_numFrames; ++i)
                    valuesOk = valuesOk && juce::exactlyEqual (left[(size_t) i], 0.5f) && juce::exactlyEqual (right[(size_t) i], -0.25f);
            }

            expectEquals ((int) expected, (int) end);
            expect (valuesOk);

            expect (diTap->getBuffer().tryPop (block, out));
            expectWithinAbsoluteError (left[0], 0.3f, 1.0e-6f);
            // The master hears the WAV and the input, panned centre (-3 dB)
            expect (masterTap->getBuffer().tryPop (block, out));
            expectWithinAbsoluteError (left[0], 0.5f + 0.3f * 0.70710678f, 1.0e-4f);

            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 128);
            expect (renderer.isCapturePlanReleased (plan.get()));
        }

        beginTest ("A transport command other than Stop during the capture interrupts it");
        {
            auto wavTap = makeTap (MBoxAnalysisPoint::WAVSource, 2);
            auto plan = makePlan (wavTap.get(), nullptr, nullptr);
            renderer.setCapturePlan (plan.get());
            MBoxTest::render (renderer, 1);
            expect (! renderer.isCapturePlanReleased (plan.get()));

            renderer.playAnalysis();
            MBoxTest::render (renderer, 4096);
            renderer.pause();
            MBoxTest::render (renderer, 4096);

            expectEquals (plan->m_interruption.load(), (int) MBoxAnalysisCapturePlan::Transport);
            expect (! plan->m_finished.load());
            const auto captured = wavTap->getCapturedSamples();
            MBoxTest::render (renderer, 4096);
            expectEquals ((int) wavTap->getCapturedSamples(), (int) captured);

            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 1);
            expect (renderer.isCapturePlanReleased (plan.get()));
        }

        beginTest ("Stop during the capture finishes it early at the stop position");
        {
            auto wavTap = makeTap (MBoxAnalysisPoint::WAVSource, 2);
            auto plan = makePlan (wavTap.get(), nullptr, nullptr);
            renderer.setCapturePlan (plan.get());
            renderer.playAnalysis();
            MBoxTest::render (renderer, 128 * 100);   // past the start (441 frames of pre-roll)
            renderer.stop();
            MBoxTest::render (renderer, 4096);

            expectEquals (plan->m_interruption.load(), (int) MBoxAnalysisCapturePlan::None);
            expect (plan->m_finished.load());
            expect (plan->m_stoppedAt.load() > start && plan->m_stoppedAt.load() < end);
            expectEquals ((int) wavTap->getCapturedSamples(), (int) (plan->m_stoppedAt.load() - start));
            expect (renderer.getStatus().m_state == TransportState::Stopped);

            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 1);
        }

        beginTest ("Stop during the count-in interrupts the capture");
        {
            auto wavTap = makeTap (MBoxAnalysisPoint::WAVSource, 2);
            auto plan = makePlan (wavTap.get(), nullptr, nullptr);
            plan->m_playStartFrame = start - 44100;
            renderer.setCapturePlan (plan.get());
            renderer.playAnalysis();
            MBoxTest::render (renderer, 128 * 10);
            renderer.stop();
            MBoxTest::render (renderer, 4096);

            expectEquals (plan->m_interruption.load(), (int) MBoxAnalysisCapturePlan::Transport);
            expect (! plan->m_finished.load());
            expectEquals ((int) wavTap->getCapturedSamples(), 0);

            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 1);
        }

        beginTest ("A plan for another player is refused");
        {
            auto plan = makePlan (nullptr, nullptr, nullptr);
            plan->m_playerGeneration += 100;
            renderer.setCapturePlan (plan.get());
            renderer.playAnalysis();
            MBoxTest::render (renderer, 256);
            expectEquals (plan->m_interruption.load(), (int) MBoxAnalysisCapturePlan::InvalidPlan);
            expect (! plan->m_started.load());
            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 1);
        }
    }

    //==========================================================================
    static const MBoxMeasurement* find (const std::vector<MBoxMeasurement>& list, MBoxMeasurementType type)
    {
        for (const auto& m : list)
            if (m.m_measurementType == type)
                return &m;

        return nullptr;
    }

    void testSessions()
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;

        MBoxCoreAudio core (options);
        std::vector<MBoxEvent> events;
        core.addEventListener ([&] (const MBoxEvent& event) { events.push_back (event); });

        auto lastState = [&]
        {
            for (auto it = events.rbegin(); it != events.rend(); ++it)
                if (it->m_name == "analysisState")
                    return juce::JSON::parse (it->m_json)["state"].toString();

            return juce::String();
        };

        beginTest ("The analysis database is created with the library");
        {
            expect (core.getInitialisationResult().wasOk(), core.getInitialisationResult().m_message);
            expect (temp.m_directory.getChildFile ("analysis.db").existsAsFile());
            expectEquals ((int) core.getAnalysisProfiles().size(), 20);
            expect (! core.getApplicableAnalysisProfiles (MBoxInstrumentType::Kick, MBoxAnalysisPoint::PostTrackInserts).empty());
        }

        // A song with a WAV (DC 0.5 / -0.25) and a physical track (silent: the null device's input)
        expect (core.addPlaylist ("Set").wasOk());
        expect (core.addSong ("Set", "Song").wasOk());
        auto* song = core.getSongInstance ("Set", "Song");
        int audioId = 0, physicalId = 0;
        expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &audioId).wasOk());
        expect (song->addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Guitar"), &physicalId).wasOk());
        const auto source = temp.m_directory.getChildFile ("source.wav");
        expect (MBoxTest::writeWav (source, 8 * 44100, [] (auto) { return std::pair { 0.5f, -0.25f }; }).wasOk());
        expect (core.importAudioFile ("Set", "Song", audioId, source.getFullPathName().toStdString()).wasOk());
        expect (core.selectSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));

        std::int64_t wavTapId = 0;

        beginTest ("A song's default configuration is saved with stable tap ids");
        {
            const auto configuration = core.getAnalysisConfiguration ("Set", "Song");
            expect (configuration.m_configurationId > 0);
            expectEquals ((int) configuration.m_taps.size(), 6);   // DI, slot, inserts; WAV, inserts; master
            expectEquals ((int) configuration.m_aggregations.size(), 3);

            for (const auto& tap : configuration.m_taps)
            {
                expect (tap.m_tapId > 0);

                if (tap.m_analysisPoint == MBoxAnalysisPoint::WAVSource)
                    wavTapId = tap.m_tapId;
            }

            expectEquals (core.getAnalysisConfiguration ("Set", "Song").m_configurationId, configuration.m_configurationId);
            expectEquals ((int) core.getAvailableAnalysisTaps ("Set", "Song").size(), 9);   // and the other buses

            // One masking pair: the two tracks after their inserts in bus 1
            expectEquals ((int) configuration.m_crossTrack.size(), 1);

            if (! configuration.m_crossTrack.empty())
                for (auto tapId : configuration.m_crossTrack[0].m_sourceTapIds)
                    for (const auto& tap : configuration.m_taps)
                        if (tap.m_tapId == tapId)
                            expect (tap.m_analysisPoint == MBoxAnalysisPoint::PostTrackInserts && tap.m_bus == 1);
        }

        beginTest ("Configurations are validated against the song");
        {
            expect (! core.setAnalysisRange ("Set", "Song", "3.1.1.0", "2.1.1.0").wasOk());
            expect (! core.setAnalysisRange ("Set", "Song", "2.9.1.0", "3.1.1.0").wasOk());
            expect (! core.setAnalysisRange ("Set", "Nope", "2.1.1.0", "3.1.1.0").wasOk());

            auto configuration = core.getAnalysisConfiguration ("Set", "Song");

            for (auto& tap : configuration.m_taps)
                if (tap.m_analysisPoint == MBoxAnalysisPoint::DIInput)
                    tap.m_analysisPoint = MBoxAnalysisPoint::WAVSource;   // a physical track has no WAV

            expect (! core.setAnalysisConfiguration (configuration).wasOk());

            expect (core.setAnalysisRange ("Set", "Song", "2.1.1.0", "2.3.1.0").wasOk());   // 2 beats: 1 s
            expect (core.setAnalysisTapProfile ("Set", "Song", wavTapId, MBoxInstrumentType::BackingTrack).wasOk());
            const auto saved = core.getAnalysisConfiguration ("Set", "Song");

            for (const auto& tap : saved.m_taps)
                if (tap.m_tapId == wavTapId)
                    expectEquals (core.getAnalysisProfile (tap.m_profileId)->m_key, std::string ("builtin.backingTrack"));
        }

        std::int64_t sessionId = 0;

        beginTest ("An armed song plays its range, stops by itself, and its results are saved");
        {
            expect (! core.isAnalysisEnabled());
            expect (core.setAnalysisEnabled (true).wasOk());
            expect (core.isAnalysisEnabled());

            expect (core.play().wasOk());
            expect (! core.songChanged ("Set", "Song").wasOk());   // the graph is frozen while capturing
            expect (! core.startAnalysis().wasOk());               // one session at a time

            expect (MBoxTest::waitUntil ([&] { return lastState() == "completed" || lastState() == "failed" || lastState() == "cancelled"; }, 15000));
            expectEquals (lastState(), juce::String ("completed"));

            const auto completed = std::find_if (events.begin(), events.end(), [] (const auto& e) { return e.m_name == "analysisCompleted"; });
            expect (completed != events.end());
            sessionId = (std::int64_t) juce::JSON::parse (completed->m_json)["sessionId"];

            // Back at the analysis start, paused
            expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "paused"; }));
            expectEquals (core.getTransportInfo().m_position, std::string ("2.1.1.0"));

            const auto progress = core.getAnalysisProgress();
            expect (progress.m_state == MBoxAnalysisState::Completed);
            expect (progress.m_resultsAvailable);
            expectEquals (progress.m_playbackProgress, 1.0);
        }

        beginTest ("The results: every tap, with summaries, frames and spectra");
        {
            const auto info = *core.getAnalysisSession (sessionId);
            expect (info.m_state == MBoxAnalysisState::Completed);
            expectEquals ((int) (info.m_endSample - info.m_startSample), 44100);
            expectEquals (info.m_playlistName, std::string ("Set"));
            expectEquals (info.m_songName, std::string ("Song"));

            MBoxAnalysisResultFilter filter;
            filter.m_includeSpectra = true;
            const auto results = core.getAnalysisResults (sessionId, filter);
            expectEquals ((int) results.size(), 6);

            for (const auto& result : results)
            {
                expectEquals ((int) result.m_summary.m_capturedSampleCount, 44100, result.m_sourceName);
                expectEquals ((int) result.m_summary.m_droppedSampleCount, 0);

                if (result.m_analysisPoint == MBoxAnalysisPoint::WAVSource)
                {
                    expect (result.m_instrumentType == MBoxInstrumentType::BackingTrack);
                    expectWithinAbsoluteError (*find (result.m_summary.m_measurements, MBoxMeasurementType::SamplePeak)->m_value, -6.02, 0.01);
                    expectWithinAbsoluteError (*find (result.m_summary.m_measurements, MBoxMeasurementType::Rms)->m_value,
                                               10.0 * std::log10 ((0.25 + 0.0625) / 2.0), 0.01);
                    expectEquals ((int) result.m_summary.m_spectra.size(), 1);
                    expectEquals ((int) result.m_summary.m_spectra[0].m_bins.size(), 2049);

                    int total = 0;
                    MBoxAnalysisFrameQuery query;
                    query.m_aggregationMode = MBoxAnalysisAggregationMode::TimeInterval;
                    const auto frames = core.getAnalysisFrames (result.m_resultId, query, &total);
                    expectEquals (total, 4);   // 1 s in 250 ms frames
                    expectEquals ((int) frames.size(), 4);
                    expectWithinAbsoluteError (*find (frames[3].m_measurements, MBoxMeasurementType::SamplePeak)->m_value, -6.02, 0.01);

                    query.m_aggregationMode = MBoxAnalysisAggregationMode::Measure;
                    core.getAnalysisFrames (result.m_resultId, query, &total);
                    expectEquals (total, 1);

                    const auto spectrum = core.getAnalysisSpectrum (result.m_summary.m_spectra[0].m_spectrumId);
                    expect (spectrum.has_value() && spectrum->m_bins == result.m_summary.m_spectra[0].m_bins);
                }

                if (result.m_analysisPoint == MBoxAnalysisPoint::DIInput)
                {
                    expectEquals (result.m_channelCount, 1);
                    expectEquals (*find (result.m_summary.m_measurements, MBoxMeasurementType::SamplePeak)->m_value, analysisSilenceFloorDb);
                }

                if (result.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts)
                {
                    expect (result.m_instrumentType == MBoxInstrumentType::MixBus);
                    expectWithinAbsoluteError (*find (result.m_summary.m_measurements, MBoxMeasurementType::SamplePeak)->m_value, -6.02, 0.05);
                }
            }

            // The masking pair, on the common mix bands its sources also measured
            const auto cross = core.getCrossTrackResults (sessionId);
            expectEquals ((int) cross.size(), 1);

            if (! cross.empty())
                expectEquals ((int) cross[0].m_summary.m_frequencyBands.size(), (int) getAnalysisMixBands().size());

            for (const auto& result : results)
            {
                const auto mixBands = std::count_if (result.m_summary.m_frequencyBands.begin(), result.m_summary.m_frequencyBands.end(),
                                                     [] (const auto& b) { return b.m_algorithmConfigurationId == analysisMixBandsAlgorithmId; });
                const auto isSource = result.m_analysisPoint == MBoxAnalysisPoint::PostTrackInserts;
                expectEquals ((int) mixBands, isSource ? (int) getAnalysisMixBands().size() : 0, result.m_sourceName);
            }

            // The JSON of a result has no NaN or infinity
            if (! results.empty())
            {
                const auto json = MBoxAnalysisJson::toCompactString (MBoxAnalysisJson::toJson (results[0]));
                expect (! json.containsIgnoreCase ("nan") && ! json.containsIgnoreCase ("inf"));
            }
        }

        beginTest ("Stop during the capture ends it early and keeps what was captured");
        {
            events.clear();
            expect (core.play().wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getAnalysisProgress().m_playbackProgress > 0.4; }, 10000));
            expect (core.stop().wasOk());
            expect (MBoxTest::waitUntil ([&] { return lastState() == "completed" || lastState() == "cancelled" || lastState() == "failed"; }, 10000));
            expectEquals (lastState(), juce::String ("completed"));

            const auto sessions = core.getAnalysisSessions ("Set", "Song");
            expectEquals ((int) sessions.size(), 2);
            const auto& info = sessions[0];
            expect (info.m_state == MBoxAnalysisState::Completed);
            expect (info.m_quality == MBoxAnalysisQuality::Incomplete);
            const auto length = info.m_endSample - info.m_startSample;
            expect (length > 44100 * 3 / 10 && length < 44100, juce::String (length));
            expect (info.m_endTick > info.m_startTick && info.m_endTick < info.m_startTick + 2 * 960);

            for (const auto& result : core.getAnalysisResults (info.m_sessionId))
            {
                expect (result.m_summary.m_endSample <= info.m_startSample + 44100);
                expect (result.m_summary.m_endSample >= info.m_endSample);

                // The 250 ms frames stop at the tap's end; the last one is cut there
                MBoxAnalysisFrameQuery query;
                query.m_aggregationMode = MBoxAnalysisAggregationMode::TimeInterval;
                const auto frames = core.getAnalysisFrames (result.m_resultId, query);
                expect (! frames.empty() && frames.size() <= 4);

                if (! frames.empty())
                    expectEquals ((int) frames.back().m_endSample, (int) result.m_summary.m_endSample);
            }

            // A plain stop: stopped, not waiting at the analysis start
            expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));
        }

        beginTest ("Pause during the capture cancels the session");
        {
            events.clear();
            expect (core.play().wasOk());
            expect (MBoxTest::waitUntil ([&] { return lastState() == "capturing"; }, 5000));
            expect (core.pause().wasOk());
            expect (MBoxTest::waitUntil ([&] { return lastState() == "cancelled"; }, 5000));

            const auto sessions = core.getAnalysisSessions ("Set", "Song");
            expectEquals ((int) sessions.size(), 3);
            expect (sessions[0].m_state == MBoxAnalysisState::Cancelled);
            expect (! sessions[0].m_errorMessage.empty());
            expect (core.stop().wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getTransportInfo().m_state == "stopped"; }));
        }

        beginTest ("cancelAnalysis cancels a session; a new one starts afterwards");
        {
            events.clear();
            expect (! core.cancelAnalysis().wasOk());   // nothing running
            expect (core.startAnalysis().wasOk());
            expect (MBoxTest::waitUntil ([&] { return lastState() == "capturing"; }, 5000));
            expect (core.cancelAnalysis().wasOk());
            expectEquals (lastState(), juce::String ("cancelled"));
            expect (core.songChanged ("Set", "Song").wasOk());   // the graph can change again
            expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading; }));
        }

        beginTest ("History follows renames, and sessions can be deleted");
        {
            expect (core.setAnalysisEnabled (false).wasOk());
            expect (core.renameSong ("Set", "Song", "Renamed").wasOk());
            expectEquals ((int) core.getAnalysisSessions ("Set", "Renamed").size(), 4);
            expectEquals ((int) core.getAnalysisSessions ("Set", "Song").size(), 0);
            expect (core.getAnalysisConfiguration ("Set", "Renamed").m_taps.size() == 6);

            expect (core.deleteAnalysisSession (sessionId).wasOk());
            expect (! core.getAnalysisSession (sessionId).has_value());
            expectEquals ((int) core.getAnalysisSessions ("Set", "Renamed").size(), 3);
            expect (! core.deleteAnalysisSession (sessionId).wasOk());
        }

        beginTest ("Removing a song removes its analysis data");
        {
            expect (core.removeSong ("Set", "Renamed").wasOk());
            expectEquals ((int) core.getAnalysisSessions ("Set", "Renamed").size(), 0);

            MBoxSqlite::Database raw;
            expect (raw.open (temp.m_directory.getChildFile ("analysis.db")).wasOk());
            auto count = raw.prepare ("SELECT COUNT(*) FROM analysis_configuration;");
            expect (count.next() && count.getInt (0) == 0);
        }
    }

    //==========================================================================
    void testMusicalAndCrossTrack()
    {
        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;
        MBoxCoreAudio core (options);

        // 240 BPM in bar 2, 120 from bar 3: bars 2 and 3 last 1 s and 2 s
        expect (core.addPlaylist ("Set").wasOk());
        expect (core.addSong ("Set", "Song").wasOk());
        auto* song = core.getSongInstance ("Set", "Song");
        expect (song->addTempo ({ { 1, 1, 1, 0 }, 240 }).wasOk());
        expect (song->addTempo ({ { 3, 1, 1, 0 }, 120 }).wasOk());
        int audioId = 0;
        expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing"), &audioId).wasOk());
        const auto source = temp.m_directory.getChildFile ("noise.wav");
        juce::Random random (3);
        expect (MBoxTest::writeWav (source, 8 * 44100, [&] (auto) { return std::pair { random.nextFloat() * 0.4f - 0.2f, random.nextFloat() * 0.4f - 0.2f }; }).wasOk());
        expect (core.importAudioFile ("Set", "Song", audioId, source.getFullPathName().toStdString()).wasOk());
        expect (core.selectSong ("Set", "Song").wasOk());
        expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));

        auto configuration = core.getAnalysisConfiguration ("Set", "Song");
        configuration.m_start = "2.1.1.0";
        configuration.m_end = "4.1.1.0";
        configuration.m_aggregations = { { MBoxAnalysisAggregationMode::Measure, 1.0, MBoxAggregationUnit::Measures, true, true, false },
                                         { MBoxAnalysisAggregationMode::Beat, 2.0, MBoxAggregationUnit::Beats, true, true, false },
                                         { MBoxAnalysisAggregationMode::CompleteRange, 0.0, MBoxAggregationUnit::None, true, true, false } };

        // The WAV as played against the master it feeds: their spectra overlap almost entirely
        MBoxCrossTrackAnalysisConfiguration crossTrack;
        crossTrack.m_name = "WAV vs master";

        for (auto& tap : configuration.m_taps)
        {
            tap.m_enabled = tap.m_analysisPoint == MBoxAnalysisPoint::WAVSource || tap.m_analysisPoint == MBoxAnalysisPoint::PostMasterInserts;
            tap.m_instrumentType = MBoxInstrumentType::MixBus;
            tap.m_profileId = 0;   // the same bands on both: the master profile's

            if (tap.m_enabled)
                crossTrack.m_sourceTapIds.push_back (tap.m_tapId);
        }

        configuration.m_crossTrack = { crossTrack };

        beginTest ("Measure and beat frames follow the tempo map");
        {
            expect (core.setAnalysisConfiguration (configuration).wasOk());
            expect (core.startAnalysis().wasOk());
            expect (MBoxTest::waitUntil ([&] { return core.getAnalysisProgress().m_state == MBoxAnalysisState::Completed; }, 20000));

            const auto sessionId = core.getAnalysisSessions ("Set", "Song").front().m_sessionId;
            const auto results = core.getAnalysisResults (sessionId);
            expectEquals ((int) results.size(), 2);

            const auto timeline = song->getTimeline();
            MBoxAnalysisFrameQuery query;
            query.m_aggregationMode = MBoxAnalysisAggregationMode::Measure;
            const auto measures = core.getAnalysisFrames (results[0].m_resultId, query);
            expectEquals ((int) measures.size(), 2);
            expectEquals ((int) measures[0].m_startSample, (int) timeline.barToFrames ({ 2, 1, 1, 0 }));
            expectEquals ((int) measures[0].m_endSample, (int) timeline.barToFrames ({ 3, 1, 1, 0 }));
            expectEquals ((int) (measures[0].m_endSample - measures[0].m_startSample), 44100);       // 1 s at 240 BPM
            expectEquals ((int) (measures[1].m_endSample - measures[1].m_startSample), 2 * 44100);   // 2 s at 120 BPM
            expectEquals (measures[1].m_startTick, (double) timeline.barToTicks ({ 3, 1, 1, 0 }));

            query.m_aggregationMode = MBoxAnalysisAggregationMode::Beat;
            const auto beats = core.getAnalysisFrames (results[0].m_resultId, query);
            expectEquals ((int) beats.size(), 4);   // every 2 beats over 8 beats
            expectEquals ((int) (beats[0].m_endSample - beats[0].m_startSample), 22050);
            expectEquals ((int) (beats[3].m_endSample - beats[3].m_startSample), 44100);

            beginTest ("Cross-track results from the taps' bands, aligned frame by frame");
            const auto cross = core.getCrossTrackResults (sessionId);
            expectEquals ((int) cross.size(), 1);

            if (! cross.empty())
            {
                expectEquals (cross[0].m_name, std::string ("WAV vs master"));
                expectEquals ((int) cross[0].m_sourceTapIds.size(), 2);
                expectEquals ((int) cross[0].m_summary.m_frequencyBands.size(), (int) getAnalysisMixBands().size());
                const auto* overlap = find (cross[0].m_summary.m_measurements, MBoxMeasurementType::BandOverlap);
                const auto* correlation = find (cross[0].m_summary.m_measurements, MBoxMeasurementType::SpectralCorrelation);
                expect (overlap != nullptr && overlap->m_value.has_value() && *overlap->m_value > 0.95);
                expect (correlation != nullptr && correlation->m_value.has_value() && *correlation->m_value > 0.99);

                // Each band's level difference: the master plays the WAV at unity
                for (const auto& band : cross[0].m_summary.m_frequencyBands)
                    expectWithinAbsoluteError (band.m_levelDb.value_or (99.0), 0.0, 0.5, band.m_name);
            }
        }
    }

    //==========================================================================
    void testInstruments()
    {
        beginTest ("An instrument is suggested from a track name");
        {
            const std::pair<const char*, MBoxInstrumentType> cases[] {
                { "Kick In", MBoxInstrumentType::Kick },            { "KIK", MBoxInstrumentType::Kick },
                { "Bass Drum", MBoxInstrumentType::Kick },          { "Snare Top", MBoxInstrumentType::Snare },
                { "Rack Tom", MBoxInstrumentType::Tom },            { "Floor tom 2", MBoxInstrumentType::Tom },
                { "HH", MBoxInstrumentType::HiHat },                { "OH L", MBoxInstrumentType::Overhead },
                { "Room", MBoxInstrumentType::Room },               { "Bass DI", MBoxInstrumentType::Bass },
                { "Gtr Clean L", MBoxInstrumentType::CleanGuitar }, { "Gtr1-Dist", MBoxInstrumentType::DistortedGuitar },
                { "Lead Guitar", MBoxInstrumentType::DistortedGuitar }, { "Acoustic", MBoxInstrumentType::AcousticGuitar },
                { "Guitar", MBoxInstrumentType::Guitar },           { "Lead Vox", MBoxInstrumentType::LeadVocal },
                { "BVs", MBoxInstrumentType::BackingVocal },        { "Backing Vocals", MBoxInstrumentType::BackingVocal },
                { "Backing Track", MBoxInstrumentType::BackingTrack }, { "Click", MBoxInstrumentType::Click },
                { "Synth Lead", MBoxInstrumentType::Synth },        { "Piano", MBoxInstrumentType::Keys },
                { "Track 3", MBoxInstrumentType::Unknown },         { "", MBoxInstrumentType::Unknown },
                { "Kickstarter", MBoxInstrumentType::Unknown },
            };

            for (const auto& [name, expected] : cases)
                expectEquals (juce::String (toString (suggestInstrumentType (name))), juce::String (toString (expected)), name);
        }

        MBoxTest::TemporaryDirectory temp;
        MBoxCoreOptions options;
        options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
        options.m_tcpPort = 0;
        options.m_openAudioDevice = false;
        int guitarId = 0, wavId = 0;

        {
            MBoxCoreAudio core (options);
            expect (core.addPlaylist ("Set").wasOk());
            expect (core.addSong ("Set", "Song").wasOk());
            auto* song = core.getSongInstance ("Set", "Song");
            expect (song->addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Gtr"), &guitarId).wasOk());
            expect (song->addTrack (std::make_unique<MBoxAudioTrack> (0, "Loop"), &wavId).wasOk());
            int infoId = 0;
            expect (song->addTrack (std::make_unique<MBoxInfoTrack> (0, "Cues"), &infoId).wasOk());
            expect (core.selectSong ("Set", "Song").wasOk());
            expect (MBoxTest::waitUntil ([&] { return ! core.getTransportInfo().m_loading && core.getTransportInfo().m_song == "Song"; }));

            beginTest ("A track's instrument picks its capture points' profiles");
            {
                const auto before = core.getAnalysisConfiguration ("Set", "Song");   // saved, generic

                expect (core.setTrackInstrument (guitarId, MBoxInstrumentType::DistortedGuitar).wasOk());
                expect (core.setTrackInstrument (wavId, MBoxInstrumentType::Kick).wasOk());
                expect (! core.setTrackInstrument (infoId, MBoxInstrumentType::Kick).wasOk());
                expect (! core.setTrackInstrument (guitarId, MBoxInstrumentType::MixBus).wasOk());
                expect (juce::String (core.getMixJson (1)).contains ("\"instrument\":\"distortedGuitar\""));

                auto keyOf = [&] (const MBoxAnalysisTapConfiguration& tap) { return core.getAnalysisProfile (tap.m_profileId)->m_key; };

                for (const auto& tap : core.getAvailableAnalysisTaps ("Set", "Song"))
                {
                    if (tap.m_trackId == guitarId && tap.m_analysisPoint == MBoxAnalysisPoint::DIInput)
                        expectEquals (keyOf (tap), std::string ("builtin.guitarDI"));
                    else if (tap.m_trackId == guitarId)
                        expectEquals (keyOf (tap), std::string ("builtin.distortedGuitar"));
                    else if (tap.m_trackId == wavId)
                        expectEquals (keyOf (tap), std::string ("builtin.kick"));
                    else
                        expect (tap.m_instrumentType == MBoxInstrumentType::MixBus);
                }

                // Resetting the configuration applies them, keeping the capture points' ids
                expect (core.resetAnalysisConfiguration ("Set", "Song").wasOk());
                const auto after = core.getAnalysisConfiguration ("Set", "Song");
                expectEquals (after.m_configurationId, before.m_configurationId);
                expectEquals ((int) after.m_taps.size(), (int) before.m_taps.size());
                expectEquals ((int) after.m_crossTrack.size(), 1);

                for (const auto& tap : after.m_taps)
                {
                    const auto same = std::any_of (before.m_taps.begin(), before.m_taps.end(), [&] (const auto& old) { return old.m_tapId == tap.m_tapId; });
                    expect (same);

                    if (tap.m_trackId == guitarId && tap.m_analysisPoint == MBoxAnalysisPoint::PostTrackInserts)
                        expectEquals (keyOf (tap), std::string ("builtin.distortedGuitar"));
                }
            }

            expect (core.save().wasOk());
        }

        beginTest ("A track's instrument is saved with the song");
        {
            MBoxCoreAudio core (options);
            auto* song = core.getSongInstance ("Set", "Song");
            expect (song != nullptr);

            if (song != nullptr)
            {
                expect (song->getTrack (guitarId)->getInstrumentType() == MBoxInstrumentType::DistortedGuitar);
                expect (song->getTrack (wavId)->getInstrumentType() == MBoxInstrumentType::Kick);
            }

        }
    }

    //==========================================================================
    void testCaptureOverhead()
    {
        beginTest ("Capture overhead on the audio thread (informational)");

        MBoxTest::TemporaryDirectory temp;
        const auto wav = temp.m_directory.getChildFile ("dc.wav");
        expect (MBoxTest::writeWav (wav, 12 * 44100, [] (auto) { return std::pair { 0.5f, -0.25f }; }).wasOk());

        MBoxPlaylist playlist ("P");
        playlist.addSong ("Song");
        auto& song = *playlist.getSongInstance ("Song");
        std::vector<int> audioIds, physicalIds;

        for (int i = 0; i < 4; ++i)
        {
            int id = 0;
            expect (song.addTrack (std::make_unique<MBoxAudioTrack> (0, "Backing " + juce::String (i + 1)), &id).wasOk());
            expect (song.setAudioFile (id, wav).wasOk());
            audioIds.push_back (id);
            expect (song.addTrack (std::make_unique<MBoxPhysicalTrack> (0, "Live " + juce::String (i + 1)), &id).wasOk());
            physicalIds.push_back (id);
        }

        bool playersChanged = false;
        expect (playlist.applySongEdit (song, playersChanged).wasOk());

        MBoxAudioClipCache clips;
        const auto banks = createDefaultBanks();
        const MBoxRig rig;
        const MBoxPlayerBuildContext context { clips, nullptr, banks, rig, 44100.0, MBoxRenderer::maxChunkSize, 0.0, {}, {}, {} };
        juce::String error;
        auto player = buildPlaylistPlayer (playlist, context, error);
        expect (player != nullptr, error);

        constexpr std::int64_t start = 44100, end = start + 8 * 44100;
        constexpr int block = 32;

        auto run = [&] (bool capture, int& numTaps)
        {
            MBoxRenderer renderer;
            const auto* published = player.get();
            renderer.publish (std::make_unique<MBoxPlaylistPlayer> (*published));
            MBoxTest::render (renderer, 1);
            const auto* running = renderer.getPublishedPlayer();

            std::vector<std::unique_ptr<MBoxAnalysisTap>> taps;
            MBoxAnalysisCapturePlan plan;
            plan.m_playerGeneration = running->m_generation;
            plan.m_tracks.resize (running->m_songs[0]->m_tracks.size());

            auto tap = [&] (int channels)
            {
                taps.push_back (std::make_unique<MBoxAnalysisTap> (MBoxAnalysisTapConfiguration {}, channels, 0, start, end, 88200));
                return taps.back().get();
            };

            if (capture)
            {
                for (size_t i = 0; i < plan.m_tracks.size(); ++i)
                {
                    const auto physical = running->m_songs[0]->m_tracks[i].m_type == TrackType::Physical;

                    if (physical)
                    {
                        plan.m_tracks[i].m_diInput = tap (1);
                        plan.m_tracks[i].m_postBankSlot = tap (1);
                        plan.m_tracks[i].m_postInserts[0] = tap (1);
                    }
                    else
                    {
                        plan.m_tracks[i].m_wavSource = tap (2);
                        plan.m_tracks[i].m_postInserts[0] = tap (2);
                    }
                }

                plan.m_masters[0] = tap (2);
            }

            plan.m_playStartFrame = start - 441;
            plan.m_stopFrame = end;
            plan.m_returnFrame = start;
            renderer.setCapturePlan (&plan);
            renderer.playAnalysis();

            std::vector<float> inputs (block, 0.1f);
            std::vector<std::vector<float>> outputs (8, std::vector<float> (block));
            const float* inputPointers[] = { inputs.data(), inputs.data() };
            std::vector<float*> outputPointers;

            for (auto& o : outputs)
                outputPointers.push_back (o.data());

            std::vector<MBoxCaptureBlock> scratch;
            std::vector<float> drainLeft (256), drainRight (256);
            float* drain[] = { drainLeft.data(), drainRight.data() };
            double total = 0.0, worst = 0.0;
            int blocks = 0;

            while (! plan.m_finished.load() && blocks < 20000)
            {
                const auto before = juce::Time::getHighResolutionTicks();
                renderer.process (inputPointers, 2, outputPointers.data(), 8, block);
                const auto seconds = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - before);
                total += seconds;
                worst = juce::jmax (worst, seconds);
                ++blocks;

                // Stands in for the worker, so nothing overflows
                for (auto& t : taps)
                {
                    MBoxCaptureBlock popped;

                    while (t->getBuffer().tryPop (popped, drain)) {}
                }
            }

            for (auto& t : taps)
            {
                expectEquals ((int) t->getBuffer().getDroppedSamples(), 0);
                expectEquals ((int) t->getCapturedSamples(), (int) (end - start));
            }

            numTaps = (int) taps.size();
            renderer.setCapturePlan (nullptr);
            MBoxTest::render (renderer, 1);
            return std::pair { total / juce::jmax (1, blocks) * 1.0e6, worst * 1.0e6 };
        };

        int withoutTaps = 0, withTaps = 0;
        const auto [plainMean, plainWorst] = run (false, withoutTaps);
        const auto [captureMean, captureWorst] = run (true, withTaps);
        logMessage ("    32-frame callback, 8 tracks: " + juce::String (plainMean, 2) + " us mean, " + juce::String (plainWorst, 1)
                    + " us worst without capture; " + juce::String (captureMean, 2) + " us mean, " + juce::String (captureWorst, 1)
                    + " us worst with " + juce::String (withTaps) + " taps (budget: 725 us)");
        expectLessThan (captureMean, 725.0);
    }

    //==========================================================================
    void testDisabledAnalysis()
    {
        beginTest ("A database from a newer MBox disables analysis only");
        {
            MBoxTest::TemporaryDirectory temp;
            {
                MBoxSqlite::Database raw;
                expect (raw.open (temp.m_directory.getChildFile ("analysis.db")).wasOk());
                expect (raw.setUserVersion (99).wasOk());
            }

            MBoxCoreOptions options;
            options.m_dataDirectory = temp.m_directory.getFullPathName().toStdString();
            options.m_tcpPort = 0;
            options.m_openAudioDevice = false;
            MBoxCoreAudio core (options);

            expect (! core.getInitialisationResult().wasOk());
            expect (juce::String (core.getInitialisationResult().m_message).contains ("Analysis"));
            expect (core.getAnalysisProfiles().empty());
            expect (core.addPlaylist ("Set").wasOk());
            expect (core.addSong ("Set", "Song").wasOk());
            expect (! core.setAnalysisRange ("Set", "Song", "1.1.1.0", "2.1.1.0").wasOk());
            expect (! core.startAnalysis().wasOk());
        }
    }
};

static MBoxAnalysisEngineTests analysisEngineTests;
