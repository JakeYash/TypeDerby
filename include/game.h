#ifndef GAME_H
#define GAME_H

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common.h"
#include "betting.h"
#include "ledger.h"

inline constexpr int MAX_GAME_SIZE = 20;

// Anyone whose average speed goes over this is disqualified. The average runs from the start of the
// race, and isn't judged until MIN_SPEED_CHARS in, because a fast first few letters prove nothing.
inline constexpr int MAX_WPM = 200;
inline constexpr std::size_t MIN_SPEED_CHARS = 50;

// Catches pasting, even after waiting to keep the average low: BURST_CHARS in under BURST_TIME is also
// a disqualification. It has to be this many because lag can hold keys back and deliver them together:
// at 100 wpm it would take a 10 second freeze to look like a paste.
inline constexpr std::size_t BURST_CHARS = 100;
inline constexpr std::chrono::milliseconds BURST_TIME{1500};


struct Passage {
    std::string text;
    std::size_t length; // the number of characters in the passage
    std::string p_id;    // passage ID, used to look up the passage in the database
};


struct TypedCharResult {
    Result result;
    std::size_t position;
    bool finished = false;
};


class Adherent {
public:
    Adherent(int fd, AccountId account_id);

    int m_fd;
    bool m_connected = true;
    AccountId m_accountId;
};


class Competitor : public Adherent {
public:
    using Adherent::Adherent;
    bool m_ready = false; // Like discussed in class we need the player to all acknowledge that they are ready before we start the game.
    // We need to decide how to deal with the situation where a user disconnects during the match
    /*
      I'm thinking if they disconnect pre match we just cancel as no harm has been done, but live we may need to have it
      count so ppl don't abuse it and forcibly disconnect when losing.
    */
    std::size_t chars_correct = 0;
    std::optional<std::chrono::steady_clock::time_point> finish_time;
    bool disqualified = false;   // typed too fast: can't type or finish any more
    std::array<std::chrono::steady_clock::time_point, BURST_CHARS> key_times{};   // last BURST_CHARS correct keys, see submit_char
};


class Spectator: public Adherent {
    using Adherent::Adherent;
};


// Phase timings
inline constexpr std::chrono::seconds BETTING_WINDOW{30};   // BETTING -> COUNTDOWN - Make this 90 seconds when we actually start.
inline constexpr std::chrono::seconds COUNTDOWN_LENGTH{15}; // COUNTDOWN -> LIVE
inline constexpr std::chrono::seconds FINISH_GRACE{60};     // after the first finisher, others get 60 seconds to finish
inline constexpr std::chrono::seconds TIME_LIMIT{600}; // If a game is stuck in live for over 10 minutes its time for a refund.

struct GameSummary { // used to display a snapshot to the user of the current game state
    GameId id;
    GamePhase phase;
    std::size_t competitors;
    std::size_t game_size;     // slots total, so the client can show "2/4"
    std::size_t spectators;
};


struct RacerStatus { // one competitor's position in the race, see Game::standings()
    AccountId id;
    std::size_t chars_correct;
    bool connected;
    std::size_t place = 0;                  // 1-based finish place; 0 = not finished
    std::optional<std::int64_t> finish_ms;  // time from the start of the race; empty = not finished
    bool disqualified = false;
};


// What Game::tick would do right now
enum class TickWork {
    NONE,   // nothing is due
    QUICK,  // a phase change in memory only
    SLOW    // a phase change that writes to the database (payouts, refunds)
};


class Game {
public:
    // Both constructors throw std::runtime_error if no passage can be loaded
    // Takes the next ID from the shared counter. Use this one for real games.
    Game(std::size_t game_size, Ledger* ledger);
    // Uses the given ID and doesn't touch the counter. For tests, or rebuilding a game from the DB.
    Game(GameId game_id, std::size_t game_size, Ledger* ledger);

    // Call once at startup, before any game is created, with SELECT MAX(game_id) FROM games
    // (0 if the table is empty). The next auto-assigned ID will be last_used + 1.
    static void seed_next_id(GameId last_used);
    // Runs seed_next_id with the highest game_id in the games table. GameManager calls it on startup.
    static void seed_next_id_from_db();
    // Startup recovery for games a crash left IN_PROGRESS: refunds what's still reserved and marks
    // them CANCELLED, or marks them FINISHED if settle already paid out. GameManager calls it on startup.
    static void recover_unfinished_games(Ledger& ledger);

    //Lobby
    Result add_competitor(int fd, const AccountId& account_id);
    Result add_spectator(int fd, const AccountId& account_id);
    Result remove_competitor(AccountId account_id);
    Result remove_spectator(AccountId account_id);
    Result set_ready_status(AccountId account_id, bool ready);

    // Betting
    Result place_bet(AccountId bettor, const std::string& bet_id, AccountId competitor, Credits stake);
    Result cancel_bet(AccountId bettor, const std::string& bet_id);
    // Makes `stake` (whole credits) the bettor's total on `competitor` by cancelling their old
    // bets on them and placing a new one. 0 just cancels. A bet they can't afford leaves the old one alone.
    Result set_bet(AccountId bettor, AccountId competitor, Credits stake);
    // Moves the game to `phase` and runs that phase's entry actions (BETTING: create the
    // pool, COUNTDOWN: lock betting, SETTLING: pay out). The whole transition happens under
    // one lock, and the phase only changes if its actions succeed.
    // Returns WRONG_PHASE if `phase` isn't a legal next phase (see valid_transition).
    Result initiate_next_phase(GamePhase phase);


    // DISQUALIFIED if this key took them over the speed limit, or they already were
    TypedCharResult submit_char(const AccountId& id, char ch,
                                std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void set_max_wpm(int wpm);   // 0 = no limit. For tests, which type instantly.

    // Cancels the game and refunds every bet. Allowed any time before SETTLING.
    Result cancel();
    Result handle_disconnect(const AccountId& account_id);

    // Time-driven phase changes. The manager calls this regularly (e.g. every 100ms);
    Result tick(std::chrono::steady_clock::time_point now);
    // Never waits: if another thread is using the game it answers NONE, and you ask again next tick.
    TickWork work_due(std::chrono::steady_clock::time_point now) const;

    // Set while a SLOW tick is waiting for, or running on, the database thread
    bool tick_queued() const { return m_tick_queued; }
    void set_tick_queued(bool queued) { m_tick_queued = queued; }

    GameSummary summary() const;
    GameId id() const;
    GamePhase phase() const;
    std::size_t game_size() const;
    Passage passage() const;
    Pool* pool() const;
    std::unordered_map<AccountId, Competitor> competitors() const;
    std::unordered_map<AccountId, Spectator> spectators() const;
    bool all_ready() const;
    // Finishers in finish order, then everyone else by how far they got
    std::vector<RacerStatus> standings() const;
    // Time until the current phase's deadline, never negative. Only BETTING, COUNTDOWN and LIVE have one.
    std::chrono::milliseconds phase_time_left() const;
    std::chrono::milliseconds race_elapsed() const;   // since LIVE began; 0 before that

private:
    bool valid_transition(GamePhase from, GamePhase to) const;

    // Any locked function expects the mutex to already be held when entering the function.
    Result transition_locked(GamePhase phase, std::chrono::steady_clock::time_point now);
    Result tick_live_locked(std::chrono::steady_clock::time_point now);
    bool any_competitor_disconnected_locked() const;
    bool race_over_locked(std::chrono::steady_clock::time_point now) const;

    Result create_pool_locked();     // entering BETTING; uses m_ledger
    Result start_countdown_locked(); // entering COUNTDOWN; locks betting
    Result settle_locked();          // entering SETTLING; pays out based on m_finish_order
    Result cancel_locked();          // entering CANCELLED; refunds all bets

    Result assign_passage(); // called from the constructor

    // games / game_results rows. Insert on entering BETTING; the end-of-game updates are best-effort.
    Result record_start_locked();
    Result record_finish_locked();
    Result record_cancel_locked();

    // Next ID to hand out. Shared by all games; atomic so concurrent creates never get the same ID.
    static std::atomic<GameId> s_next_id;

    mutable std::mutex m_mutex;
    GameId m_game_id;
    // Written with m_mutex held. Atomic so phase() doesn't have to wait for a database write to finish.
    std::atomic<GamePhase> m_phase = GamePhase::WAITING_FOR_PLAYERS;
    std::atomic<bool> m_tick_queued = false;
    std::size_t m_game_size; // the number of users needed to begin the game
    Ledger* m_ledger;        // shared ledger, owned by the server; used to create the pool
    Passage m_passage;
    std::unordered_map<AccountId, Competitor> m_competitors; //
    std::unordered_map<AccountId, Spectator> m_spectators; //
    std::unique_ptr<Pool> m_pool;                   // created on entering BETTING
    // When the current phase ends: BETTING/COUNTDOWN set on entry; LIVE set by the first finisher.
    std::chrono::steady_clock::time_point m_phase_deadline;
    int m_max_wpm = MAX_WPM;
    bool too_fast_locked(const Competitor& c, std::chrono::steady_clock::time_point now) const;
    std::chrono::steady_clock::time_point m_race_start;
    std::int64_t m_started_at_ms = 0;   // wall-clock race start for the DB; 0 = never went LIVE
    std::vector<AccountId> m_finish_order;
    int m_next_bet = 1;                 // numbers the bet ids made by set_bet
};


#endif
