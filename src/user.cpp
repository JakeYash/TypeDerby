#include <iostream>
#include <sodium.h>
#include <stdexcept>
#include <string>
#include <atomic>
#include "db.h"
#include "user.h"
#include <string_view>
// Based on libsodium's "Example 2: password storage":
// https://doc.libsodium.org/password_hashing/default_phf

static std::string hash_password(std::string_view password) {
    char hashed_password[crypto_pwhash_STRBYTES];

    if (crypto_pwhash_str
        (hashed_password, password.data(), password.size(),
         crypto_pwhash_OPSLIMIT_INTERACTIVE, crypto_pwhash_MEMLIMIT_INTERACTIVE) != 0) {
        /* out of memory */
        throw std::runtime_error("out of memory while hashing password");
    }

    return std::string(hashed_password);
}


static bool verify_password(std::string_view password, const std::string& hashed_password) {
    if (crypto_pwhash_str_verify
        (hashed_password.c_str(), password.data(), password.size()) != 0) {
        /* wrong password */
        return false;
    }
    return true;
}


UserStore::UserStore() {
    if (sodium_init() < 0) throw std::runtime_error("libsodium failed to initialize");

    // Initialize the house user with the fixed id HOUSE_ID (0), so its user_id matches its ledger account.
    sqlite3* db = casino_db();
    if (!db) {
        return;
    }

    const char* sql =
        "INSERT OR IGNORE INTO users (user_id, username, password_hash, is_admin) "
        "VALUES (?, 'house', ?, 1);";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "UserStore: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return;
    }

    std::string hashed_password{hash_password("alisha_chator")};
    sqlite3_bind_int64(stmt, 1, HOUSE_ID);
    sqlite3_bind_text(stmt, 2, hashed_password.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "UserStore: creating house user failed: " << sqlite3_errmsg(db) << '\n';
    }

    sqlite3_finalize(stmt);
}


Result UserStore::create_user(const std::string& username, std::string_view password, Role role, AccountId& out_user_id ){
    std::string hashed_password{hash_password(password)}; // according to the docs this function may be intensive so not sure we need to lock the mutex beforehand as its not editing anything.

    // Add it to the DB
    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }


    // Prepare INSERT
    const char* sql =
    "INSERT INTO users (username, password_hash, is_admin) "
    "VALUES (?, ?, ?) "
    "RETURNING user_id;";


    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "create_user: prepare failed: "
                  << sqlite3_errmsg(db) << '\n';

        return Result::DB_ERROR;
    }

    // Bind values
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, hashed_password.c_str(), -1, SQLITE_TRANSIENT);

    sqlite3_bind_int(stmt, 3, role == Role::ADMIN ? 1 : 0);

    // Execute INSERT; RETURNING gives back the new user_id as a row
    int rc = sqlite3_step(stmt);
    Result result = Result::OK;

    if (rc == SQLITE_ROW) {
        out_user_id = sqlite3_column_int64(stmt, 0);
    } else {
        std::cerr << "create_user: insert failed: "
                  << sqlite3_errmsg(db) << '\n';

        result = rc == SQLITE_CONSTRAINT
            ? Result::DUPLICATE   // username already taken
            : Result::DB_ERROR;
    }

    // Cleanup
    sqlite3_finalize(stmt);

    return result;
}


Result UserStore::authenticate_user(const std::string& username, std::string_view password, AccountId& out_user_id) const {
    AccountId user_id = 0;
    std::string hash;
    bool banned = false;
    {
        sqlite3* db = casino_db();
        if (!db) {
            return Result::DB_ERROR;
        }

        const char* sql = "SELECT user_id, password_hash, "
                          "EXISTS (SELECT 1 FROM banned_users b WHERE b.user_id = users.user_id) "
                          "FROM users WHERE username=?;";

        sqlite3_stmt* stmt = nullptr;

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << sqlite3_errmsg(db) << '\n';
            return Result::DB_ERROR;
        }

        sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);

        int rc = sqlite3_step(stmt);
        Result result = Result::OK;

        if (rc == SQLITE_ROW) {
            const unsigned char* hash_col = sqlite3_column_text(stmt, 1);
            if (hash_col) {
                user_id = sqlite3_column_int64(stmt, 0);
                hash    = reinterpret_cast<const char*>(hash_col);
                banned  = sqlite3_column_int(stmt, 2) != 0;
            } else {
                result = Result::DB_ERROR;
            }
        }
        else if (rc == SQLITE_DONE) {
            // No user found
            result = Result::BAD_CREDENTIALS;
        }
        else {
            // Query failed
            std::cerr << sqlite3_errmsg(db) << '\n';
            result = Result::DB_ERROR;
        }

        sqlite3_finalize(stmt);
        if (result != Result::OK) return result;
    }
    
    if (!verify_password(password, hash)) return Result::BAD_CREDENTIALS;
    if (banned) return Result::BANNED;

    out_user_id = user_id;
    return Result::OK;
}


Result UserStore::ban_user(const AccountId& user_id, const std::string& reason) {
    sqlite3* db = casino_db();
    if (!db) return Result::DB_ERROR;

    const char* sql = "INSERT OR IGNORE INTO banned_users (user_id, reason, banned_at) VALUES (?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "ban_user: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return Result::DB_ERROR;
    }
    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_text(stmt, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, now_unix_ms());

    Result result = Result::OK;
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "ban_user: insert failed: " << sqlite3_errmsg(db) << '\n';
        result = Result::DB_ERROR;
    }
    sqlite3_finalize(stmt);
    return result;
}


std::optional<UserInfo> UserStore::find_user(const AccountId& user_id) const{
    // We're just going to lookup directly in the DB
    sqlite3* db = casino_db();
    if (!db) {
        return std::nullopt;
    }

    const char* sql = "SELECT user_id, username, is_admin FROM users WHERE user_id=?;";

    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "find_user: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return std::nullopt;
    }

    sqlite3_bind_int64(stmt, 1, user_id);

    std::optional<UserInfo> result;   // empty optional = user not found
    int rc = sqlite3_step(stmt);

    if (rc == SQLITE_ROW) {
        const unsigned char* username_col = sqlite3_column_text(stmt, 1);
        Role role = sqlite3_column_int(stmt, 2) != 0 ? Role::ADMIN : Role::USER;

        if (username_col) {
            result = UserInfo{sqlite3_column_int64(stmt, 0),
                              reinterpret_cast<const char*>(username_col),
                              role};
        } else {
            std::cerr << "find_user: NULL column for user_id " << user_id << '\n';
        }
    }
    else if (rc != SQLITE_DONE) {
        // Query failed (SQLITE_DONE just means no such user)
        std::cerr << "find_user: query failed: " << sqlite3_errmsg(db) << '\n';
    }

    sqlite3_finalize(stmt);
    return result;
}


bool UserStore::is_admin(const AccountId& user_id) const{
    // Same DB lookup as find_user; a missing user or DB error counts as not admin
    std::optional<UserInfo> user = find_user(user_id);
    return user && user->role == Role::ADMIN;
}
