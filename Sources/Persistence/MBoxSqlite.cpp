#include "MBoxSqlite.h"

#include "../../ThirdParty/sqlite/sqlite3.h"

#include <ctime>

namespace MBoxSqlite
{
    //==========================================================================
    // Database
    //==========================================================================
    Database::~Database()
    {
        close();
    }

    Database::Database (Database&& other) noexcept
        : m_db (std::exchange (other.m_db, nullptr))
    {
    }

    Database& Database::operator= (Database&& other) noexcept
    {
        if (this != &other)
        {
            close();
            m_db = std::exchange (other.m_db, nullptr);
        }

        return *this;
    }

    juce::Result Database::open (const juce::File& file, int busyTimeoutMs)
    {
        close();

        const auto flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;

        if (sqlite3_open_v2 (file.getFullPathName().toRawUTF8(), &m_db, flags, nullptr) != SQLITE_OK)
        {
            const auto message = "Unable to open " + file.getFullPathName() + ": " + getErrorMessage();
            close();
            return juce::Result::fail (message);
        }

        sqlite3_busy_timeout (m_db, busyTimeoutMs);
        sqlite3_extended_result_codes (m_db, 1);
        return exec ("PRAGMA foreign_keys = ON;");
    }

    void Database::close()
    {
        if (m_db != nullptr)
        {
            // Statements are owned by their Statement objects; close_v2 defers until they're gone
            sqlite3_close_v2 (m_db);
            m_db = nullptr;
        }
    }

    juce::Result Database::exec (const juce::String& sql)
    {
        if (m_db == nullptr)
            return juce::Result::fail ("The database isn't open");

        char* error = nullptr;

        if (sqlite3_exec (m_db, sql.toRawUTF8(), nullptr, nullptr, &error) != SQLITE_OK)
        {
            const auto message = juce::String::fromUTF8 (error != nullptr ? error : "unknown SQLite error");
            sqlite3_free (error);
            return juce::Result::fail (message);
        }

        return juce::Result::ok();
    }

    Statement Database::prepare (const juce::String& sql)
    {
        return Statement (m_db, sql);
    }

    std::int64_t Database::getLastInsertId() const noexcept  { return m_db != nullptr ? sqlite3_last_insert_rowid (m_db) : 0; }
    int Database::getChanges() const noexcept                { return m_db != nullptr ? sqlite3_changes (m_db) : 0; }

    juce::String Database::getErrorMessage() const
    {
        return m_db != nullptr ? juce::String::fromUTF8 (sqlite3_errmsg (m_db)) : juce::String ("The database isn't open");
    }

    int Database::getUserVersion()
    {
        auto statement = prepare ("PRAGMA user_version;");
        return statement.next() ? statement.getInt (0) : -1;
    }

    juce::Result Database::setUserVersion (int version)
    {
        return exec ("PRAGMA user_version = " + juce::String (version) + ";");
    }

    //==========================================================================
    // Statement
    //==========================================================================
    Statement::Statement (sqlite3* db, const juce::String& sql)
        : m_db (db)
    {
        if (db == nullptr)
        {
            fail ("The database isn't open");
            return;
        }

        if (sqlite3_prepare_v2 (db, sql.toRawUTF8(), -1, &m_statement, nullptr) != SQLITE_OK)
        {
            fail (juce::String::fromUTF8 (sqlite3_errmsg (db)) + " in: " + sql.substring (0, 200));
            m_statement = nullptr;
        }
    }

    Statement::~Statement()
    {
        if (m_statement != nullptr)
            sqlite3_finalize (m_statement);
    }

    Statement::Statement (Statement&& other) noexcept
        : m_db (other.m_db),
          m_statement (std::exchange (other.m_statement, nullptr)),
          m_result (other.m_result)
    {
    }

    Statement& Statement::operator= (Statement&& other) noexcept
    {
        if (this != &other)
        {
            if (m_statement != nullptr)
                sqlite3_finalize (m_statement);

            m_db = other.m_db;
            m_statement = std::exchange (other.m_statement, nullptr);
            m_result = other.m_result;
        }

        return *this;
    }

    void Statement::fail (const juce::String& message)
    {
        if (m_result.wasOk())
            m_result = juce::Result::fail (message);
    }

    Statement& Statement::bind (int index, std::int64_t value)
    {
        if (m_statement != nullptr && sqlite3_bind_int64 (m_statement, index, (sqlite3_int64) value) != SQLITE_OK)
            fail ("Bind failed: " + juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return *this;
    }

    Statement& Statement::bind (int index, double value)
    {
        // SQLite would store NaN as NULL; infinities aren't valid measurements either
        if (! std::isfinite (value))
            return bindNull (index);

        if (m_statement != nullptr && sqlite3_bind_double (m_statement, index, value) != SQLITE_OK)
            fail ("Bind failed: " + juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return *this;
    }

    Statement& Statement::bind (int index, const juce::String& value)
    {
        if (m_statement != nullptr && sqlite3_bind_text (m_statement, index, value.toRawUTF8(), -1, SQLITE_TRANSIENT) != SQLITE_OK)
            fail ("Bind failed: " + juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return *this;
    }

    Statement& Statement::bind (int index, const juce::MemoryBlock& value)
    {
        if (m_statement != nullptr
            && sqlite3_bind_blob64 (m_statement, index, value.getData(), (sqlite3_uint64) value.getSize(), SQLITE_TRANSIENT) != SQLITE_OK)
            fail ("Bind failed: " + juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return *this;
    }

    Statement& Statement::bindNull (int index)
    {
        if (m_statement != nullptr && sqlite3_bind_null (m_statement, index) != SQLITE_OK)
            fail ("Bind failed: " + juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return *this;
    }

    bool Statement::next()
    {
        if (m_statement == nullptr || m_result.failed())
            return false;

        const auto code = sqlite3_step (m_statement);

        if (code == SQLITE_ROW)
            return true;

        if (code != SQLITE_DONE)
            fail (juce::String::fromUTF8 (sqlite3_errmsg (m_db)));

        return false;
    }

    juce::Result Statement::run()
    {
        while (next()) {}
        return m_result;
    }

    void Statement::reset()
    {
        if (m_statement != nullptr)
        {
            sqlite3_reset (m_statement);
            sqlite3_clear_bindings (m_statement);
        }

        if (m_statement != nullptr)
            m_result = juce::Result::ok();
    }

    bool Statement::isNull (int column) const
    {
        return m_statement == nullptr || sqlite3_column_type (m_statement, column) == SQLITE_NULL;
    }

    std::int64_t Statement::getInt64 (int column) const
    {
        return m_statement != nullptr ? (std::int64_t) sqlite3_column_int64 (m_statement, column) : 0;
    }

    double Statement::getDouble (int column) const
    {
        return m_statement != nullptr ? sqlite3_column_double (m_statement, column) : 0.0;
    }

    juce::String Statement::getString (int column) const
    {
        if (m_statement == nullptr)
            return {};

        const auto* text = (const char*) sqlite3_column_text (m_statement, column);
        return text != nullptr ? juce::String::fromUTF8 (text, sqlite3_column_bytes (m_statement, column)) : juce::String();
    }

    juce::MemoryBlock Statement::getBlob (int column) const
    {
        if (m_statement == nullptr)
            return {};

        const auto* data = sqlite3_column_blob (m_statement, column);
        const auto size = (size_t) sqlite3_column_bytes (m_statement, column);
        return data != nullptr ? juce::MemoryBlock (data, size) : juce::MemoryBlock();
    }

    std::optional<double> Statement::getOptionalDouble (int column) const
    {
        return isNull (column) ? std::nullopt : std::optional<double> (getDouble (column));
    }

    std::optional<std::int64_t> Statement::getOptionalInt64 (int column) const
    {
        return isNull (column) ? std::nullopt : std::optional<std::int64_t> (getInt64 (column));
    }

    //==========================================================================
    // Transaction
    //==========================================================================
    Transaction::Transaction (Database& db)
        : m_db (db)
    {
        m_beginResult = m_db.exec ("BEGIN IMMEDIATE;");
        m_done = m_beginResult.failed();
    }

    Transaction::~Transaction()
    {
        if (! m_done)
            m_db.exec ("ROLLBACK;");
    }

    juce::Result Transaction::commit()
    {
        if (m_done)
            return m_beginResult.failed() ? m_beginResult : juce::Result::fail ("The transaction is already finished");

        const auto result = m_db.exec ("COMMIT;");

        if (result.wasOk())
            m_done = true;

        return result;
    }

    //==========================================================================
    juce::String nowUtc()
    {
        const auto millis = juce::Time::currentTimeMillis();
        const auto seconds = (std::time_t) (millis / 1000);
        std::tm utc {};

       #if JUCE_WINDOWS
        gmtime_s (&utc, &seconds);
       #else
        gmtime_r (&seconds, &utc);
       #endif

        return juce::String::formatted ("%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                                        utc.tm_hour, utc.tm_min, utc.tm_sec, (int) (millis % 1000));
    }
}
