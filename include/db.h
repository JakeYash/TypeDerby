#ifndef DB_H
#define DB_H

// Database connections that stay open.
//
// Opening SQLite for every query is slow, and in WAL mode closing the last connection also makes
// SQLite copy its log into the main file, so each write paid for that too. Instead every thread
// keeps its own connection: SQLite connections shouldn't be shared while in use, and this way no
// locking is needed here.
//
// The connection outlives each function that uses it, so always finalize your statements and
// finish transactions with COMMIT or ROLLBACK. Never call sqlite3_close on it.

#include <iostream>
#include <string>
#include <sqlite3.h>
#include "common.h"

class DbConnection {
public:
    DbConnection() = default;
    ~DbConnection() { sqlite3_close(m_db); }   // runs when the thread ends; safe on nullptr
    DbConnection(const DbConnection&) = delete;
    DbConnection& operator=(const DbConnection&) = delete;

    // Opens it the first time, or again if reset_casino_db() was called since. nullptr if it can't be opened.
    sqlite3* get(const char* path, int flags, unsigned generation) {
        if (m_db && m_generation == generation) return m_db;
        sqlite3_close(m_db);
        m_db = nullptr;
        if (sqlite3_open_v2(path, &m_db, flags, nullptr) != SQLITE_OK) {
            std::cerr << "can't open " << path << ": " << sqlite3_errmsg(m_db) << std::endl;
            sqlite3_close(m_db);   // needed even when the open failed
            m_db = nullptr;        // so the next call tries again
            return nullptr;
        }
        sqlite3_busy_timeout(m_db, 5000);
        m_generation = generation;
        return m_db;
    }

private:
    sqlite3* m_db = nullptr;
    unsigned m_generation = 0;
};


// This thread's connection to the casino DB, or nullptr if it can't be opened (already logged)
inline sqlite3* casino_db() {
    thread_local DbConnection connection;
    return connection.get(casino_db_path(), SQLITE_OPEN_READWRITE, casino_db_generation());
}

// Same for the read-only passages DB
inline sqlite3* passages_db() {
    thread_local DbConnection connection;
    return connection.get(PASSAGES_DB_PATH, SQLITE_OPEN_READONLY, 0);
}

#endif
