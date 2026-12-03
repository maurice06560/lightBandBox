#include "MBoxTestUtilities.h"
#include "Analysis/MBoxAnalysisJson.h"
#include "Persistence/MBoxAnalysisDatabase.h"

//==============================================================================
// The analysis database: creation, migration, the built-in profiles, profile versions,
// configurations, sessions and results, and keeping songs' names in sync
//==============================================================================
class MBoxAnalysisDatabaseTests final : public juce::UnitTest
{
public:
    MBoxAnalysisDatabaseTests() : juce::UnitTest ("MBoxAnalysisDatabase", "MBox") {}

    void runTest() override
    {
        MBoxTest::TemporaryDirectory temp;
        const auto file = temp.m_directory.getChildFile (MBoxAnalysisDatabase::fileName);

        beginTest ("A new file gets every table and the 20 built-in profiles");
        {
            MBoxAnalysisDatabase db;
            expect (db.open (file).wasOk());
            expectEquals (db.getConnection().getUserVersion(), MBoxAnalysisDatabase::schemaVersion);

            MBoxAnalysisProfileRepository profiles (db.getConnection());
            const auto all = profiles.getProfiles();
            expectEquals ((int) all.size(), 20);

            for (const auto* key : { "builtin.cleanGuitar", "builtin.distortedGuitar", "builtin.bass", "builtin.synth", "builtin.kick",
                                     "builtin.snare", "builtin.tom", "builtin.overhead", "builtin.guitarDI", "builtin.bassDI",
                                     "builtin.leadVocal", "builtin.masterMix", "builtin.generic" })
                expect (profiles.getProfileByKey (key).has_value(), key);

            const auto distorted = *profiles.getProfileByKey ("builtin.distortedGuitar");
            expect (distorted.m_builtIn);
            expect (distorted.m_instrumentType == MBoxInstrumentType::DistortedGuitar);
            expectEquals ((int) distorted.m_algorithmConfigurations.size(), 11);

            const MBoxAnalysisAlgorithmConfiguration* bands = nullptr;

            for (const auto& a : distorted.m_algorithmConfigurations)
                if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand)
                    bands = &a;

            expect (bands != nullptr && bands->m_frequencyBands.size() == 6);
            expectEquals (juce::String (bands->m_frequencyBands[4].m_name), juce::String ("HarshnessRegion"));
            expectEquals (bands->m_frequencyBands[4].m_minFrequency, 2000.0);

            // Built-in profiles are all valid
            for (const auto& profile : all)
                expect (MBoxAnalysisJson::validate (profile, 44100.0).wasOk(), profile.m_name);
        }

        beginTest ("Reopening doesn't seed again, and edited profiles survive");
        {
            std::int64_t userId = 0;
            {
                MBoxAnalysisDatabase db;
                expect (db.open (file).wasOk());
                MBoxAnalysisProfileRepository profiles (db.getConnection());

                auto kick = *profiles.getProfileByKey ("builtin.kick");
                kick.m_name = "Kick (tight)";
                expect (profiles.createProfileVersion (kick, 44100.0).wasOk());
                expectEquals (kick.m_version, 2);
                expect (! kick.m_builtIn);

                auto custom = *profiles.getProfileByKey ("builtin.generic");
                custom.m_name = "My profile";
                expect (profiles.createProfile (custom, 44100.0).wasOk());
                userId = custom.m_profileId;
                expect (userId >= 1000);
            }

            MBoxAnalysisDatabase db;
            expect (db.open (file).wasOk());
            MBoxAnalysisProfileRepository profiles (db.getConnection());
            expectEquals ((int) profiles.getProfiles().size(), 21);
            expectEquals (juce::String (profiles.getProfileByKey ("builtin.kick")->m_name), juce::String ("Kick (tight)"));
            expectEquals (juce::String (profiles.getProfileByKey ("builtin.kick", 1)->m_name), juce::String ("Kick"));
            expect (profiles.getProfile (userId).has_value());
        }

        beginTest ("Invalid profiles are refused");
        {
            MBoxAnalysisDatabase db;
            expect (db.open (file).wasOk());
            MBoxAnalysisProfileRepository profiles (db.getConnection());
            auto profile = *profiles.getProfileByKey ("builtin.generic");

            for (auto& a : profile.m_algorithmConfigurations)
                if (a.m_algorithmType == MBoxAnalysisAlgorithmType::FrequencyBand)
                    a.m_frequencyBands[0].m_maxFrequency = 30000.0;   // above Nyquist

            expect (! profiles.createProfile (profile, 44100.0).wasOk());

            MBoxAnalysisProfile parsed;
            expect (! MBoxAnalysisJson::fromJson (juce::JSON::parse (R"({"name":"x","instrumentType":"kick","applicableAnalysisPoints":[],"algorithms":[],"typo":1})"), parsed).wasOk());
        }

        beginTest ("An older file is backed up and migrated; a newer one is refused");
        {
            const auto oldFile = temp.m_directory.getChildFile ("old.db");
            {
                MBoxSqlite::Database raw;
                expect (raw.open (oldFile).wasOk());
                expect (MBoxAnalysisDatabase::migrate (raw, 1).wasOk());
                expectEquals (raw.getUserVersion(), 1);
            }

            {
                MBoxAnalysisDatabase db;
                expect (db.open (oldFile).wasOk());
                expectEquals (db.getConnection().getUserVersion(), 2);
                expect (juce::File (oldFile.getFullPathName() + ".v1.bak").existsAsFile());
                expectEquals ((int) MBoxAnalysisProfileRepository (db.getConnection()).getProfiles().size(), 20);
            }

            const auto newerFile = temp.m_directory.getChildFile ("newer.db");
            {
                MBoxSqlite::Database raw;
                expect (raw.open (newerFile).wasOk());
                expect (raw.setUserVersion (99).wasOk());
            }

            MBoxAnalysisDatabase db;
            expect (! db.open (newerFile).wasOk());
            expect (! db.isOpen());

            MBoxSqlite::Database raw;
            expect (raw.open (newerFile).wasOk());
            expectEquals (raw.getUserVersion(), 99);   // untouched
        }

        beginTest ("A damaged file is moved aside and replaced");
        {
            const auto damaged = temp.m_directory.getChildFile ("damaged.db");
            expect (damaged.replaceWithText ("this is not a database, just some text that is long enough"));
            MBoxAnalysisDatabase db;
            expect (db.open (damaged).wasOk());
            expectEquals ((int) MBoxAnalysisProfileRepository (db.getConnection()).getProfiles().size(), 20);
            expectEquals (temp.m_directory.findChildFiles (juce::File::findFiles, false, "damaged.db.corrupt-*").size(), 1);
        }

        MBoxAnalysisDatabase db;
        expect (db.open (file).wasOk());
        auto& connection = db.getConnection();
        MBoxAnalysisProfileRepository profiles (connection);
        MBoxAnalysisConfigurationRepository configurations (connection);
        MBoxAnalysisResultRepository results (connection);
        const auto genericId = profiles.getProfileByKey ("builtin.generic")->m_profileId;

        MBoxAnalysisConfiguration configuration;
        configuration.m_playlistName = "Set";
        configuration.m_songName = "Song";
        configuration.m_start = "1.1.1.0";
        configuration.m_end = "5.1.1.0";
        configuration.m_aggregations.push_back ({ MBoxAnalysisAggregationMode::TimeInterval, 0.25, MBoxAggregationUnit::Seconds, true, true, false });
        configuration.m_aggregations.push_back ({});

        for (int track = 1; track <= 2; ++track)
        {
            MBoxAnalysisTapConfiguration tap;
            tap.m_sourceType = MBoxAnalysisSourceType::AudioTrack;
            tap.m_trackId = track;
            tap.m_analysisPoint = MBoxAnalysisPoint::WAVSource;
            tap.m_profileId = genericId;
            configuration.m_taps.push_back (tap);
        }

        beginTest ("Configurations keep their tap ids across saves");
        {
            expect (configurations.saveConfiguration (configuration).wasOk());
            expect (configuration.m_configurationId > 0);
            const auto firstTap = configuration.m_taps[0].m_tapId;
            expect (firstTap > 0);
            expectEquals (configuration.m_taps[0].m_profileVersion, 1);   // 0 resolved to the latest

            MBoxCrossTrackAnalysisConfiguration x;
            x.m_name = "Overlap";
            x.m_sourceTapIds = { configuration.m_taps[0].m_tapId, configuration.m_taps[1].m_tapId };
            configuration.m_crossTrack.push_back (x);
            configuration.m_end = "9.1.1.0";
            expect (configurations.saveConfiguration (configuration).wasOk());
            expectEquals (configuration.m_taps[0].m_tapId, firstTap);

            const auto loaded = configurations.getConfigurations ("SET", "song");   // names ignore case
            expectEquals ((int) loaded.size(), 1);
            expectEquals (juce::String (loaded[0].m_end), juce::String ("9.1.1.0"));
            expectEquals ((int) loaded[0].m_taps.size(), 2);
            expectEquals ((int) loaded[0].m_aggregations.size(), 2);
            expectEquals ((int) loaded[0].m_crossTrack.size(), 1);
            expectEquals ((int) loaded[0].m_crossTrack[0].m_sourceTapIds.size(), 2);

            // A duplicate tap is refused, and nothing changes
            auto duplicate = configuration;
            duplicate.m_taps.push_back (duplicate.m_taps[0]);
            duplicate.m_taps.back().m_tapId = 0;
            expect (! configurations.saveConfiguration (duplicate).wasOk());
            expectEquals ((int) configurations.getConfiguration (configuration.m_configurationId)->m_taps.size(), 2);
        }

        std::int64_t sessionId = 0;

        beginTest ("Sessions and results are written in one transaction and read back");
        {
            MBoxAnalysisResultRepository::NewSession session;
            session.m_info.m_playlistName = "Set";
            session.m_info.m_songName = "Song";
            session.m_info.m_configurationId = configuration.m_configurationId;
            session.m_info.m_state = MBoxAnalysisState::Preparing;
            session.m_info.m_endSample = 44100;
            session.m_info.m_sampleRate = 44100.0;
            session.m_info.m_engineVersion = "test";
            session.m_tempoMapJson = session.m_configurationJson = session.m_processingJson = "{}";

            for (const auto& tap : configuration.m_taps)
            {
                MBoxAnalysisResultRepository::SessionTap sessionTap;
                sessionTap.m_tap = tap;
                sessionTap.m_sourceName = "Track " + std::to_string (tap.m_trackId);
                sessionTap.m_channelCount = 2;
                sessionTap.m_profileSnapshotJson = "{}";
                session.m_taps.push_back (sessionTap);
            }

            expect (results.createSession (session).wasOk());
            sessionId = session.m_info.m_sessionId;
            expect (sessionId > 0);

            std::vector<MBoxAnalysisResult> tapResults;

            for (const auto& sessionTap : session.m_taps)
            {
                MBoxAnalysisResult r;
                r.m_tapId = sessionTap.m_sessionTapId;
                r.m_sourceName = sessionTap.m_sourceName;
                r.m_summary.m_endSample = 44100;
                r.m_summary.m_capturedSampleCount = 44100;
                r.m_summary.m_measurements.push_back ({ MBoxMeasurementType::SamplePeak, 0, MBoxMeasurementUnit::Dbfs,
                                                        MBoxChannelScope::StereoPair, -6.02, std::nullopt, 0, 44100 });
                r.m_summary.m_measurements.push_back ({ MBoxMeasurementType::ClippedSamples, 0, MBoxMeasurementUnit::Count,
                                                        MBoxChannelScope::StereoPair, std::nullopt, 3, 0, 44100 });
                MBoxMeasurement missing;
                missing.m_measurementType = MBoxMeasurementType::IntegratedLoudness;
                missing.m_quality = MBoxAnalysisQuality::InsufficientData;
                r.m_summary.m_measurements.push_back (missing);

                MBoxSpectrumMeasurement spectrum;
                spectrum.m_fftSize = 8;
                spectrum.m_bins = { 0.0f, 1.0f, -2.5f, 1.0e-20f, 3.25f };
                r.m_summary.m_spectra.push_back (spectrum);

                for (int i = 0; i < 4; ++i)
                {
                    MBoxAnalysisFrame frame;
                    frame.m_startSample = i * 11025;
                    frame.m_endSample = (i + 1) * 11025;
                    frame.m_measurements.push_back ({ MBoxMeasurementType::Rms, 0, MBoxMeasurementUnit::Dbfs, MBoxChannelScope::StereoPair,
                                                      -20.0 - i, std::nullopt, frame.m_startSample, frame.m_endSample });
                    r.m_frames.push_back (frame);
                }

                tapResults.push_back (r);
            }

            std::vector<MBoxCrossTrackAnalysisResult> cross (1);
            cross[0].m_name = "Overlap";
            cross[0].m_sourceTapIds = { session.m_taps[0].m_sessionTapId, session.m_taps[1].m_sessionTapId };
            expect (results.persistResults (sessionId, tapResults, cross, MBoxAnalysisQuality::Valid, 0, 0).wasOk());

            const auto info = *results.getSessionInfo (sessionId);
            expect (info.m_state == MBoxAnalysisState::Completed);
            expect (! info.m_completedAt.empty());

            const auto loaded = results.getSessionResults (sessionId, { std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}, true, true });
            expectEquals ((int) loaded.size(), 2);
            expectEquals ((int) loaded[0].m_summary.m_measurements.size(), 3);
            expectEquals (*loaded[0].m_summary.m_measurements[0].m_value, -6.02);
            expectEquals ((int) *loaded[0].m_summary.m_measurements[1].m_integerValue, 3);
            expect (! loaded[0].m_summary.m_measurements[2].m_value.has_value());
            expect (loaded[0].m_summary.m_measurements[2].m_quality == MBoxAnalysisQuality::InsufficientData);
            expect (loaded[0].m_summary.m_spectra[0].m_bins == std::vector<float> { 0.0f, 1.0f, -2.5f, 1.0e-20f, 3.25f });
            expectEquals ((int) loaded[0].m_summary.m_capturedSampleCount, 44100);

            MBoxAnalysisFrameQuery query;
            query.m_fromSample = 11025;
            query.m_limit = 2;
            int total = 0;
            const auto frames = results.getResultFrames (loaded[0].m_resultId, query, total);
            expectEquals (total, 3);
            expectEquals ((int) frames.size(), 2);
            expectEquals (*frames[0].m_measurements[0].m_value, -21.0);

            expectEquals ((int) results.getCrossTrackResults (sessionId).size(), 1);
            expectEquals ((int) results.getSessionHistory ("set", "SONG").size(), 1);
        }

        beginTest ("A failed write leaves no completed session");
        {
            MBoxAnalysisResultRepository::NewSession session;
            session.m_info.m_playlistName = "Set";
            session.m_info.m_songName = "Song";
            session.m_info.m_state = MBoxAnalysisState::Persisting;
            session.m_info.m_engineVersion = "test";
            session.m_tempoMapJson = session.m_configurationJson = session.m_processingJson = "{}";
            expect (results.createSession (session).wasOk());

            std::vector<MBoxAnalysisResult> bad (1);
            bad[0].m_tapId = 999999;   // no such session tap: the foreign key fails
            std::vector<MBoxCrossTrackAnalysisResult> none;
            expect (! results.persistResults (session.m_info.m_sessionId, bad, none, MBoxAnalysisQuality::Valid, 0, 0).wasOk());
            expect (results.getSessionInfo (session.m_info.m_sessionId)->m_state == MBoxAnalysisState::Persisting);
            expect (results.deleteSession (session.m_info.m_sessionId).wasOk());
        }

        beginTest ("Renames, copies and removals follow the songs");
        {
            expect (db.renameSong ("set", "song", "Renamed").wasOk());
            expectEquals ((int) configurations.getConfigurations ("Set", "Renamed").size(), 1);
            expectEquals ((int) results.getSessionHistory ("Set", "Renamed").size(), 1);

            expect (db.renamePlaylist ("Set", "Tour").wasOk());
            expectEquals ((int) configurations.getConfigurations ("Tour", "Renamed").size(), 1);

            expect (db.copyPlaylist ("Tour", "Tour copy").wasOk());
            const auto copies = configurations.getConfigurations ("Tour copy", "Renamed");
            expectEquals ((int) copies.size(), 1);
            expect (copies[0].m_taps[0].m_tapId != configuration.m_taps[0].m_tapId);
            expect (copies[0].m_crossTrack[0].m_sourceTapIds[0] == copies[0].m_taps[0].m_tapId);
            expectEquals ((int) results.getSessionHistory ("Tour copy", "Renamed").size(), 0);   // history isn't copied

            expect (db.deleteSong ("Tour", "Renamed").wasOk());
            expectEquals ((int) configurations.getConfigurations ("Tour", "Renamed").size(), 0);
            expect (! results.getSessionInfo (sessionId).has_value());

            // Deleting the session removed its results with it
            auto count = connection.prepare ("SELECT COUNT(*) FROM analysis_result WHERE session_id = ?;");
            count.bindAll (sessionId);
            expect (count.next() && count.getInt (0) == 0);

            expect (db.deletePlaylist ("Tour copy").wasOk());
            expectEquals ((int) configurations.getConfigurations ("Tour copy", "Renamed").size(), 0);
        }

        beginTest ("Profiles used by a configuration can't be deleted");
        {
            auto config = configuration;
            config.m_configurationId = 0;
            config.m_crossTrack.clear();

            for (auto& tap : config.m_taps)
                tap.m_tapId = 0;

            expect (configurations.saveConfiguration (config).wasOk());
            auto remove = connection.prepare ("DELETE FROM analysis_profile WHERE profile_id = ?;");
            expect (! remove.bindAll (genericId).run().wasOk());
        }

        beginTest ("No table holds audio samples");
        {
            auto tables = connection.prepare ("SELECT sql FROM sqlite_master WHERE type = 'table';");

            while (tables.next())
                expect (! tables.getString (0).containsIgnoreCase ("pcm") && ! tables.getString (0).containsIgnoreCase ("sample_data"));
        }
    }
};

static MBoxAnalysisDatabaseTests analysisDatabaseTests;
