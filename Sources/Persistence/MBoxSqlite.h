#pragma once

#include <juce_core/juce_core.h>

#include <optional>

struct sqlite3;
struct sqlite3_stmt;

//==============================================================================
// A thin RAII layer over SQLite (vendored in ThirdParty/sqlite), for the analysis database.
//
// Threads: SQLite is built in multi-thread mode, so a Database (and its statements) must only
// be used by one thread at a time. MBoxAnalysisDatabase opens one per thread that needs it.
//
// Errors don't throw: Database::exec and Statement::run return a juce::Result, next() returns
// false on an error as at the end, and getResult() tells them apart.
//==============================================================================
namespace MBoxSqlite
{
    class Statement;

    class Database
    {
    public:
        Database() = default;
        ~Database();

        Database (Database&&) noexcept;
        Database& operator= (Database&&) noexcept;

        // Opens (creating it if needed) a database file, with foreign keys on and a busy
        // timeout, so a writer on another connection makes this one wait rather than fail
        juce::Result open (const juce::File& file, int busyTimeoutMs = 5000);
        void close();
        bool isOpen() const noexcept  { return m_db != nullptr; }

        // Runs one or more statements without results
        juce::Result exec (const juce::String& sql);

        Statement prepare (const juce::String& sql);

        std::int64_t getLastInsertId() const noexcept;
        int getChanges() const noexcept;
        juce::String getErrorMessage() const;

        // PRAGMA user_version
        int getUserVersion();
        juce::Result setUserVersion (int version);

        sqlite3* getHandle() const noexcept  { return m_db; }

    private:
        sqlite3* m_db { nullptr };

        JUCE_DECLARE_NON_COPYABLE (Database)
    };

    //==========================================================================
    // A prepared statement. Parameters are 1-based, columns 0-based.
    class Statement
    {
    public:
        Statement() = default;
        Statement (sqlite3* db, const juce::String& sql);
        ~Statement();

        Statement (Statement&&) noexcept;
        Statement& operator= (Statement&&) noexcept;

        bool isValid() const noexcept  { return m_statement != nullptr; }

        Statement& bind (int index, std::int64_t value);
        Statement& bind (int index, int value)          { return bind (index, (std::int64_t) value); }
        Statement& bind (int index, bool value)         { return bind (index, (std::int64_t) (value ? 1 : 0)); }
        Statement& bind (int index, double value);
        Statement& bind (int index, const juce::String& value);
        Statement& bind (int index, const std::string& value)  { return bind (index, juce::String (value)); }
        Statement& bind (int index, const char* value)         { return bind (index, juce::String (value)); }
        Statement& bind (int index, const juce::MemoryBlock& value);
        Statement& bindNull (int index);

        template <typename T>
        Statement& bind (int index, const std::optional<T>& value)
        {
            return value.has_value() ? bind (index, *value) : bindNull (index);
        }

        // Binds every argument in order, from parameter 1
        template <typename... Args>
        Statement& bindAll (const Args&... args)
        {
            int index = 1;
            (bind (index++, args), ...);
            return *this;
        }

        // Steps to the next row: false at the end or on an error (see getResult)
        bool next();
        // Steps until done, for statements without results
        juce::Result run();
        // Ready for another execution with new bindings
        void reset();

        juce::Result getResult() const  { return m_result; }

        bool isNull (int column) const;
        std::int64_t getInt64 (int column) const;
        int getInt (int column) const  { return (int) getInt64 (column); }
        bool getBool (int column) const  { return getInt64 (column) != 0; }
        double getDouble (int column) const;
        juce::String getString (int column) const;
        std::string getStdString (int column) const  { return getString (column).toStdString(); }
        juce::MemoryBlock getBlob (int column) const;
        std::optional<double> getOptionalDouble (int column) const;
        std::optional<std::int64_t> getOptionalInt64 (int column) const;

    private:
        void fail (const juce::String& message);

        sqlite3* m_db { nullptr };
        sqlite3_stmt* m_statement { nullptr };
        juce::Result m_result { juce::Result::ok() };

        JUCE_DECLARE_NON_COPYABLE (Statement)
    };

    //==========================================================================
    // BEGIN IMMEDIATE on construction; rolls back on destruction unless commit() succeeded
    class Transaction
    {
    public:
        explicit Transaction (Database& db);
        ~Transaction();

        juce::Result getBeginResult() const  { return m_beginResult; }
        juce::Result commit();

    private:
        Database& m_db;
        juce::Result m_beginResult { juce::Result::ok() };
        bool m_done { false };

        JUCE_DECLARE_NON_COPYABLE (Transaction)
    };

    // The current time in UTC, ISO 8601 with milliseconds ("2026-12-03T21:00:40.123Z")
    juce::String nowUtc();
}
