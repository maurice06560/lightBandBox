#pragma once

#include "MBoxSqlite.h"
#include "../Analysis/MBoxAnalysisTypes.h"

//==============================================================================
// The analysis database: <data folder>/analysis.db (SQLite). Songs stay in the JSON files of
// MBoxStorage; this file only holds analysis profiles, per-song configurations, sessions and
// their results. Songs are referred to by playlist name + song name (there is no song table),
// and MBoxCoreAudio keeps those names in sync (rename, copy, remove).
//
// open() creates the tables when the file is new and migrates an older one:
// - The schema version is PRAGMA user_version. Migrations are ordered and append-only; each
//   runs in its own transaction, so a crash leaves the previous version intact.
// - Before migrating an existing file, it is copied to analysis.db.v<N>.bak.
// - A file from a newer library is refused (nothing is written): analysis is then disabled,
//   the rest of MBox works.
// - A corrupt file is renamed to analysis.db.corrupt-<time> and a new one is created.
// - Migration 2 seeds the built-in profiles (MBoxAnalysisBuiltInProfiles.cpp). It runs once,
//   so profiles edited later are never overwritten; a better built-in is a new migration
//   adding a new version.
//
// Threads: the connection returned by getConnection() belongs to the message thread. Other
// threads open their own with openConnection(). The file is in WAL mode, so readers don't wait
// for a writer.
//==============================================================================
class MBoxAnalysisDatabase
{
public:
    static constexpr int schemaVersion = 2;
    static constexpr const char* fileName = "analysis.db";

    MBoxAnalysisDatabase() = default;

    // Message thread. Opens, creates or migrates the file. On failure the database stays
    // closed and the error explains why.
    juce::Result open (const juce::File& file);
    void close();
    bool isOpen() const noexcept  { return m_db.isOpen(); }
    juce::File getFile() const  { return m_file; }

    // The message thread's connection
    MBoxSqlite::Database& getConnection() noexcept  { return m_db; }

    // A new connection to the same file, for another thread
    juce::Result openConnection (MBoxSqlite::Database& connection) const;

    // Applies the migrations above the database's version (no backup). For open() and tests.
    static juce::Result migrate (MBoxSqlite::Database& db, int targetVersion = schemaVersion);

    //==========================================================================
    // Keeping songs' names in sync with the model (configurations and sessions). Each runs in
    // one transaction. Names compare ignoring case.
    juce::Result renamePlaylist (const juce::String& oldName, const juce::String& newName);
    juce::Result renameSong (const juce::String& playlist, const juce::String& oldName, const juce::String& newName);
    // Copies the configurations of every song of a playlist to its copy (not the sessions:
    // history belongs to what was played)
    juce::Result copyPlaylist (const juce::String& playlist, const juce::String& copyName);
    // Deletes the configurations and sessions (with their results) of a playlist or a song
    juce::Result deletePlaylist (const juce::String& playlist);
    juce::Result deleteSong (const juce::String& playlist, const juce::String& song);

private:
    MBoxSqlite::Database m_db;
    juce::File m_file;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MBoxAnalysisDatabase)
};

//==============================================================================
// Built-in profiles (MBoxAnalysisBuiltInProfiles.cpp)
//==============================================================================
namespace MBoxAnalysisBuiltInProfiles
{
    // The JSON array of the version 1 built-in profiles, with fixed ids 1 to 20
    const char* getVersion1Json();

    // Inserts them (migration 2)
    juce::Result seedVersion1 (MBoxSqlite::Database& db);
}

//==============================================================================
// Profiles: reusable and versioned. Editing one inserts a new version; versions used by a
// session or a configuration can't be deleted. Built-in ids are 1 to 999, user ids from 1000.
//==============================================================================
class MBoxAnalysisProfileRepository
{
public:
    explicit MBoxAnalysisProfileRepository (MBoxSqlite::Database& db) : m_db (db) {}

    // The latest version of every profile, by id
    std::vector<MBoxAnalysisProfile> getProfiles();
    // version 0: the latest
    std::optional<MBoxAnalysisProfile> getProfile (std::int64_t profileId, int version = 0);
    std::optional<MBoxAnalysisProfile> getProfileByKey (const juce::String& key, int version = 0);
    std::vector<MBoxAnalysisProfile> getProfilesByInstrumentType (MBoxInstrumentType type);
    // The latest profiles applicable to a point, those for the instrument first
    std::vector<MBoxAnalysisProfile> getApplicableProfiles (MBoxInstrumentType type, MBoxAnalysisPoint point);

    // The built-in profile suiting an instrument at a point: an exact match, the instrument
    // family's DI profile for a DI input, or the generic profile. 0 when none (empty database).
    std::int64_t findDefaultProfileId (MBoxInstrumentType type, MBoxAnalysisPoint point);

    // Validates, then inserts a new profile (id and version 1 assigned, key "user.<id>")
    juce::Result createProfile (MBoxAnalysisProfile& profile, double sampleRate);
    // Validates, then inserts the next version of profile.m_profileId (not built-in any more)
    juce::Result createProfileVersion (MBoxAnalysisProfile& profile, double sampleRate);
    // Inserts a profile as given (id, version and key set). For the seed.
    juce::Result insertProfile (MBoxAnalysisProfile& profile);

private:
    std::vector<MBoxAnalysisProfile> query (const juce::String& where, const std::function<void (MBoxSqlite::Statement&)>& bind);
    void loadAlgorithms (MBoxAnalysisProfile& profile);

    MBoxSqlite::Database& m_db;
};

//==============================================================================
// Per-song configurations: the range, the taps (with their profiles), the aggregations and the
// cross-track analyses. Tap ids are stable once saved.
//==============================================================================
class MBoxAnalysisConfigurationRepository
{
public:
    explicit MBoxAnalysisConfigurationRepository (MBoxSqlite::Database& db) : m_db (db) {}

    std::vector<MBoxAnalysisConfiguration> getConfigurations (const juce::String& playlist, const juce::String& song);
    std::optional<MBoxAnalysisConfiguration> getConfiguration (std::int64_t configurationId);

    // Inserts (id 0) or updates the configuration, its taps (kept by id, new ones inserted,
    // missing ones deleted), aggregations and cross-track analyses, in one transaction. Fills
    // the new ids. Cross-track sources must be taps of the configuration.
    juce::Result saveConfiguration (MBoxAnalysisConfiguration& configuration);
    juce::Result deleteConfiguration (std::int64_t configurationId);

private:
    MBoxSqlite::Database& m_db;
};

//==============================================================================
// Sessions and results. Each session is a separate record, never overwritten.
//==============================================================================
class MBoxAnalysisResultRepository
{
public:
    explicit MBoxAnalysisResultRepository (MBoxSqlite::Database& db) : m_db (db) {}

    // A session tap as recorded at the start: an immutable snapshot of the capture point
    struct SessionTap
    {
        std::int64_t m_sessionTapId { 0 };
        MBoxAnalysisTapConfiguration m_tap;   // m_tapId: the configuration's tap id
        std::string m_sourceName;
        int m_channelCount { 1 };
        std::int64_t m_effectiveLatencySamples { 0 };
        juce::String m_profileSnapshotJson;
    };

    struct NewSession
    {
        MBoxAnalysisSessionInfo m_info;
        juce::String m_tempoMapJson, m_configurationJson, m_processingJson;
        std::vector<SessionTap> m_taps;
    };

    // Inserts the session and its taps (fills their ids), in one transaction
    juce::Result createSession (NewSession& session);
    juce::Result updateSessionState (std::int64_t sessionId, MBoxAnalysisState state, MBoxAnalysisQuality quality,
                                     const juce::String& error, std::uint64_t droppedBlocks, std::uint64_t droppedSamples);

    // Writes every result of a session, its session taps' statistics and its completed state,
    // in one transaction: nothing is written if anything fails. The tap results' m_tapId are
    // session tap ids. Fills the results' and frames' ids. stoppedEnd (sample, tick): the
    // capture was stopped early, and the session's range now ends there.
    juce::Result persistResults (std::int64_t sessionId, std::vector<MBoxAnalysisResult>& results,
                                 std::vector<MBoxCrossTrackAnalysisResult>& crossTrack,
                                 MBoxAnalysisQuality quality, std::uint64_t droppedBlocks, std::uint64_t droppedSamples,
                                 std::optional<std::pair<std::int64_t, std::int64_t>> stoppedEnd = std::nullopt);

    std::optional<MBoxAnalysisSessionInfo> getSessionInfo (std::int64_t sessionId);
    // Newest first
    std::vector<MBoxAnalysisSessionInfo> getSessionHistory (const juce::String& playlist, const juce::String& song);
    // A session's tap results with their summaries (no frames)
    std::vector<MBoxAnalysisResult> getSessionResults (std::int64_t sessionId, const MBoxAnalysisResultFilter& filter);
    std::optional<MBoxAnalysisResult> getResult (std::int64_t resultId, const MBoxAnalysisResultFilter& filter);
    // A result's frames (not the summary), in time order. total: how many match without paging.
    std::vector<MBoxAnalysisFrame> getResultFrames (std::int64_t resultId, const MBoxAnalysisFrameQuery& query, int& total);
    std::vector<MBoxSpectrumMeasurement> getSpectra (std::int64_t frameId);
    std::optional<MBoxSpectrumMeasurement> getSpectrum (std::int64_t spectrumId);
    std::vector<MBoxCrossTrackAnalysisResult> getCrossTrackResults (std::int64_t sessionId);
    juce::Result deleteSession (std::int64_t sessionId);

    // At startup: sessions left unfinished by a crash become failed
    juce::Result failUnfinishedSessions();

private:
    void loadFrameContents (std::int64_t frameId, const std::vector<MBoxMeasurementType>& types, bool bands, bool spectra,
                            std::vector<MBoxMeasurement>& measurements, std::vector<MBoxFrequencyBandMeasurement>& bandList,
                            std::vector<MBoxSpectrumMeasurement>& spectrumList);
    MBoxAnalysisSessionInfo readSession (MBoxSqlite::Statement& statement);

    MBoxSqlite::Database& m_db;
};
