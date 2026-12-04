#include "MBoxAnalysisDatabase.h"
#include "../Analysis/MBoxAnalysisJson.h"

#include <map>
#include <set>

namespace
{
    //==========================================================================
    // Schema version 1: every table and index (Docs/AnalysisEnginePlan.md §5.4)
    //==========================================================================
    constexpr const char* schemaVersion1 = R"SQL(
CREATE TABLE analysis_profile (
  profile_id INTEGER NOT NULL,
  version INTEGER NOT NULL,
  profile_key TEXT NOT NULL,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  instrument_type TEXT NOT NULL,
  applicable_points_json TEXT NOT NULL,
  is_builtin INTEGER NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  PRIMARY KEY (profile_id, version),
  UNIQUE (profile_key, version));

CREATE TABLE analysis_profile_algorithm (
  id INTEGER PRIMARY KEY,
  profile_id INTEGER NOT NULL,
  profile_version INTEGER NOT NULL,
  sort_order INTEGER NOT NULL,
  algorithm_type TEXT NOT NULL,
  enabled INTEGER NOT NULL,
  window_seconds REAL,
  hop_seconds REAL,
  fft_size INTEGER,
  window_function TEXT,
  parameters_json TEXT NOT NULL DEFAULT '{}',
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile (profile_id, version) ON DELETE CASCADE);

CREATE TABLE analysis_frequency_band (
  id INTEGER PRIMARY KEY,
  algorithm_configuration_id INTEGER NOT NULL REFERENCES analysis_profile_algorithm (id) ON DELETE CASCADE,
  sort_order INTEGER NOT NULL,
  name TEXT NOT NULL,
  min_frequency REAL NOT NULL,
  max_frequency REAL NOT NULL,
  CHECK (min_frequency < max_frequency));

CREATE TABLE analysis_configuration (
  id INTEGER PRIMARY KEY,
  playlist_name TEXT NOT NULL,
  song_name TEXT NOT NULL,
  name TEXT NOT NULL DEFAULT 'Default',
  start_position TEXT NOT NULL,
  end_position TEXT NOT NULL,
  enabled INTEGER NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  updated_at TEXT NOT NULL,
  UNIQUE (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE, name));

CREATE TABLE analysis_tap_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration (id) ON DELETE CASCADE,
  sort_order INTEGER NOT NULL,
  source_type TEXT NOT NULL,
  track_id INTEGER NOT NULL,
  bus INTEGER NOT NULL DEFAULT 1,
  analysis_point TEXT NOT NULL,
  instrument_type TEXT NOT NULL,
  profile_id INTEGER NOT NULL,
  profile_version INTEGER NOT NULL,
  enabled INTEGER NOT NULL,
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile (profile_id, version) ON DELETE RESTRICT,
  UNIQUE (configuration_id, source_type, track_id, bus, analysis_point));

CREATE TABLE analysis_aggregation_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration (id) ON DELETE CASCADE,
  aggregation_mode TEXT NOT NULL,
  interval_value REAL,
  interval_unit TEXT NOT NULL,
  store_scalar_measurements INTEGER NOT NULL,
  store_frequency_bands INTEGER NOT NULL,
  store_full_spectrum INTEGER NOT NULL);

CREATE TABLE analysis_cross_track_configuration (
  id INTEGER PRIMARY KEY,
  configuration_id INTEGER NOT NULL REFERENCES analysis_configuration (id) ON DELETE CASCADE,
  name TEXT NOT NULL,
  enabled INTEGER NOT NULL,
  algorithm_configuration_json TEXT NOT NULL);

CREATE TABLE analysis_cross_track_configuration_source (
  cross_track_configuration_id INTEGER NOT NULL REFERENCES analysis_cross_track_configuration (id) ON DELETE CASCADE,
  tap_configuration_id INTEGER NOT NULL REFERENCES analysis_tap_configuration (id) ON DELETE CASCADE,
  source_order INTEGER NOT NULL,
  PRIMARY KEY (cross_track_configuration_id, tap_configuration_id));

CREATE TABLE analysis_session (
  id INTEGER PRIMARY KEY,
  playlist_name TEXT NOT NULL,
  song_name TEXT NOT NULL,
  configuration_id INTEGER REFERENCES analysis_configuration (id) ON DELETE SET NULL,
  state TEXT NOT NULL,
  quality TEXT,
  start_tick INTEGER NOT NULL,
  end_tick INTEGER NOT NULL,
  start_sample INTEGER NOT NULL,
  end_sample INTEGER NOT NULL,
  sample_rate REAL NOT NULL,
  audio_block_size INTEGER NOT NULL,
  audio_graph_revision INTEGER NOT NULL,
  engine_version TEXT NOT NULL,
  tempo_map_snapshot_json TEXT NOT NULL,
  configuration_snapshot_json TEXT NOT NULL,
  processing_snapshot_json TEXT NOT NULL,
  dropped_block_count INTEGER NOT NULL DEFAULT 0,
  dropped_sample_count INTEGER NOT NULL DEFAULT 0,
  created_at TEXT NOT NULL,
  completed_at TEXT,
  error_message TEXT);

CREATE TABLE analysis_session_tap (
  id INTEGER PRIMARY KEY,
  session_id INTEGER NOT NULL REFERENCES analysis_session (id) ON DELETE CASCADE,
  original_tap_configuration_id INTEGER,
  source_type TEXT NOT NULL,
  track_id INTEGER NOT NULL,
  bus INTEGER NOT NULL,
  source_name TEXT NOT NULL,
  analysis_point TEXT NOT NULL,
  instrument_type TEXT NOT NULL,
  profile_id INTEGER NOT NULL,
  profile_version INTEGER NOT NULL,
  channel_count INTEGER NOT NULL,
  effective_latency_samples INTEGER NOT NULL,
  captured_sample_count INTEGER NOT NULL DEFAULT 0,
  processed_sample_count INTEGER NOT NULL DEFAULT 0,
  dropped_sample_count INTEGER NOT NULL DEFAULT 0,
  quality TEXT,
  profile_snapshot_json TEXT NOT NULL,
  FOREIGN KEY (profile_id, profile_version) REFERENCES analysis_profile (profile_id, version) ON DELETE RESTRICT);

CREATE TABLE analysis_session_tap_segment (
  id INTEGER PRIMARY KEY,
  session_tap_id INTEGER NOT NULL REFERENCES analysis_session_tap (id) ON DELETE CASCADE,
  start_sample INTEGER NOT NULL,
  end_sample INTEGER NOT NULL,
  bank INTEGER,
  slot INTEGER,
  profile_id INTEGER NOT NULL,
  profile_version INTEGER NOT NULL,
  effective_latency_samples INTEGER NOT NULL,
  quality TEXT);

CREATE TABLE analysis_result (
  id INTEGER PRIMARY KEY,
  session_id INTEGER NOT NULL REFERENCES analysis_session (id) ON DELETE CASCADE,
  result_type TEXT NOT NULL CHECK (result_type IN ('tap', 'crossTrack')),
  session_tap_id INTEGER REFERENCES analysis_session_tap (id) ON DELETE CASCADE,
  name TEXT NOT NULL,
  quality TEXT NOT NULL,
  CHECK ((result_type = 'tap') = (session_tap_id IS NOT NULL)));

CREATE TABLE analysis_result_source (
  result_id INTEGER NOT NULL REFERENCES analysis_result (id) ON DELETE CASCADE,
  session_tap_id INTEGER NOT NULL REFERENCES analysis_session_tap (id) ON DELETE CASCADE,
  source_order INTEGER NOT NULL,
  PRIMARY KEY (result_id, session_tap_id));

CREATE TABLE analysis_result_frame (
  id INTEGER PRIMARY KEY,
  result_id INTEGER NOT NULL REFERENCES analysis_result (id) ON DELETE CASCADE,
  frame_type TEXT NOT NULL CHECK (frame_type IN ('summary', 'frame')),
  aggregation_mode TEXT NOT NULL,
  start_sample INTEGER NOT NULL,
  end_sample INTEGER NOT NULL,
  start_tick REAL NOT NULL,
  end_tick REAL NOT NULL,
  bank INTEGER,
  slot INTEGER,
  quality TEXT NOT NULL);

CREATE TABLE analysis_measurement (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame (id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER,
  measurement_type TEXT NOT NULL,
  channel_scope TEXT NOT NULL,
  unit TEXT NOT NULL,
  value_real REAL,
  value_integer INTEGER,
  measurement_start_sample INTEGER NOT NULL,
  measurement_end_sample INTEGER NOT NULL,
  quality TEXT NOT NULL,
  CHECK (quality <> 'valid' OR value_real IS NOT NULL OR value_integer IS NOT NULL));

CREATE TABLE analysis_frequency_band_measurement (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame (id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER,
  band_id INTEGER,
  band_name TEXT NOT NULL,
  min_frequency REAL NOT NULL,
  max_frequency REAL NOT NULL,
  linear_energy REAL,
  relative_energy REAL,
  level_db REAL,
  channel_scope TEXT NOT NULL,
  quality TEXT NOT NULL);

CREATE TABLE analysis_spectrum (
  id INTEGER PRIMARY KEY,
  frame_id INTEGER NOT NULL REFERENCES analysis_result_frame (id) ON DELETE CASCADE,
  algorithm_configuration_id INTEGER,
  fft_size INTEGER NOT NULL,
  bin_count INTEGER NOT NULL,
  sample_rate REAL NOT NULL,
  frequency_resolution REAL NOT NULL,
  window_function TEXT NOT NULL,
  representation TEXT NOT NULL,
  normalization TEXT NOT NULL,
  channel_scope TEXT NOT NULL,
  measurement_start_sample INTEGER NOT NULL,
  measurement_end_sample INTEGER NOT NULL,
  encoding TEXT NOT NULL DEFAULT 'f32le',
  encoding_version INTEGER NOT NULL DEFAULT 1,
  spectrum_data BLOB NOT NULL,
  quality TEXT NOT NULL);

CREATE INDEX ix_session_song ON analysis_session (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE, created_at);
CREATE INDEX ix_session_state ON analysis_session (state);
CREATE INDEX ix_config_song ON analysis_configuration (playlist_name COLLATE NOCASE, song_name COLLATE NOCASE);
CREATE INDEX ix_tap_configuration ON analysis_tap_configuration (configuration_id);
CREATE INDEX ix_session_tap ON analysis_session_tap (session_id, source_type, track_id, analysis_point);
CREATE INDEX ix_result ON analysis_result (session_id, session_tap_id);
CREATE INDEX ix_frame ON analysis_result_frame (result_id, start_sample, end_sample);
CREATE INDEX ix_measurement ON analysis_measurement (frame_id, measurement_type);
CREATE INDEX ix_band ON analysis_frequency_band_measurement (frame_id, band_id);
CREATE INDEX ix_spectrum ON analysis_spectrum (frame_id, fft_size);
CREATE INDEX ix_profile ON analysis_profile (instrument_type, name);
CREATE INDEX ix_profile_algorithm ON analysis_profile_algorithm (profile_id, profile_version);
CREATE INDEX ix_profile_band ON analysis_frequency_band (algorithm_configuration_id);
)SQL";

    struct Migration
    {
        int m_version;
        std::function<juce::Result (MBoxSqlite::Database&)> m_apply;
    };

    // Ordered and append-only: never change a released migration, add a new one
    const std::vector<Migration>& getMigrations()
    {
        static const std::vector<Migration> migrations {
            { 1, [] (MBoxSqlite::Database& db) { return db.exec (schemaVersion1); } },
            { 2, [] (MBoxSqlite::Database& db) { return MBoxAnalysisBuiltInProfiles::seedVersion1 (db); } },
        };

        return migrations;
    }

    template <typename Enum>
    Enum enumFrom (const juce::String& text, Enum fallback)
    {
        auto value = fallback;
        fromString (text.toStdString(), value);
        return value;
    }

    juce::String pointsToJson (const std::vector<MBoxAnalysisPoint>& points)
    {
        juce::Array<juce::var> array;

        for (auto point : points)
            array.add (toString (point));

        return MBoxAnalysisJson::toCompactString (array);
    }

    std::vector<MBoxAnalysisPoint> pointsFromJson (const juce::String& json)
    {
        std::vector<MBoxAnalysisPoint> points;
        const auto parsed = juce::JSON::parse (json);

        if (const auto* array = parsed.getArray())
            for (const auto& item : *array)
                if (MBoxAnalysisPoint point; fromString (item.toString().toStdString(), point))
                    points.push_back (point);

        return points;
    }

    // " AND column IN ('a','b')" for a list of measurement types (names are known identifiers)
    juce::String typeFilter (const juce::String& column, const std::vector<MBoxMeasurementType>& types)
    {
        if (types.empty())
            return {};

        juce::StringArray names;

        for (auto type : types)
            names.add ("'" + juce::String (toString (type)) + "'");

        return " AND " + column + " IN (" + names.joinIntoString (",") + ")";
    }

    juce::Result moveAside (const juce::File& file, const juce::String& suffix)
    {
        for (const auto& extra : { juce::String(), juce::String ("-wal"), juce::String ("-shm") })
        {
            const juce::File source (file.getFullPathName() + extra);

            if (source.existsAsFile() && ! source.moveFileTo (juce::File (file.getFullPathName() + suffix + extra)))
                return juce::Result::fail ("Unable to move " + source.getFullPathName() + " aside");
        }

        return juce::Result::ok();
    }
}

//==============================================================================
// Opening and migrating
//==============================================================================
juce::Result MBoxAnalysisDatabase::open (const juce::File& file)
{
    close();
    m_file = file;
    const auto existed = file.existsAsFile() && file.getSize() > 0;

    if (const auto result = m_db.open (file); result.failed())
        return result;

    // A file that isn't a database, or a damaged one: keep it aside, start afresh
    {
        auto check = m_db.prepare ("PRAGMA quick_check;");
        const auto ok = check.next() && check.getString (0) == "ok";

        if (! ok)
        {
            check = {};
            m_db.close();
            const auto suffix = ".corrupt-" + juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S");
            juce::Logger::writeToLog ("MBoxAnalysisDatabase: " + file.getFileName() + " is damaged, moved to " + file.getFileName() + suffix);

            if (const auto result = moveAside (file, suffix); result.failed())
                return result;

            if (const auto result = m_db.open (file); result.failed())
                return result;
        }
    }

    const auto version = m_db.getUserVersion();

    if (version > schemaVersion)
    {
        m_db.close();
        return juce::Result::fail ("analysis.db was written by a newer MBox (schema " + juce::String (version)
                                   + ", this one knows " + juce::String (schemaVersion) + "): analysis is disabled");
    }

    // Before migrating an existing file, keep a copy of it
    if (existed && version > 0 && version < schemaVersion)
    {
        m_db.exec ("PRAGMA wal_checkpoint(TRUNCATE);");
        m_db.close();
        const juce::File backup (file.getFullPathName() + ".v" + juce::String (version) + ".bak");

        if (! file.copyFileTo (backup))
            return juce::Result::fail ("Unable to back up " + file.getFullPathName() + " before migrating it");

        if (const auto result = m_db.open (file); result.failed())
            return result;
    }

    if (const auto result = m_db.exec ("PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;"); result.failed())
    {
        m_db.close();
        return result;
    }

    if (const auto result = migrate (m_db); result.failed())
    {
        m_db.close();
        return juce::Result::fail ("Migrating analysis.db failed: " + result.getErrorMessage());
    }

    return MBoxAnalysisResultRepository (m_db).failUnfinishedSessions();
}

void MBoxAnalysisDatabase::close()
{
    m_db.close();
}

juce::Result MBoxAnalysisDatabase::openConnection (MBoxSqlite::Database& connection) const
{
    if (m_file == juce::File())
        return juce::Result::fail ("The analysis database isn't open");

    if (const auto result = connection.open (m_file); result.failed())
        return result;

    return connection.exec ("PRAGMA synchronous = NORMAL;");
}

juce::Result MBoxAnalysisDatabase::migrate (MBoxSqlite::Database& db, int targetVersion)
{
    const auto current = db.getUserVersion();

    if (current < 0)
        return juce::Result::fail ("Unable to read the schema version: " + db.getErrorMessage());

    for (const auto& migration : getMigrations())
    {
        if (migration.m_version <= current || migration.m_version > targetVersion)
            continue;

        MBoxSqlite::Transaction transaction (db);

        if (transaction.getBeginResult().failed())
            return transaction.getBeginResult();

        if (const auto result = migration.m_apply (db); result.failed())
            return juce::Result::fail ("migration " + juce::String (migration.m_version) + ": " + result.getErrorMessage());

        if (const auto result = db.setUserVersion (migration.m_version); result.failed())
            return result;

        if (const auto result = transaction.commit(); result.failed())
            return result;

        juce::Logger::writeToLog ("MBoxAnalysisDatabase: migrated to schema " + juce::String (migration.m_version));
    }

    return juce::Result::ok();
}

//==============================================================================
// Name maintenance
//==============================================================================
juce::Result MBoxAnalysisDatabase::renamePlaylist (const juce::String& oldName, const juce::String& newName)
{
    MBoxSqlite::Transaction transaction (m_db);

    for (const auto* table : { "analysis_configuration", "analysis_session" })
    {
        auto statement = m_db.prepare (juce::String ("UPDATE ") + table + " SET playlist_name = ? WHERE playlist_name = ? COLLATE NOCASE;");

        if (const auto result = statement.bindAll (newName, oldName).run(); result.failed())
            return result;
    }

    return transaction.commit();
}

juce::Result MBoxAnalysisDatabase::renameSong (const juce::String& playlist, const juce::String& oldName, const juce::String& newName)
{
    MBoxSqlite::Transaction transaction (m_db);

    for (const auto* table : { "analysis_configuration", "analysis_session" })
    {
        auto statement = m_db.prepare (juce::String ("UPDATE ") + table
                                       + " SET song_name = ? WHERE playlist_name = ? COLLATE NOCASE AND song_name = ? COLLATE NOCASE;");

        if (const auto result = statement.bindAll (newName, playlist, oldName).run(); result.failed())
            return result;
    }

    return transaction.commit();
}

juce::Result MBoxAnalysisDatabase::copyPlaylist (const juce::String& playlist, const juce::String& copyName)
{
    juce::StringArray songs;
    {
        auto statement = m_db.prepare ("SELECT DISTINCT song_name FROM analysis_configuration WHERE playlist_name = ? COLLATE NOCASE;");
        statement.bindAll (playlist);

        while (statement.next())
            songs.add (statement.getString (0));

        if (statement.getResult().failed())
            return statement.getResult();
    }

    MBoxAnalysisConfigurationRepository repository (m_db);

    for (const auto& song : songs)
    {
        for (auto configuration : repository.getConfigurations (playlist, song))
        {
            // New ids: the cross-track sources follow their taps by position
            std::map<std::int64_t, size_t> tapIndex;

            for (size_t i = 0; i < configuration.m_taps.size(); ++i)
                tapIndex[configuration.m_taps[i].m_tapId] = i;

            auto crossTrack = configuration.m_crossTrack;
            configuration.m_configurationId = 0;
            configuration.m_playlistName = copyName.toStdString();
            configuration.m_crossTrack.clear();

            for (auto& tap : configuration.m_taps)
                tap.m_tapId = 0;

            if (const auto result = repository.saveConfiguration (configuration); result.failed())
                return result;

            for (auto& x : crossTrack)
            {
                x.m_configurationId = 0;

                for (auto& id : x.m_sourceTapIds)
                    id = tapIndex.count (id) > 0 ? configuration.m_taps[tapIndex[id]].m_tapId : 0;
            }

            if (! crossTrack.empty())
            {
                configuration.m_crossTrack = crossTrack;

                if (const auto result = repository.saveConfiguration (configuration); result.failed())
                    return result;
            }
        }
    }

    return juce::Result::ok();
}

juce::Result MBoxAnalysisDatabase::deletePlaylist (const juce::String& playlist)
{
    MBoxSqlite::Transaction transaction (m_db);

    for (const auto* table : { "analysis_session", "analysis_configuration" })
    {
        auto statement = m_db.prepare (juce::String ("DELETE FROM ") + table + " WHERE playlist_name = ? COLLATE NOCASE;");

        if (const auto result = statement.bindAll (playlist).run(); result.failed())
            return result;
    }

    return transaction.commit();
}

juce::Result MBoxAnalysisDatabase::deleteSong (const juce::String& playlist, const juce::String& song)
{
    MBoxSqlite::Transaction transaction (m_db);

    for (const auto* table : { "analysis_session", "analysis_configuration" })
    {
        auto statement = m_db.prepare (juce::String ("DELETE FROM ") + table
                                       + " WHERE playlist_name = ? COLLATE NOCASE AND song_name = ? COLLATE NOCASE;");

        if (const auto result = statement.bindAll (playlist, song).run(); result.failed())
            return result;
    }

    return transaction.commit();
}

//==============================================================================
// Profiles
//==============================================================================
std::vector<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::query (const juce::String& where,
                                                                       const std::function<void (MBoxSqlite::Statement&)>& bind)
{
    std::vector<MBoxAnalysisProfile> profiles;
    auto statement = m_db.prepare ("SELECT profile_id, version, profile_key, name, description, instrument_type, applicable_points_json, "
                                   "is_builtin, created_at FROM analysis_profile p " + where + ";");
    bind (statement);

    while (statement.next())
    {
        MBoxAnalysisProfile profile;
        profile.m_profileId = statement.getInt64 (0);
        profile.m_version = statement.getInt (1);
        profile.m_key = statement.getStdString (2);
        profile.m_name = statement.getStdString (3);
        profile.m_description = statement.getStdString (4);
        profile.m_instrumentType = enumFrom (statement.getString (5), MBoxInstrumentType::Unknown);
        profile.m_applicableAnalysisPoints = pointsFromJson (statement.getString (6));
        profile.m_builtIn = statement.getBool (7);
        profile.m_createdAt = statement.getStdString (8);
        profiles.push_back (std::move (profile));
    }

    if (statement.getResult().failed())
        juce::Logger::writeToLog ("MBoxAnalysisProfileRepository: " + statement.getResult().getErrorMessage());

    for (auto& profile : profiles)
        loadAlgorithms (profile);

    return profiles;
}

void MBoxAnalysisProfileRepository::loadAlgorithms (MBoxAnalysisProfile& profile)
{
    auto statement = m_db.prepare ("SELECT id, algorithm_type, enabled, window_seconds, hop_seconds, fft_size, window_function, parameters_json "
                                   "FROM analysis_profile_algorithm WHERE profile_id = ? AND profile_version = ? ORDER BY sort_order;");
    statement.bindAll (profile.m_profileId, profile.m_version);

    auto bands = m_db.prepare ("SELECT id, name, min_frequency, max_frequency FROM analysis_frequency_band "
                               "WHERE algorithm_configuration_id = ? ORDER BY sort_order;");

    while (statement.next())
    {
        MBoxAnalysisAlgorithmConfiguration algorithm;
        algorithm.m_algorithmConfigurationId = statement.getInt64 (0);
        algorithm.m_algorithmType = enumFrom (statement.getString (1), MBoxAnalysisAlgorithmType::Level);
        algorithm.m_enabled = statement.getBool (2);
        algorithm.m_windowSeconds = statement.getDouble (3);
        algorithm.m_hopSeconds = statement.getDouble (4);
        algorithm.m_fftSize = statement.getInt (5);
        algorithm.m_windowFunction = enumFrom (statement.getString (6), MBoxAnalysisWindowFunction::Hann);
        MBoxAnalysisJson::parametersFromJson (juce::JSON::parse (statement.getString (7)), algorithm.m_algorithmType, algorithm.m_parameters);

        bands.reset();
        bands.bindAll (algorithm.m_algorithmConfigurationId);

        while (bands.next())
            algorithm.m_frequencyBands.push_back ({ bands.getInt64 (0), bands.getStdString (1), bands.getDouble (2), bands.getDouble (3) });

        profile.m_algorithmConfigurations.push_back (std::move (algorithm));
    }
}

std::vector<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::getProfiles()
{
    return query ("WHERE version = (SELECT MAX(version) FROM analysis_profile q WHERE q.profile_id = p.profile_id) ORDER BY profile_id",
                  [] (auto&) {});
}

std::optional<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::getProfile (std::int64_t profileId, int version)
{
    auto profiles = version > 0
        ? query ("WHERE profile_id = ? AND version = ?", [&] (auto& s) { s.bindAll (profileId, version); })
        : query ("WHERE profile_id = ? ORDER BY version DESC LIMIT 1", [&] (auto& s) { s.bindAll (profileId); });

    return profiles.empty() ? std::nullopt : std::optional<MBoxAnalysisProfile> (std::move (profiles.front()));
}

std::optional<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::getProfileByKey (const juce::String& key, int version)
{
    auto profiles = version > 0
        ? query ("WHERE profile_key = ? AND version = ?", [&] (auto& s) { s.bindAll (key, version); })
        : query ("WHERE profile_key = ? ORDER BY version DESC LIMIT 1", [&] (auto& s) { s.bindAll (key); });

    return profiles.empty() ? std::nullopt : std::optional<MBoxAnalysisProfile> (std::move (profiles.front()));
}

std::vector<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::getProfilesByInstrumentType (MBoxInstrumentType type)
{
    std::vector<MBoxAnalysisProfile> result;

    for (auto& profile : getProfiles())
        if (profile.m_instrumentType == type)
            result.push_back (std::move (profile));

    return result;
}

std::vector<MBoxAnalysisProfile> MBoxAnalysisProfileRepository::getApplicableProfiles (MBoxInstrumentType type, MBoxAnalysisPoint point)
{
    std::vector<MBoxAnalysisProfile> matching, others;

    for (auto& profile : getProfiles())
    {
        const auto& points = profile.m_applicableAnalysisPoints;

        if (std::find (points.begin(), points.end(), point) == points.end())
            continue;

        (profile.m_instrumentType == type ? matching : others).push_back (std::move (profile));
    }

    matching.insert (matching.end(), std::make_move_iterator (others.begin()), std::make_move_iterator (others.end()));
    return matching;
}

std::int64_t MBoxAnalysisProfileRepository::findDefaultProfileId (MBoxInstrumentType type, MBoxAnalysisPoint point)
{
    const auto profiles = getProfiles();

    auto find = [&] (auto&& predicate) -> std::int64_t
    {
        for (const auto& profile : profiles)
        {
            const auto& points = profile.m_applicableAnalysisPoints;

            if (profile.m_builtIn && std::find (points.begin(), points.end(), point) != points.end() && predicate (profile))
                return profile.m_profileId;
        }

        return 0;
    };

    if (const auto id = find ([&] (const auto& p) { return p.m_instrumentType == type && type != MBoxInstrumentType::Unknown; }))
        return id;

    // A DI input of a guitar or bass of any kind: the family's DI profile
    if (point == MBoxAnalysisPoint::DIInput)
    {
        const auto guitar = type == MBoxInstrumentType::CleanGuitar || type == MBoxInstrumentType::DistortedGuitar;

        if (const auto id = find ([&] (const auto& p) { return guitar && p.m_instrumentType == MBoxInstrumentType::Guitar; }))
            return id;
    }

    if (point == MBoxAnalysisPoint::PostMasterInserts)
        if (const auto id = find ([] (const auto& p) { return p.m_instrumentType == MBoxInstrumentType::MixBus; }))
            return id;

    if (const auto generic = getProfileByKey ("builtin.generic"))
        return generic->m_profileId;

    return profiles.empty() ? 0 : profiles.front().m_profileId;
}

juce::Result MBoxAnalysisProfileRepository::insertProfile (MBoxAnalysisProfile& profile)
{
    if (profile.m_createdAt.empty())
        profile.m_createdAt = MBoxSqlite::nowUtc().toStdString();

    auto statement = m_db.prepare ("INSERT INTO analysis_profile (profile_id, version, profile_key, name, description, instrument_type, "
                                   "applicable_points_json, is_builtin, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);");
    statement.bindAll (profile.m_profileId, profile.m_version, profile.m_key, profile.m_name, profile.m_description,
                       toString (profile.m_instrumentType), pointsToJson (profile.m_applicableAnalysisPoints),
                       profile.m_builtIn, profile.m_createdAt);

    if (const auto result = statement.run(); result.failed())
        return result;

    auto algorithmStatement = m_db.prepare ("INSERT INTO analysis_profile_algorithm (profile_id, profile_version, sort_order, algorithm_type, "
                                            "enabled, window_seconds, hop_seconds, fft_size, window_function, parameters_json) "
                                            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    auto bandStatement = m_db.prepare ("INSERT INTO analysis_frequency_band (algorithm_configuration_id, sort_order, name, min_frequency, max_frequency) "
                                       "VALUES (?, ?, ?, ?, ?);");
    int order = 0;

    for (auto& algorithm : profile.m_algorithmConfigurations)
    {
        algorithmStatement.reset();
        algorithmStatement.bindAll (profile.m_profileId, profile.m_version, order++, toString (algorithm.m_algorithmType),
                                    algorithm.m_enabled, algorithm.m_windowSeconds, algorithm.m_hopSeconds, algorithm.m_fftSize,
                                    toString (algorithm.m_windowFunction),
                                    MBoxAnalysisJson::toCompactString (MBoxAnalysisJson::toJson (algorithm.m_parameters, algorithm.m_algorithmType)));

        if (const auto result = algorithmStatement.run(); result.failed())
            return result;

        algorithm.m_algorithmConfigurationId = m_db.getLastInsertId();
        int bandOrder = 0;

        for (auto& band : algorithm.m_frequencyBands)
        {
            bandStatement.reset();
            bandStatement.bindAll (algorithm.m_algorithmConfigurationId, bandOrder++, band.m_name, band.m_minFrequency, band.m_maxFrequency);

            if (const auto result = bandStatement.run(); result.failed())
                return result;

            band.m_bandId = m_db.getLastInsertId();
        }
    }

    return juce::Result::ok();
}

juce::Result MBoxAnalysisProfileRepository::createProfile (MBoxAnalysisProfile& profile, double sampleRate)
{
    if (const auto result = MBoxAnalysisJson::validate (profile, sampleRate); result.failed())
        return result;

    MBoxSqlite::Transaction transaction (m_db);
    auto next = m_db.prepare ("SELECT MAX(999, IFNULL(MAX(profile_id), 0)) + 1 FROM analysis_profile;");

    if (! next.next())
        return next.getResult();

    profile.m_profileId = next.getInt64 (0);
    profile.m_version = 1;
    profile.m_key = "user." + std::to_string (profile.m_profileId);
    profile.m_builtIn = false;
    profile.m_createdAt.clear();

    if (const auto result = insertProfile (profile); result.failed())
        return result;

    return transaction.commit();
}

juce::Result MBoxAnalysisProfileRepository::createProfileVersion (MBoxAnalysisProfile& profile, double sampleRate)
{
    if (const auto result = MBoxAnalysisJson::validate (profile, sampleRate); result.failed())
        return result;

    const auto latest = getProfile (profile.m_profileId);

    if (! latest.has_value())
        return juce::Result::fail ("No profile " + juce::String (profile.m_profileId));

    MBoxSqlite::Transaction transaction (m_db);
    profile.m_version = latest->m_version + 1;
    profile.m_key = latest->m_key;
    profile.m_builtIn = false;
    profile.m_createdAt.clear();

    if (const auto result = insertProfile (profile); result.failed())
        return result;

    return transaction.commit();
}

//==============================================================================
// Configurations
//==============================================================================
std::vector<MBoxAnalysisConfiguration> MBoxAnalysisConfigurationRepository::getConfigurations (const juce::String& playlist,
                                                                                               const juce::String& song)
{
    std::vector<std::int64_t> ids;
    auto statement = m_db.prepare ("SELECT id FROM analysis_configuration WHERE playlist_name = ? COLLATE NOCASE "
                                   "AND song_name = ? COLLATE NOCASE ORDER BY id;");
    statement.bindAll (playlist, song);

    while (statement.next())
        ids.push_back (statement.getInt64 (0));

    std::vector<MBoxAnalysisConfiguration> configurations;

    for (auto id : ids)
        if (auto configuration = getConfiguration (id))
            configurations.push_back (std::move (*configuration));

    return configurations;
}

std::optional<MBoxAnalysisConfiguration> MBoxAnalysisConfigurationRepository::getConfiguration (std::int64_t configurationId)
{
    auto statement = m_db.prepare ("SELECT id, playlist_name, song_name, name, start_position, end_position, enabled, created_at, updated_at "
                                   "FROM analysis_configuration WHERE id = ?;");
    statement.bindAll (configurationId);

    if (! statement.next())
        return std::nullopt;

    MBoxAnalysisConfiguration c;
    c.m_configurationId = statement.getInt64 (0);
    c.m_playlistName = statement.getStdString (1);
    c.m_songName = statement.getStdString (2);
    c.m_name = statement.getStdString (3);
    c.m_start = statement.getStdString (4);
    c.m_end = statement.getStdString (5);
    c.m_enabled = statement.getBool (6);
    c.m_createdAt = statement.getStdString (7);
    c.m_updatedAt = statement.getStdString (8);

    auto taps = m_db.prepare ("SELECT id, source_type, track_id, bus, analysis_point, instrument_type, profile_id, profile_version, enabled "
                              "FROM analysis_tap_configuration WHERE configuration_id = ? ORDER BY sort_order, id;");
    taps.bindAll (configurationId);

    while (taps.next())
    {
        MBoxAnalysisTapConfiguration tap;
        tap.m_tapId = taps.getInt64 (0);
        tap.m_sourceType = enumFrom (taps.getString (1), MBoxAnalysisSourceType::PhysicalTrack);
        tap.m_trackId = taps.getInt (2);
        tap.m_bus = taps.getInt (3);
        tap.m_analysisPoint = enumFrom (taps.getString (4), MBoxAnalysisPoint::DIInput);
        tap.m_instrumentType = enumFrom (taps.getString (5), MBoxInstrumentType::Unknown);
        tap.m_profileId = taps.getInt64 (6);
        tap.m_profileVersion = taps.getInt (7);
        tap.m_enabled = taps.getBool (8);
        c.m_taps.push_back (tap);
    }

    auto aggregations = m_db.prepare ("SELECT aggregation_mode, interval_value, interval_unit, store_scalar_measurements, store_frequency_bands, "
                                      "store_full_spectrum FROM analysis_aggregation_configuration WHERE configuration_id = ? ORDER BY id;");
    aggregations.bindAll (configurationId);

    while (aggregations.next())
    {
        MBoxAnalysisAggregationConfiguration a;
        a.m_mode = enumFrom (aggregations.getString (0), MBoxAnalysisAggregationMode::CompleteRange);
        a.m_interval = aggregations.getDouble (1);
        a.m_unit = enumFrom (aggregations.getString (2), MBoxAggregationUnit::None);
        a.m_storeScalarMeasurements = aggregations.getBool (3);
        a.m_storeFrequencyBands = aggregations.getBool (4);
        a.m_storeFullSpectrum = aggregations.getBool (5);
        c.m_aggregations.push_back (a);
    }

    auto crossTrack = m_db.prepare ("SELECT id, name, enabled, algorithm_configuration_json FROM analysis_cross_track_configuration "
                                    "WHERE configuration_id = ? ORDER BY id;");
    crossTrack.bindAll (configurationId);
    auto sources = m_db.prepare ("SELECT tap_configuration_id FROM analysis_cross_track_configuration_source "
                                 "WHERE cross_track_configuration_id = ? ORDER BY source_order;");

    while (crossTrack.next())
    {
        MBoxCrossTrackAnalysisConfiguration x;
        x.m_configurationId = crossTrack.getInt64 (0);
        x.m_name = crossTrack.getStdString (1);
        x.m_enabled = crossTrack.getBool (2);

        if (const auto* algorithms = juce::JSON::parse (crossTrack.getString (3)).getArray())
        {
            for (const auto& item : *algorithms)
            {
                MBoxAnalysisAlgorithmConfiguration algorithm;

                if (MBoxAnalysisJson::fromJson (item, algorithm).wasOk())
                    x.m_algorithmConfigurations.push_back (std::move (algorithm));
            }
        }

        sources.reset();
        sources.bindAll (x.m_configurationId);

        while (sources.next())
            x.m_sourceTapIds.push_back (sources.getInt64 (0));

        c.m_crossTrack.push_back (std::move (x));
    }

    return c;
}

juce::Result MBoxAnalysisConfigurationRepository::saveConfiguration (MBoxAnalysisConfiguration& c)
{
    MBoxSqlite::Transaction transaction (m_db);

    if (transaction.getBeginResult().failed())
        return transaction.getBeginResult();

    const auto now = MBoxSqlite::nowUtc();

    if (c.m_configurationId == 0)
    {
        auto insert = m_db.prepare ("INSERT INTO analysis_configuration (playlist_name, song_name, name, start_position, end_position, enabled, "
                                    "created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?);");
        insert.bindAll (c.m_playlistName, c.m_songName, c.m_name, c.m_start, c.m_end, c.m_enabled, now, now);

        if (const auto result = insert.run(); result.failed())
            return result;

        c.m_configurationId = m_db.getLastInsertId();
        c.m_createdAt = now.toStdString();
    }
    else
    {
        auto update = m_db.prepare ("UPDATE analysis_configuration SET playlist_name = ?, song_name = ?, name = ?, start_position = ?, "
                                    "end_position = ?, enabled = ?, updated_at = ? WHERE id = ?;");
        update.bindAll (c.m_playlistName, c.m_songName, c.m_name, c.m_start, c.m_end, c.m_enabled, now, c.m_configurationId);

        if (const auto result = update.run(); result.failed())
            return result;

        if (m_db.getChanges() == 0)
            return juce::Result::fail ("No analysis configuration " + juce::String (c.m_configurationId));
    }

    c.m_updatedAt = now.toStdString();

    // Taps: kept by id, so their ids stay stable
    std::set<std::int64_t> existing;
    {
        auto select = m_db.prepare ("SELECT id FROM analysis_tap_configuration WHERE configuration_id = ?;");
        select.bindAll (c.m_configurationId);

        while (select.next())
            existing.insert (select.getInt64 (0));
    }

    std::set<std::int64_t> kept;
    auto latestVersion = m_db.prepare ("SELECT MAX(version) FROM analysis_profile WHERE profile_id = ?;");
    int order = 0;

    for (auto& tap : c.m_taps)
    {
        if (tap.m_profileId == 0)
            return juce::Result::fail ("A tap has no profile");

        if (tap.m_profileVersion == 0)
        {
            latestVersion.reset();
            latestVersion.bindAll (tap.m_profileId);

            if (! latestVersion.next() || latestVersion.isNull (0))
                return juce::Result::fail ("No profile " + juce::String (tap.m_profileId));

            tap.m_profileVersion = latestVersion.getInt (0);
        }

        if (tap.m_bus < 1 || tap.m_bus > 3)
            return juce::Result::fail ("Mix bus " + juce::String (tap.m_bus) + " doesn't exist");

        if (tap.m_tapId != 0 && existing.count (tap.m_tapId) > 0)
        {
            auto update = m_db.prepare ("UPDATE analysis_tap_configuration SET sort_order = ?, source_type = ?, track_id = ?, bus = ?, "
                                        "analysis_point = ?, instrument_type = ?, profile_id = ?, profile_version = ?, enabled = ? WHERE id = ?;");
            update.bindAll (order++, toString (tap.m_sourceType), tap.m_trackId, tap.m_bus, toString (tap.m_analysisPoint),
                            toString (tap.m_instrumentType), tap.m_profileId, tap.m_profileVersion, tap.m_enabled, tap.m_tapId);

            if (const auto result = update.run(); result.failed())
                return result;
        }
        else
        {
            auto insert = m_db.prepare ("INSERT INTO analysis_tap_configuration (configuration_id, sort_order, source_type, track_id, bus, "
                                        "analysis_point, instrument_type, profile_id, profile_version, enabled) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
            insert.bindAll (c.m_configurationId, order++, toString (tap.m_sourceType), tap.m_trackId, tap.m_bus,
                             toString (tap.m_analysisPoint), toString (tap.m_instrumentType), tap.m_profileId, tap.m_profileVersion,
                             tap.m_enabled);

            if (const auto result = insert.run(); result.failed())
                return juce::Result::fail ("Tap " + juce::String (toString (tap.m_analysisPoint)) + " of track "
                                           + juce::String (tap.m_trackId) + ": " + result.getErrorMessage());

            tap.m_tapId = m_db.getLastInsertId();
        }

        kept.insert (tap.m_tapId);
    }

    for (auto id : existing)
    {
        if (kept.count (id) == 0)
        {
            auto remove = m_db.prepare ("DELETE FROM analysis_tap_configuration WHERE id = ?;");

            if (const auto result = remove.bindAll (id).run(); result.failed())
                return result;
        }
    }

    // Aggregations and cross-track analyses are replaced
    for (const auto* table : { "analysis_aggregation_configuration", "analysis_cross_track_configuration" })
    {
        auto remove = m_db.prepare (juce::String ("DELETE FROM ") + table + " WHERE configuration_id = ?;");

        if (const auto result = remove.bindAll (c.m_configurationId).run(); result.failed())
            return result;
    }

    for (const auto& a : c.m_aggregations)
    {
        auto insert = m_db.prepare ("INSERT INTO analysis_aggregation_configuration (configuration_id, aggregation_mode, interval_value, "
                                    "interval_unit, store_scalar_measurements, store_frequency_bands, store_full_spectrum) "
                                    "VALUES (?, ?, ?, ?, ?, ?, ?);");
        insert.bindAll (c.m_configurationId, toString (a.m_mode), a.m_interval, toString (a.m_unit),
                        a.m_storeScalarMeasurements, a.m_storeFrequencyBands, a.m_storeFullSpectrum);

        if (const auto result = insert.run(); result.failed())
            return result;
    }

    for (auto& x : c.m_crossTrack)
    {
        juce::Array<juce::var> algorithms;

        for (const auto& algorithm : x.m_algorithmConfigurations)
            algorithms.add (MBoxAnalysisJson::toJson (algorithm));

        auto insert = m_db.prepare ("INSERT INTO analysis_cross_track_configuration (configuration_id, name, enabled, "
                                    "algorithm_configuration_json) VALUES (?, ?, ?, ?);");
        insert.bindAll (c.m_configurationId, x.m_name, x.m_enabled, MBoxAnalysisJson::toCompactString (algorithms));

        if (const auto result = insert.run(); result.failed())
            return result;

        x.m_configurationId = m_db.getLastInsertId();
        int sourceOrder = 0;

        for (auto tapId : x.m_sourceTapIds)
        {
            if (kept.count (tapId) == 0)
                return juce::Result::fail ("Cross-track analysis " + juce::String (x.m_name) + ": tap " + juce::String (tapId)
                                           + " isn't in this configuration");

            auto source = m_db.prepare ("INSERT INTO analysis_cross_track_configuration_source (cross_track_configuration_id, "
                                        "tap_configuration_id, source_order) VALUES (?, ?, ?);");

            if (const auto result = source.bindAll (x.m_configurationId, tapId, sourceOrder++).run(); result.failed())
                return result;
        }
    }

    return transaction.commit();
}

juce::Result MBoxAnalysisConfigurationRepository::deleteConfiguration (std::int64_t configurationId)
{
    auto statement = m_db.prepare ("DELETE FROM analysis_configuration WHERE id = ?;");
    return statement.bindAll (configurationId).run();
}

//==============================================================================
// Sessions and results
//==============================================================================
namespace
{
    constexpr const char* sessionColumns =
        "id, playlist_name, song_name, IFNULL(configuration_id, 0), state, IFNULL(quality, 'valid'), start_tick, end_tick, start_sample, "
        "end_sample, sample_rate, audio_block_size, audio_graph_revision, engine_version, dropped_block_count, dropped_sample_count, "
        "created_at, IFNULL(completed_at, ''), IFNULL(error_message, '')";

    // Writes frames with statements prepared once per batch
    struct FrameWriter
    {
        explicit FrameWriter (MBoxSqlite::Database& db)
            : m_db (db),
              m_frame (db.prepare ("INSERT INTO analysis_result_frame (result_id, frame_type, aggregation_mode, start_sample, end_sample, "
                                   "start_tick, end_tick, bank, slot, quality) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);")),
              m_measurement (db.prepare ("INSERT INTO analysis_measurement (frame_id, algorithm_configuration_id, measurement_type, "
                                         "channel_scope, unit, value_real, value_integer, measurement_start_sample, measurement_end_sample, "
                                         "quality) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);")),
              m_band (db.prepare ("INSERT INTO analysis_frequency_band_measurement (frame_id, algorithm_configuration_id, band_id, band_name, "
                                  "min_frequency, max_frequency, linear_energy, relative_energy, level_db, channel_scope, quality) "
                                  "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);")),
              m_spectrum (db.prepare ("INSERT INTO analysis_spectrum (frame_id, algorithm_configuration_id, fft_size, bin_count, sample_rate, "
                                      "frequency_resolution, window_function, representation, normalization, channel_scope, "
                                      "measurement_start_sample, measurement_end_sample, encoding, encoding_version, spectrum_data, quality) "
                                      "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'amplitudeCorrected', ?, ?, ?, 'f32le', 1, ?, ?);"))
        {
        }

        juce::Result write (std::int64_t resultId, bool summary, MBoxAnalysisAggregationMode mode, std::int64_t startSample,
                            std::int64_t endSample, double startTick, double endTick, int bank, int slot, MBoxAnalysisQuality quality,
                            const std::vector<MBoxMeasurement>& measurements, const std::vector<MBoxFrequencyBandMeasurement>& bands,
                            std::vector<MBoxSpectrumMeasurement>& spectra, std::int64_t& frameId)
        {
            m_frame.reset();
            m_frame.bindAll (resultId, summary ? "summary" : "frame", toString (mode), startSample, endSample, startTick, endTick);

            if (bank > 0)
                m_frame.bind (8, bank).bind (9, slot);
            else
                m_frame.bindNull (8).bindNull (9);

            m_frame.bind (10, toString (quality));

            if (const auto result = m_frame.run(); result.failed())
                return result;

            frameId = m_db.getLastInsertId();

            for (const auto& m : measurements)
            {
                m_measurement.reset();
                m_measurement.bindAll (frameId, m.m_algorithmConfigurationId, toString (m.m_measurementType), toString (m.m_channelScope),
                                       toString (m.m_unit), m.m_value, m.m_integerValue, m.m_measurementStartSample,
                                       m.m_measurementEndSample, toString (m.m_quality));

                if (const auto result = m_measurement.run(); result.failed())
                    return juce::Result::fail (juce::String (toString (m.m_measurementType)) + ": " + result.getErrorMessage());
            }

            for (const auto& b : bands)
            {
                m_band.reset();
                m_band.bindAll (frameId, b.m_algorithmConfigurationId, b.m_bandId, b.m_name, b.m_minFrequency, b.m_maxFrequency,
                                b.m_linearEnergy, b.m_relativeEnergy, b.m_levelDb, toString (b.m_channelScope), toString (b.m_quality));

                if (const auto result = m_band.run(); result.failed())
                    return result;
            }

            for (auto& s : spectra)
            {
                m_spectrum.reset();
                m_spectrum.bindAll (frameId, s.m_algorithmConfigurationId, s.m_fftSize, (int) s.m_bins.size(), s.m_sampleRate,
                                    s.m_frequencyResolution, toString (s.m_windowFunction), toString (s.m_representation),
                                    toString (s.m_channelScope), s.m_measurementStartSample, s.m_measurementEndSample,
                                    MBoxAnalysisJson::binsToBlob (s.m_bins), toString (s.m_quality));

                if (const auto result = m_spectrum.run(); result.failed())
                    return result;

                s.m_spectrumId = m_db.getLastInsertId();
            }

            return juce::Result::ok();
        }

        juce::Result writeResult (std::int64_t resultId, MBoxAnalysisSummary& summary, std::vector<MBoxAnalysisFrame>& frames)
        {
            if (const auto result = write (resultId, true, MBoxAnalysisAggregationMode::CompleteRange, summary.m_startSample,
                                           summary.m_endSample, (double) summary.m_startTick, (double) summary.m_endTick, 0, 0,
                                           MBoxAnalysisQuality::Valid, summary.m_measurements, summary.m_frequencyBands,
                                           summary.m_spectra, summary.m_frameId);
                result.failed())
                return result;

            for (auto& frame : frames)
                if (const auto result = write (resultId, false, frame.m_aggregationMode, frame.m_startSample, frame.m_endSample,
                                               frame.m_startTick, frame.m_endTick, frame.m_bank, frame.m_slot, frame.m_quality,
                                               frame.m_measurements, frame.m_frequencyBands, frame.m_spectra, frame.m_frameId);
                    result.failed())
                    return result;

            return juce::Result::ok();
        }

        MBoxSqlite::Database& m_db;
        MBoxSqlite::Statement m_frame, m_measurement, m_band, m_spectrum;
    };
}

MBoxAnalysisSessionInfo MBoxAnalysisResultRepository::readSession (MBoxSqlite::Statement& s)
{
    MBoxAnalysisSessionInfo info;
    info.m_sessionId = s.getInt64 (0);
    info.m_playlistName = s.getStdString (1);
    info.m_songName = s.getStdString (2);
    info.m_configurationId = s.getInt64 (3);
    info.m_state = enumFrom (s.getString (4), MBoxAnalysisState::Failed);
    info.m_quality = enumFrom (s.getString (5), MBoxAnalysisQuality::Valid);
    info.m_startTick = s.getInt64 (6);
    info.m_endTick = s.getInt64 (7);
    info.m_startSample = s.getInt64 (8);
    info.m_endSample = s.getInt64 (9);
    info.m_sampleRate = s.getDouble (10);
    info.m_audioBlockSize = s.getInt (11);
    info.m_audioGraphRevision = (std::uint64_t) s.getInt64 (12);
    info.m_engineVersion = s.getStdString (13);
    info.m_droppedBlockCount = (std::uint64_t) s.getInt64 (14);
    info.m_droppedSampleCount = (std::uint64_t) s.getInt64 (15);
    info.m_createdAt = s.getStdString (16);
    info.m_completedAt = s.getStdString (17);
    info.m_errorMessage = s.getStdString (18);
    return info;
}

juce::Result MBoxAnalysisResultRepository::createSession (NewSession& session)
{
    MBoxSqlite::Transaction transaction (m_db);

    if (transaction.getBeginResult().failed())
        return transaction.getBeginResult();

    auto& info = session.m_info;

    if (info.m_createdAt.empty())
        info.m_createdAt = MBoxSqlite::nowUtc().toStdString();

    auto insert = m_db.prepare ("INSERT INTO analysis_session (playlist_name, song_name, configuration_id, state, quality, start_tick, end_tick, "
                                "start_sample, end_sample, sample_rate, audio_block_size, audio_graph_revision, engine_version, "
                                "tempo_map_snapshot_json, configuration_snapshot_json, processing_snapshot_json, created_at) "
                                "VALUES (?, ?, ?, ?, NULL, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    insert.bindAll (info.m_playlistName, info.m_songName, info.m_configurationId, toString (info.m_state),
                    info.m_startTick, info.m_endTick, info.m_startSample, info.m_endSample, info.m_sampleRate, info.m_audioBlockSize,
                    (std::int64_t) info.m_audioGraphRevision, info.m_engineVersion, session.m_tempoMapJson,
                    session.m_configurationJson, session.m_processingJson, info.m_createdAt);

    if (info.m_configurationId == 0)
        insert.bindNull (3);

    if (const auto result = insert.run(); result.failed())
        return result;

    info.m_sessionId = m_db.getLastInsertId();

    auto tapInsert = m_db.prepare ("INSERT INTO analysis_session_tap (session_id, original_tap_configuration_id, source_type, track_id, bus, "
                                   "source_name, analysis_point, instrument_type, profile_id, profile_version, channel_count, "
                                   "effective_latency_samples, profile_snapshot_json) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    auto segmentInsert = m_db.prepare ("INSERT INTO analysis_session_tap_segment (session_tap_id, start_sample, end_sample, profile_id, "
                                       "profile_version, effective_latency_samples) VALUES (?, ?, ?, ?, ?, ?);");

    for (auto& tap : session.m_taps)
    {
        tapInsert.reset();
        tapInsert.bindAll (info.m_sessionId, tap.m_tap.m_tapId, toString (tap.m_tap.m_sourceType), tap.m_tap.m_trackId, tap.m_tap.m_bus,
                           tap.m_sourceName, toString (tap.m_tap.m_analysisPoint), toString (tap.m_tap.m_instrumentType),
                           tap.m_tap.m_profileId, tap.m_tap.m_profileVersion, tap.m_channelCount, tap.m_effectiveLatencySamples,
                           tap.m_profileSnapshotJson);

        if (tap.m_tap.m_tapId == 0)
            tapInsert.bindNull (2);

        if (const auto result = tapInsert.run(); result.failed())
            return result;

        tap.m_sessionTapId = m_db.getLastInsertId();

        // One segment per tap for now (bank-slot segments are frames' bank/slot)
        segmentInsert.reset();
        segmentInsert.bindAll (tap.m_sessionTapId, info.m_startSample, info.m_endSample, tap.m_tap.m_profileId,
                               tap.m_tap.m_profileVersion, tap.m_effectiveLatencySamples);

        if (const auto result = segmentInsert.run(); result.failed())
            return result;
    }

    return transaction.commit();
}

juce::Result MBoxAnalysisResultRepository::updateSessionState (std::int64_t sessionId, MBoxAnalysisState state, MBoxAnalysisQuality quality,
                                                               const juce::String& error, std::uint64_t droppedBlocks,
                                                               std::uint64_t droppedSamples)
{
    const auto terminal = state == MBoxAnalysisState::Completed || state == MBoxAnalysisState::Cancelled || state == MBoxAnalysisState::Failed;
    auto statement = m_db.prepare ("UPDATE analysis_session SET state = ?, quality = ?, error_message = ?, dropped_block_count = ?, "
                                   "dropped_sample_count = ?, completed_at = ? WHERE id = ?;");
    statement.bindAll (toString (state), toString (quality), error, (std::int64_t) droppedBlocks, (std::int64_t) droppedSamples,
                       terminal ? MBoxSqlite::nowUtc() : juce::String(), sessionId);

    if (! terminal)
        statement.bindNull (6);

    if (error.isEmpty())
        statement.bindNull (3);

    return statement.run();
}

juce::Result MBoxAnalysisResultRepository::persistResults (std::int64_t sessionId, std::vector<MBoxAnalysisResult>& results,
                                                           std::vector<MBoxCrossTrackAnalysisResult>& crossTrack,
                                                           MBoxAnalysisQuality quality, std::uint64_t droppedBlocks,
                                                           std::uint64_t droppedSamples,
                                                           std::optional<std::pair<std::int64_t, std::int64_t>> stoppedEnd)
{
    MBoxSqlite::Transaction transaction (m_db);

    if (transaction.getBeginResult().failed())
        return transaction.getBeginResult();

    FrameWriter writer (m_db);
    auto resultInsert = m_db.prepare ("INSERT INTO analysis_result (session_id, result_type, session_tap_id, name, quality) VALUES (?, ?, ?, ?, ?);");
    auto tapUpdate = m_db.prepare ("UPDATE analysis_session_tap SET captured_sample_count = ?, processed_sample_count = ?, "
                                   "dropped_sample_count = ?, quality = ? WHERE id = ? AND session_id = ?;");
    auto sourceInsert = m_db.prepare ("INSERT INTO analysis_result_source (result_id, session_tap_id, source_order) VALUES (?, ?, ?);");

    for (auto& r : results)
    {
        resultInsert.reset();
        resultInsert.bindAll (sessionId, "tap", r.m_tapId, r.m_sourceName + " / " + toString (r.m_analysisPoint), toString (r.m_quality));

        if (const auto result = resultInsert.run(); result.failed())
            return result;

        r.m_resultId = m_db.getLastInsertId();
        r.m_sessionId = sessionId;

        if (const auto result = writer.writeResult (r.m_resultId, r.m_summary, r.m_frames); result.failed())
            return result;

        tapUpdate.reset();
        tapUpdate.bindAll ((std::int64_t) r.m_summary.m_capturedSampleCount, (std::int64_t) r.m_summary.m_processedSampleCount,
                           (std::int64_t) r.m_summary.m_droppedSampleCount, toString (r.m_quality), r.m_tapId, sessionId);

        if (const auto result = tapUpdate.run(); result.failed())
            return result;
    }

    for (auto& x : crossTrack)
    {
        resultInsert.reset();
        resultInsert.bindAll (sessionId, "crossTrack", (std::int64_t) 0, x.m_name, toString (x.m_quality));
        resultInsert.bindNull (3);

        if (const auto result = resultInsert.run(); result.failed())
            return result;

        x.m_resultId = m_db.getLastInsertId();
        x.m_sessionId = sessionId;
        int order = 0;

        for (auto tapId : x.m_sourceTapIds)
        {
            sourceInsert.reset();

            if (const auto result = sourceInsert.bindAll (x.m_resultId, tapId, order++).run(); result.failed())
                return result;
        }

        if (const auto result = writer.writeResult (x.m_resultId, x.m_summary, x.m_frames); result.failed())
            return result;
    }

    if (stoppedEnd.has_value())
    {
        auto update = m_db.prepare ("UPDATE analysis_session SET end_sample = ?, end_tick = ? WHERE id = ?;");

        if (const auto result = update.bindAll (stoppedEnd->first, stoppedEnd->second, sessionId).run(); result.failed())
            return result;
    }

    if (const auto result = updateSessionState (sessionId, MBoxAnalysisState::Completed, quality, {}, droppedBlocks, droppedSamples);
        result.failed())
        return result;

    return transaction.commit();
}

std::optional<MBoxAnalysisSessionInfo> MBoxAnalysisResultRepository::getSessionInfo (std::int64_t sessionId)
{
    auto statement = m_db.prepare (juce::String ("SELECT ") + sessionColumns + " FROM analysis_session WHERE id = ?;");
    statement.bindAll (sessionId);

    if (! statement.next())
        return std::nullopt;

    return readSession (statement);
}

std::vector<MBoxAnalysisSessionInfo> MBoxAnalysisResultRepository::getSessionHistory (const juce::String& playlist, const juce::String& song)
{
    std::vector<MBoxAnalysisSessionInfo> sessions;
    auto statement = m_db.prepare (juce::String ("SELECT ") + sessionColumns
                                   + " FROM analysis_session WHERE playlist_name = ? COLLATE NOCASE AND song_name = ? COLLATE NOCASE "
                                     "ORDER BY id DESC;");
    statement.bindAll (playlist, song);

    while (statement.next())
        sessions.push_back (readSession (statement));

    return sessions;
}

void MBoxAnalysisResultRepository::loadFrameContents (std::int64_t frameId, const std::vector<MBoxMeasurementType>& types, bool bands,
                                                      bool spectra, std::vector<MBoxMeasurement>& measurements,
                                                      std::vector<MBoxFrequencyBandMeasurement>& bandList,
                                                      std::vector<MBoxSpectrumMeasurement>& spectrumList)
{
    auto m = m_db.prepare ("SELECT measurement_type, IFNULL(algorithm_configuration_id, 0), unit, channel_scope, value_real, value_integer, "
                           "measurement_start_sample, measurement_end_sample, quality FROM analysis_measurement WHERE frame_id = ?"
                           + typeFilter ("measurement_type", types) + " ORDER BY id;");
    m.bindAll (frameId);

    while (m.next())
    {
        MBoxMeasurement measurement;
        measurement.m_measurementType = enumFrom (m.getString (0), MBoxMeasurementType::SamplePeak);
        measurement.m_algorithmConfigurationId = m.getInt64 (1);
        measurement.m_unit = enumFrom (m.getString (2), MBoxMeasurementUnit::Dbfs);
        measurement.m_channelScope = enumFrom (m.getString (3), MBoxChannelScope::Mono);
        measurement.m_value = m.getOptionalDouble (4);
        measurement.m_integerValue = m.getOptionalInt64 (5);
        measurement.m_measurementStartSample = m.getInt64 (6);
        measurement.m_measurementEndSample = m.getInt64 (7);
        measurement.m_quality = enumFrom (m.getString (8), MBoxAnalysisQuality::Invalid);
        measurements.push_back (measurement);
    }

    if (bands)
    {
        auto b = m_db.prepare ("SELECT IFNULL(algorithm_configuration_id, 0), IFNULL(band_id, 0), band_name, min_frequency, max_frequency, "
                               "linear_energy, relative_energy, level_db, channel_scope, quality FROM analysis_frequency_band_measurement "
                               "WHERE frame_id = ? ORDER BY id;");
        b.bindAll (frameId);

        while (b.next())
        {
            MBoxFrequencyBandMeasurement band;
            band.m_algorithmConfigurationId = b.getInt64 (0);
            band.m_bandId = b.getInt64 (1);
            band.m_name = b.getStdString (2);
            band.m_minFrequency = b.getDouble (3);
            band.m_maxFrequency = b.getDouble (4);
            band.m_linearEnergy = b.getOptionalDouble (5);
            band.m_relativeEnergy = b.getOptionalDouble (6);
            band.m_levelDb = b.getOptionalDouble (7);
            band.m_channelScope = enumFrom (b.getString (8), MBoxChannelScope::Mono);
            band.m_quality = enumFrom (b.getString (9), MBoxAnalysisQuality::Invalid);
            bandList.push_back (band);
        }
    }

    if (spectra)
        for (auto& spectrum : getSpectra (frameId))
            spectrumList.push_back (std::move (spectrum));
}

std::vector<MBoxSpectrumMeasurement> MBoxAnalysisResultRepository::getSpectra (std::int64_t frameId)
{
    std::vector<MBoxSpectrumMeasurement> spectra;
    auto s = m_db.prepare ("SELECT id FROM analysis_spectrum WHERE frame_id = ? ORDER BY id;");
    s.bindAll (frameId);

    while (s.next())
        if (auto spectrum = getSpectrum (s.getInt64 (0)))
            spectra.push_back (std::move (*spectrum));

    return spectra;
}

std::optional<MBoxSpectrumMeasurement> MBoxAnalysisResultRepository::getSpectrum (std::int64_t spectrumId)
{
    auto s = m_db.prepare ("SELECT id, IFNULL(algorithm_configuration_id, 0), fft_size, sample_rate, frequency_resolution, window_function, "
                           "representation, channel_scope, measurement_start_sample, measurement_end_sample, spectrum_data, quality "
                           "FROM analysis_spectrum WHERE id = ?;");
    s.bindAll (spectrumId);

    if (! s.next())
        return std::nullopt;

    MBoxSpectrumMeasurement spectrum;
    spectrum.m_spectrumId = s.getInt64 (0);
    spectrum.m_algorithmConfigurationId = s.getInt64 (1);
    spectrum.m_fftSize = s.getInt (2);
    spectrum.m_sampleRate = s.getDouble (3);
    spectrum.m_frequencyResolution = s.getDouble (4);
    spectrum.m_windowFunction = enumFrom (s.getString (5), MBoxAnalysisWindowFunction::Hann);
    spectrum.m_representation = enumFrom (s.getString (6), MBoxSpectrumRepresentation::LinearPower);
    spectrum.m_channelScope = enumFrom (s.getString (7), MBoxChannelScope::Mono);
    spectrum.m_measurementStartSample = s.getInt64 (8);
    spectrum.m_measurementEndSample = s.getInt64 (9);
    spectrum.m_bins = MBoxAnalysisJson::blobToBins (s.getBlob (10));
    spectrum.m_quality = enumFrom (s.getString (11), MBoxAnalysisQuality::Invalid);
    return spectrum;
}

std::vector<MBoxAnalysisResult> MBoxAnalysisResultRepository::getSessionResults (std::int64_t sessionId, const MBoxAnalysisResultFilter& filter)
{
    juce::String where = "r.session_id = ? AND r.result_type = 'tap'";

    if (filter.m_trackId.has_value())        where << " AND t.track_id = " << *filter.m_trackId;
    if (filter.m_bus.has_value())            where << " AND t.bus = " << *filter.m_bus;
    if (filter.m_analysisPoint.has_value())  where << " AND t.analysis_point = '" << toString (*filter.m_analysisPoint) << "'";
    if (filter.m_sourceType.has_value())     where << " AND t.source_type = '" << toString (*filter.m_sourceType) << "'";

    std::vector<std::int64_t> ids;
    auto statement = m_db.prepare ("SELECT r.id FROM analysis_result r JOIN analysis_session_tap t ON t.id = r.session_tap_id WHERE "
                                   + where + " ORDER BY t.id;");
    statement.bindAll (sessionId);

    while (statement.next())
        ids.push_back (statement.getInt64 (0));

    std::vector<MBoxAnalysisResult> results;

    for (auto id : ids)
        if (auto result = getResult (id, filter))
            results.push_back (std::move (*result));

    return results;
}

std::optional<MBoxAnalysisResult> MBoxAnalysisResultRepository::getResult (std::int64_t resultId, const MBoxAnalysisResultFilter& filter)
{
    auto s = m_db.prepare ("SELECT r.id, r.session_id, t.id, t.source_type, t.track_id, t.bus, t.source_name, t.analysis_point, "
                           "t.instrument_type, t.profile_id, t.profile_version, t.channel_count, t.effective_latency_samples, r.quality, "
                           "t.captured_sample_count, t.processed_sample_count, t.dropped_sample_count, s.start_tick, s.end_tick "
                           "FROM analysis_result r JOIN analysis_session_tap t ON t.id = r.session_tap_id "
                           "JOIN analysis_session s ON s.id = r.session_id WHERE r.id = ?;");
    s.bindAll (resultId);

    if (! s.next())
        return std::nullopt;

    MBoxAnalysisResult r;
    r.m_resultId = s.getInt64 (0);
    r.m_sessionId = s.getInt64 (1);
    r.m_tapId = s.getInt64 (2);
    r.m_sourceType = enumFrom (s.getString (3), MBoxAnalysisSourceType::PhysicalTrack);
    r.m_trackId = s.getInt (4);
    r.m_bus = s.getInt (5);
    r.m_sourceName = s.getStdString (6);
    r.m_analysisPoint = enumFrom (s.getString (7), MBoxAnalysisPoint::DIInput);
    r.m_instrumentType = enumFrom (s.getString (8), MBoxInstrumentType::Unknown);
    r.m_profileId = s.getInt64 (9);
    r.m_profileVersion = s.getInt (10);
    r.m_channelCount = s.getInt (11);
    r.m_effectiveLatencySamples = s.getInt64 (12);
    r.m_quality = enumFrom (s.getString (13), MBoxAnalysisQuality::Invalid);
    r.m_summary.m_capturedSampleCount = (std::uint64_t) s.getInt64 (14);
    r.m_summary.m_processedSampleCount = (std::uint64_t) s.getInt64 (15);
    r.m_summary.m_droppedSampleCount = (std::uint64_t) s.getInt64 (16);
    r.m_summary.m_startTick = s.getInt64 (17);
    r.m_summary.m_endTick = s.getInt64 (18);

    auto frame = m_db.prepare ("SELECT id, start_sample, end_sample FROM analysis_result_frame WHERE result_id = ? AND frame_type = 'summary';");
    frame.bindAll (resultId);

    if (frame.next())
    {
        r.m_summary.m_frameId = frame.getInt64 (0);
        r.m_summary.m_startSample = frame.getInt64 (1);
        r.m_summary.m_endSample = frame.getInt64 (2);
        loadFrameContents (r.m_summary.m_frameId, filter.m_measurementTypes, filter.m_includeFrequencyBands, filter.m_includeSpectra,
                           r.m_summary.m_measurements, r.m_summary.m_frequencyBands, r.m_summary.m_spectra);
    }

    return r;
}

std::vector<MBoxAnalysisFrame> MBoxAnalysisResultRepository::getResultFrames (std::int64_t resultId, const MBoxAnalysisFrameQuery& query,
                                                                              int& total)
{
    juce::String where = "result_id = ? AND frame_type = 'frame'";

    if (query.m_aggregationMode.has_value())  where << " AND aggregation_mode = '" << toString (*query.m_aggregationMode) << "'";
    if (query.m_toSample.has_value())         where << " AND start_sample < " << (juce::int64) *query.m_toSample;
    if (query.m_fromSample.has_value())       where << " AND end_sample > " << (juce::int64) *query.m_fromSample;

    auto count = m_db.prepare ("SELECT COUNT(*) FROM analysis_result_frame WHERE " + where + ";");
    count.bindAll (resultId);
    total = count.next() ? count.getInt (0) : 0;

    std::vector<MBoxAnalysisFrame> frames;
    auto s = m_db.prepare ("SELECT id, aggregation_mode, start_sample, end_sample, start_tick, end_tick, IFNULL(bank, 0), IFNULL(slot, 0), "
                           "quality FROM analysis_result_frame WHERE " + where + " ORDER BY start_sample, id LIMIT ? OFFSET ?;");
    s.bindAll (resultId, juce::jlimit (0, 10000, query.m_limit), juce::jmax (0, query.m_offset));

    while (s.next())
    {
        MBoxAnalysisFrame frame;
        frame.m_frameId = s.getInt64 (0);
        frame.m_aggregationMode = enumFrom (s.getString (1), MBoxAnalysisAggregationMode::TimeInterval);
        frame.m_startSample = s.getInt64 (2);
        frame.m_endSample = s.getInt64 (3);
        frame.m_startTick = s.getDouble (4);
        frame.m_endTick = s.getDouble (5);
        frame.m_bank = s.getInt (6);
        frame.m_slot = s.getInt (7);
        frame.m_quality = enumFrom (s.getString (8), MBoxAnalysisQuality::Invalid);
        frames.push_back (std::move (frame));
    }

    for (auto& frame : frames)
        loadFrameContents (frame.m_frameId, query.m_measurementTypes, query.m_includeFrequencyBands, query.m_includeSpectra,
                           frame.m_measurements, frame.m_frequencyBands, frame.m_spectra);

    return frames;
}

std::vector<MBoxCrossTrackAnalysisResult> MBoxAnalysisResultRepository::getCrossTrackResults (std::int64_t sessionId)
{
    std::vector<MBoxCrossTrackAnalysisResult> results;
    auto s = m_db.prepare ("SELECT id, name, quality FROM analysis_result WHERE session_id = ? AND result_type = 'crossTrack' ORDER BY id;");
    s.bindAll (sessionId);

    while (s.next())
    {
        MBoxCrossTrackAnalysisResult r;
        r.m_resultId = s.getInt64 (0);
        r.m_sessionId = sessionId;
        r.m_name = s.getStdString (1);
        r.m_quality = enumFrom (s.getString (2), MBoxAnalysisQuality::Invalid);
        results.push_back (std::move (r));
    }

    for (auto& r : results)
    {
        auto sources = m_db.prepare ("SELECT session_tap_id FROM analysis_result_source WHERE result_id = ? ORDER BY source_order;");
        sources.bindAll (r.m_resultId);

        while (sources.next())
            r.m_sourceTapIds.push_back (sources.getInt64 (0));

        auto frame = m_db.prepare ("SELECT id, start_sample, end_sample FROM analysis_result_frame WHERE result_id = ? AND frame_type = 'summary';");
        frame.bindAll (r.m_resultId);

        if (frame.next())
        {
            r.m_summary.m_frameId = frame.getInt64 (0);
            r.m_summary.m_startSample = frame.getInt64 (1);
            r.m_summary.m_endSample = frame.getInt64 (2);
            loadFrameContents (r.m_summary.m_frameId, {}, true, false, r.m_summary.m_measurements, r.m_summary.m_frequencyBands,
                               r.m_summary.m_spectra);
        }
    }

    return results;
}

juce::Result MBoxAnalysisResultRepository::deleteSession (std::int64_t sessionId)
{
    auto statement = m_db.prepare ("DELETE FROM analysis_session WHERE id = ?;");

    if (const auto result = statement.bindAll (sessionId).run(); result.failed())
        return result;

    return m_db.getChanges() > 0 ? juce::Result::ok() : juce::Result::fail ("No analysis session " + juce::String (sessionId));
}

juce::Result MBoxAnalysisResultRepository::failUnfinishedSessions()
{
    auto statement = m_db.prepare ("UPDATE analysis_session SET state = 'failed', error_message = 'Interrupted: MBox stopped during the analysis', "
                                   "completed_at = ? WHERE state NOT IN ('completed', 'cancelled', 'failed');");
    return statement.bindAll (MBoxSqlite::nowUtc()).run();
}
