#ifndef COMMON_H
#define COMMON_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <ostream>
#include <sqlite3.h>

using Credits   = std::int64_t; // stored in units of 1/CREDIT_SCALE of a credit
using AccountId = std::int64_t; // same as users.user_id and accounts.account_id in the DB
using GameId    = int;

static constexpr const char* PASSAGES_DB_PATH = "db/passages.db";
// Path to the casino DB. Settable so tests can use their own file; set it once at startup,
// before any other thread is running, and don't change it after.
inline std::string& casino_db_path_storage() {
    static std::string path = "db/typeracer.db";
    return path;
}
inline const char* casino_db_path() { return casino_db_path_storage().c_str(); }

inline std::atomic<unsigned>& casino_db_generation() {
    static std::atomic<unsigned> generation{0};
    return generation;
}


inline void reset_casino_db() { ++casino_db_generation(); }
inline void set_casino_db_path(const std::string& path) {
    casino_db_path_storage() = path;
    reset_casino_db();
}

// The house is user 0 and account 0: it collects platform fees. Real users start at 1.
inline constexpr AccountId HOUSE_ID = 0;

enum class Result {
    OK,
    DUPLICATE,
    NO_SUCH_ACCOUNT,
    INSUFFICIENT_FUNDS,  // a balance would go below zero
    INVALID_AMOUNT,      // zero, negative where not allowed, or too large ( over the 64 bit limit )
    UNBALANCED,          // non-admin postings don't sum to zero
    INVALID_REQUEST,      // empty request_id or no postings
    BETTING_LOCKED, // in a case where the betting lock has already been set
    BAD_CREDENTIALS,

    // Game state results
    WRONG_PHASE,
    GAME_FULL,
    NO_SUCH_GAME,
    NOT_FOUND,
    NO_PASSAGE_FOUND,

    // GamePlay
    WRONG_CHAR, // if returned this we should tell the client to go back to the last correct index.
    BANNED,       // account terminated for cheating
    DISQUALIFIED, // typed too fast, see MAX_WPM
    DB_ERROR
};

enum class GamePhase {
    WAITING_FOR_PLAYERS,
    BETTING,
    COUNTDOWN,
    LIVE,
    SETTLING,
    FINISHED,
    CANCELLED
};

// time we must use since steady_clock cant be stored in the DB
inline std::int64_t now_unix_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Fixed-point scale: 1 credit = 10'000 units (4 decimal places), so a 1 bp fee on 1 credit is exactly 1 unit.
// Users bet/credit in whole credits; multiply by this at the entry points, and only format in a string decimal for display.
constexpr Credits CREDIT_SCALE = 10'000;

// Units -> display string, e.g. 396'000 -> "39.6000". Never Negative.
inline std::string format_credits(Credits units) {
    std::string whole = std::to_string(units / CREDIT_SCALE);   // 390'005 -> "39"
    std::string decimals = std::to_string(units % CREDIT_SCALE); // 390'005 -> "5"

    // pad with leading zeros so "5" becomes "0005" (otherwise 39.0005 would print as 39.5)
    while (decimals.size() < 4) {
        decimals = "0" + decimals;
    }

    return whole + "." + decimals;
}


// Name of a Result, for logging and debugging, e.g. "INSUFFICIENT_FUNDS".
inline std::string_view result_string(Result r) {
    switch (r) {
        case Result::OK:                 return "OK";
        case Result::BANNED:             return "BANNED";
        case Result::DISQUALIFIED:       return "DISQUALIFIED";
        case Result::DUPLICATE:          return "DUPLICATE";
        case Result::NO_SUCH_ACCOUNT:    return "NO_SUCH_ACCOUNT";
        case Result::INSUFFICIENT_FUNDS: return "INSUFFICIENT_FUNDS";
        case Result::INVALID_AMOUNT:     return "INVALID_AMOUNT";
        case Result::UNBALANCED:         return "UNBALANCED";
        case Result::INVALID_REQUEST:    return "INVALID_REQUEST";
        case Result::BETTING_LOCKED:     return "BETTING_LOCKED";
        case Result::BAD_CREDENTIALS:    return "BAD_CREDENTIALS";
        case Result::WRONG_PHASE:        return "WRONG_PHASE";
        case Result::GAME_FULL:          return "GAME_FULL";
        case Result::NO_SUCH_GAME:       return "NO_SUCH_GAME";
        case Result::NOT_FOUND:          return "NOT_FOUND";
        case Result::NO_PASSAGE_FOUND:   return "NO_PASSAGE_FOUND";
        case Result::WRONG_CHAR:         return "WRONG_CHAR";
        case Result::DB_ERROR:           return "DB_ERROR";
    }
    return "UNKNOWN_RESULT";
}

inline std::string_view game_phase_string(GamePhase gp) {
    switch (gp) {
        case GamePhase::WAITING_FOR_PLAYERS: return "WAITING_FOR_PLAYERS";
        case GamePhase::BETTING:              return "BETTING";
        case GamePhase::COUNTDOWN:            return "COUNTDOWN";
        case GamePhase::LIVE:                 return "LIVE";
        case GamePhase::SETTLING:             return "SETTLING";
        case GamePhase::FINISHED:             return "FINISHED";
        case GamePhase::CANCELLED:            return "CANCELLED";
    }
    return "UNKNOWN_GAMEPHASE";
}

// Lets you write: std::cout << result;
inline std::ostream& operator<<(std::ostream& os, Result r) {
    return os << result_string(r);
}

enum class Reason {
    ADMIN_CREDIT,     // admin adds credits
    ADMIN_DEBIT,      // admin removes credits
    BET_RESERVATION,  // available → reserved when a bet is placed
    BET_REFUND,       // reserved → available when a game is cancelled
    BET_SETTLED,      // reserved stake leaves the bettor at settlement (new; not in README yet)
    BET_PAYOUT,       // winnings into a winner's available balance
    PLATFORM_FEE,     // fee into the house account
    BET_CANCELLED,   // reserved → available when a bet is cancelled
};

inline std::string_view reason_string(Reason r) {
    switch (r) {
        case Reason::ADMIN_CREDIT:    return "ADMIN_CREDIT";
        case Reason::ADMIN_DEBIT:     return "ADMIN_DEBIT";
        case Reason::BET_RESERVATION: return "BET_RESERVATION";
        case Reason::BET_REFUND:      return "BET_REFUND";
        case Reason::BET_SETTLED:     return "BET_SETTLED";
        case Reason::BET_PAYOUT:      return "BET_PAYOUT";
        case Reason::PLATFORM_FEE:    return "PLATFORM_FEE";
        case Reason::BET_CANCELLED:   return "BET_CANCELLED";
    }
    return "UNKNOWN_REASON";
}



#endif
