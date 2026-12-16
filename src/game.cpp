
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <sqlite3.h>
#include "db.h"
#include "game.h"


Adherent::Adherent(int fd, AccountId account_id){
    m_fd = fd;
    m_accountId = account_id;
}


std::atomic<GameId> Game::s_next_id{1};

void Game::seed_next_id(GameId last_used) {
    s_next_id = last_used + 1;
}


void Game::seed_next_id_from_db() {
    sqlite3* db = casino_db();
    if (!db) {
        return;
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(game_id), 0) FROM games;", -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "seed_next_id_from_db: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return;
    }

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        seed_next_id(static_cast<GameId>(sqlite3_column_int64(stmt, 0)));
    } else {
        std::cerr << "seed_next_id_from_db: query failed: " << sqlite3_errmsg(db) << '\n';
    }

    sqlite3_finalize(stmt);
}


void Game::recover_unfinished_games(Ledger& ledger) {
    sqlite3* db = casino_db();
    if (!db) {
        return;
    }

    // Runs one statement with an optional game_id bound to ?1 and returns every row as (col0, col1)
    auto query = [&](const char* sql, GameId game_id) {
        std::vector<std::pair<std::int64_t, std::int64_t>> rows;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "recover: prepare failed: " << sqlite3_errmsg(db) << '\n';
            return rows;
        }
        if (sqlite3_bind_parameter_count(stmt) > 0) sqlite3_bind_int64(stmt, 1, game_id);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            rows.push_back({sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1)});
        }
        sqlite3_finalize(stmt);   // finalize before ledger.apply, so this connection holds no lock
        return rows;
    };

    auto set_status = [&](GameId game_id, const char* status) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE games SET status = ?, ended_at = ? WHERE game_id = ?;", -1, &stmt, nullptr) != SQLITE_OK) return;
        sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, now_unix_ms());
        sqlite3_bind_int64(stmt, 3, game_id);
        if (sqlite3_step(stmt) != SQLITE_DONE) std::cerr << "recover: status update failed: " << sqlite3_errmsg(db) << '\n';
        sqlite3_finalize(stmt);
    };

    for (const auto& [game_id, unused] : query("SELECT game_id, 0 FROM games WHERE status = 'IN_PROGRESS';", 0)) {
        // Crashed after settle paid out but before the game was marked FINISHED: don't refund
        if (!query("SELECT 1, 0 FROM applied_requests WHERE request_id = 'settle:' || ?1;", game_id).empty()) {
            set_status(game_id, "FINISHED");
            continue;
        }

        // What each bettor still has reserved in this game: bets minus single-bet cancels
        std::vector<Posting> refunds;
        for (const auto& [account, reserved] : query(
                "SELECT account_id, SUM(delta_reserved) FROM ledger_entries "
                "WHERE request_id LIKE 'bet:' || ?1 || ':%' OR request_id LIKE 'cancel:' || ?1 || ':%' "
                "GROUP BY account_id HAVING SUM(delta_reserved) > 0;", game_id)) {
            refunds.push_back({account, +reserved, -reserved, Reason::BET_REFUND});
        }

        // Same request id the pool uses, so a game that was already refunded comes back DUPLICATE
        if (!refunds.empty()) {
            Result r = ledger.apply("cancel_all:" + std::to_string(game_id), refunds);
            if (r != Result::OK && r != Result::DUPLICATE) {
                std::cerr << "recover: refund failed for game " << game_id << ": " << r << '\n';
                continue;   // leave it IN_PROGRESS so the next startup tries again
            }
        }
        set_status(game_id, "CANCELLED");

        sqlite3_stmt* bets = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE bets SET status = 'REFUNDED' WHERE game_id = ? AND status = 'PLACED';", -1, &bets, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(bets, 1, game_id);
            if (sqlite3_step(bets) != SQLITE_DONE) std::cerr << "recover: bets update failed: " << sqlite3_errmsg(db) << '\n';
        }
        sqlite3_finalize(bets);
        std::cerr << "recover: cancelled game " << game_id << ", refunded " << refunds.size() << " bettor(s)\n";
    }

}


// Delegates to the constructor below; s_next_id++ reads and increments in one atomic step.
Game::Game(std::size_t game_size, Ledger* ledger)
    : Game(s_next_id++, game_size, ledger) {}


Game::Game(GameId game_id, std::size_t game_size, Ledger* ledger){
    m_game_id = game_id;
    m_game_size = game_size;
    m_ledger = ledger;
    // A game with no passage can't be raced, and this only fails if the passages
    // database is missing or empty: a server setup problem, so fail loudly.
    if (assign_passage() != Result::OK) {
        throw std::runtime_error("Game " + std::to_string(game_id) + ": could not load a passage");
    }
}


Result Game::add_competitor(int fd, const AccountId& account_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_phase != GamePhase::WAITING_FOR_PLAYERS) return Result::WRONG_PHASE;
    if (m_competitors.size() >= m_game_size)       return Result::GAME_FULL;

    auto [it, inserted] = m_competitors.try_emplace(account_id, fd, account_id); // this creates the Competitor object
    return inserted ? Result::OK : Result::DUPLICATE;
}



Result Game::add_spectator(int fd, const AccountId& account_id) {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_competitors.count(account_id)) return Result::DUPLICATE;   // already a competitor

    auto [it, inserted] = m_spectators.try_emplace(account_id, fd, account_id);
    return inserted ? Result::OK : Result::DUPLICATE;
}


Result Game::remove_competitor(AccountId account_id){
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_phase != GamePhase::WAITING_FOR_PLAYERS) return Result::WRONG_PHASE;

    if (m_competitors.erase(account_id) == 0) return Result::NOT_FOUND;   // Competitor not found in the map
    return Result::OK;
}


Result Game::remove_spectator(AccountId account_id){
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_spectators.erase(account_id) == 0) return Result::NOT_FOUND; 
    return Result::OK;
}


Result Game::set_ready_status(AccountId account_id, bool ready){
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_phase != GamePhase::WAITING_FOR_PLAYERS) return Result::WRONG_PHASE;
    if (m_game_size != m_competitors.size()) return Result::INVALID_REQUEST;

    auto it = m_competitors.find(account_id);
    if (it == m_competitors.end()) return Result::NOT_FOUND;   // Not 

    Competitor& c = it->second;  
    c.m_ready = ready;             // changes the stored Competitor

    // Before returning check if everyone is ready and change the phase if so
    if (all_ready()) transition_locked(GamePhase::BETTING, std::chrono::steady_clock::now());
    return Result::OK;
}


Result Game::place_bet(AccountId bettor, const std::string& bet_id, AccountId competitor, Credits stake){
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_pool) return Result::INVALID_REQUEST;  
    if (m_phase != GamePhase::BETTING) return Result::WRONG_PHASE;
    if (stake <= 0 || stake > INT64_MAX / CREDIT_SCALE) return Result::INVALID_AMOUNT;

    return m_pool->place_bet(bettor, bet_id, competitor, stake * CREDIT_SCALE); // whole credits -> units
}


// GamePlay
void Game::set_max_wpm(int wpm) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_max_wpm = wpm;
}


bool Game::too_fast_locked(const Competitor& c, std::chrono::steady_clock::time_point now) const {
    if (m_max_wpm == 0) return false;
    if (c.chars_correct < MIN_SPEED_CHARS && c.chars_correct < m_passage.length) return false;   // too early to tell
    const std::int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_race_start).count();
    // A word is 5 characters, so wpm = chars / 5 / (ms / 60000). Multiplied out to avoid dividing by 0.
    return static_cast<std::int64_t>(c.chars_correct) * 12000 > m_max_wpm * ms;
}


TypedCharResult Game::submit_char(const AccountId& id, char ch, std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_phase != GamePhase::LIVE) return TypedCharResult{Result::WRONG_PHASE, 0, false};
    auto it = m_competitors.find(id);
    if (it == m_competitors.end()) return TypedCharResult{Result::NOT_FOUND, 0, false};
    Competitor& c = it->second;
    if (c.finish_time) return TypedCharResult{Result::DUPLICATE, 0, false};              // already finished
    if (c.disqualified) return TypedCharResult{Result::DISQUALIFIED, 0, false};

    if (ch != m_passage.text[c.chars_correct]) {
        return TypedCharResult{Result::WRONG_CHAR, 0, false};                       // wrong key: doesn't count
    }

    // key_times is a ring: this key's slot still holds the key from BURST_CHARS ago, so compare, then replace it
    auto& slot = c.key_times[c.chars_correct % BURST_CHARS];
    const bool burst = m_max_wpm != 0 && c.chars_correct >= BURST_CHARS && now - slot < BURST_TIME;
    slot = now;
    c.chars_correct++;

    // Before the finish check, so a cheater can never win or start the finish timer
    if (burst || too_fast_locked(c, now)) {
        c.disqualified = true;
        return TypedCharResult{Result::DISQUALIFIED, c.chars_correct, false};
    }

    if (c.chars_correct == m_passage.length) {
        c.finish_time = now;
        m_finish_order.push_back(id);
        // First finisher starts the clock: everyone else gets FINISH_GRACE to finish.
        if (m_finish_order.size() == 1) m_phase_deadline = *c.finish_time + FINISH_GRACE;
    }
    return TypedCharResult{Result::OK, c.chars_correct, c.finish_time.has_value()};
}


// Legal phase moves. The game runs straight through
bool Game::valid_transition(GamePhase from, GamePhase to) const {
    switch (from) {
        case GamePhase::WAITING_FOR_PLAYERS: return to == GamePhase::BETTING || to == GamePhase::CANCELLED;
        case GamePhase::BETTING:             return to == GamePhase::COUNTDOWN || to == GamePhase::CANCELLED;
        case GamePhase::COUNTDOWN:           return to == GamePhase::LIVE      || to == GamePhase::CANCELLED;
        case GamePhase::LIVE:                return to == GamePhase::SETTLING  || to == GamePhase::CANCELLED;
        case GamePhase::SETTLING:            return to == GamePhase::FINISHED;
        case GamePhase::FINISHED:
        case GamePhase::CANCELLED:           return false;
    }
    return false;
}


Result Game::initiate_next_phase(GamePhase phase){
    // One lock for the whole transition, so no other thread can see the new phase before
    // its actions have run (e.g. BETTING with no pool yet).
    std::lock_guard<std::mutex> lock(m_mutex);
    return transition_locked(phase, std::chrono::steady_clock::now());
}


Result Game::transition_locked(GamePhase phase, std::chrono::steady_clock::time_point now){
    if (phase == m_phase) return Result::DUPLICATE;
    if (!valid_transition(m_phase, phase)) return Result::WRONG_PHASE;

    // Run the entry actions first and only switch phase if they succeed, so a failure
    // leaves the game where it was instead of half-way into the new phase.
    Result r = Result::OK;
    switch (phase) {
        case GamePhase::BETTING:   r = create_pool_locked();     break;
        case GamePhase::COUNTDOWN: r = start_countdown_locked(); break;
        case GamePhase::SETTLING:  r = settle_locked();          break;
        case GamePhase::CANCELLED: r = cancel_locked();          break;
        case GamePhase::FINISHED:  record_finish_locked();       break;   // best-effort: payout already done
        default:                                                 break;
    }
    if (r != Result::OK) return r;

    m_phase = phase;
    switch (phase) {
        case GamePhase::BETTING:   m_phase_deadline = now + BETTING_WINDOW;   break;
        case GamePhase::COUNTDOWN: m_phase_deadline = now + COUNTDOWN_LENGTH; break;
        case GamePhase::LIVE:{     
            m_race_start = now;   
            m_started_at_ms = now_unix_ms();
            m_phase_deadline = now + TIME_LIMIT;                     
            break; // deadline set by first finisher
        }
        default:                                                              break;
    }
    return Result::OK;
}


bool Game::any_competitor_disconnected_locked() const {
    for (const auto& [id, c] : m_competitors) {
        if (!c.m_connected) return true;
    }
    return false;
}


Result Game::tick(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (m_phase) {
        case GamePhase::BETTING:
        case GamePhase::COUNTDOWN:
            // Normally handle_disconnect already cancelled; this retries if that refund failed,
            // so a race never starts with a missing competitor.
            if (any_competitor_disconnected_locked()) return transition_locked(GamePhase::CANCELLED, now);
            if (now < m_phase_deadline) return Result::OK;
            return transition_locked(m_phase == GamePhase::BETTING ? GamePhase::COUNTDOWN : GamePhase::LIVE, now);

        case GamePhase::LIVE:
            return tick_live_locked(now);

        default:
            return Result::OK;   // WAITING waits on ready-ups; SETTLING/FINISHED/CANCELLED have nothing timed
    }
}


TickWork Game::work_due(std::chrono::steady_clock::time_point now) const {
    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (!lock) return TickWork::NONE;   // busy, most likely with a bet

    switch (m_phase) {
        case GamePhase::BETTING:
        case GamePhase::COUNTDOWN:
            if (any_competitor_disconnected_locked()) return TickWork::SLOW;   // cancel and refund
            return now < m_phase_deadline ? TickWork::NONE : TickWork::QUICK;
        case GamePhase::LIVE:
            return race_over_locked(now) ? TickWork::SLOW : TickWork::NONE;    // pay out or refund
        default:
            return TickWork::NONE;
    }
}


bool Game::race_over_locked(std::chrono::steady_clock::time_point now) const {
    if (now >= m_phase_deadline) return true;
    // Over once nobody is still typing: everyone has finished, left or been disqualified
    return std::none_of(m_competitors.begin(), m_competitors.end(), [](const auto& entry) {
        const Competitor& c = entry.second;
        return c.m_connected && !c.finish_time && !c.disqualified;
    });
}


Result Game::tick_live_locked(std::chrono::steady_clock::time_point now) {
    if (!race_over_locked(now)) return Result::OK;

    // Nobody finished, so there's no winner to pay: refund every bet.
    if (m_finish_order.empty()) return transition_locked(GamePhase::CANCELLED, now);

    Result r = transition_locked(GamePhase::SETTLING, now);   // payout triggered
    if (r != Result::OK) return r;
    return transition_locked(GamePhase::FINISHED, now);
}


Result Game::cancel_bet(AccountId bettor, const std::string& bet_id){
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_pool) return Result::INVALID_REQUEST;
    if (m_phase != GamePhase::BETTING) return Result::WRONG_PHASE;

    return m_pool->cancel_bet(bettor, bet_id);
}


Result Game::set_bet(AccountId bettor, AccountId competitor, Credits stake){
    std::lock_guard<std::mutex> lock(m_mutex);   // held throughout, so betting can't close between cancel and place
    if (!m_pool) return Result::INVALID_REQUEST;
    if (m_phase != GamePhase::BETTING) return Result::WRONG_PHASE;
    if (stake < 0 || stake > INT64_MAX / CREDIT_SCALE) return Result::INVALID_AMOUNT;
    stake *= CREDIT_SCALE;   // whole credits -> units

    std::vector<std::string> old_bets;
    Credits current = 0;
    for (const auto& [id, bet] : m_pool->bets()) {
        if (bet.bettor != bettor || bet.competitor != competitor || bet.status != BetStatus::PLACED) continue;
        old_bets.push_back(id);
        current += bet.stake;
    }
    if (stake == current) return Result::OK;

    // Check the new bet will be accepted before giving up the old one
    if (Result r = m_pool->validate_bet(bettor, competitor); r != Result::OK) return r;
    if (m_ledger->get_account_balance(bettor).available + current < stake) return Result::INSUFFICIENT_FUNDS;

    for (const std::string& id : old_bets) {
        if (Result r = m_pool->cancel_bet(bettor, id); r != Result::OK) return r;
    }
    if (stake == 0) return Result::OK;

    Result r;
    do {   // a client could have picked this bet id for itself, so move on if it's taken
        r = m_pool->place_bet(bettor, "set:" + std::to_string(bettor) + ":" + std::to_string(m_next_bet++), competitor, stake);
    } while (r == Result::DUPLICATE);
    return r;
}


Result Game::cancel() {
    return initiate_next_phase(GamePhase::CANCELLED);
}


Result Game::handle_disconnect(const AccountId& account_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_spectators.erase(account_id)) return Result::OK;

    auto it = m_competitors.find(account_id);
    if (it == m_competitors.end()) return Result::NOT_FOUND;
    Competitor& c = it->second;

    switch (m_phase) {
        case GamePhase::WAITING_FOR_PLAYERS:
            // No pool or bets yet, so just free the slot.
            m_competitors.erase(it);
            return Result::OK;

        case GamePhase::BETTING:
        case GamePhase::COUNTDOWN: {
            // Bets are on this player but the race hasn't started: cancel and refund everyone.
            c.m_connected = false;
            return transition_locked(GamePhase::CANCELLED, std::chrono::steady_clock::now());
        }

        case GamePhase::LIVE:
            // Stay in the race so pulling the plug can't dodge a loss. Without a finish_time
            // they settle as not finished.
            c.m_connected = false;
            return Result::OK;

        case GamePhase::SETTLING:
        case GamePhase::FINISHED:
        case GamePhase::CANCELLED:
            // Result is already decided; just stop sending to their (soon reused) fd.
            c.m_connected = false;
            return Result::OK;
    }
    return Result::OK;
}


Result Game::create_pool_locked() {
    if (!all_ready()) return Result::INVALID_REQUEST; // if everyone isn't ready we can't start the betting phase
    if (!m_ledger) return Result::INVALID_REQUEST;
    if (m_pool) return Result::INVALID_REQUEST;   // pool already exists

    // The games row has to exist before any bet can reference it
    Result r = record_start_locked();
    if (r != Result::OK) return r;

    std::unordered_set<AccountId> competitors_set;
    for (const auto& [id, c] : m_competitors){
        competitors_set.insert(id);
    }

    m_pool = std::make_unique<Pool>(m_ledger, m_game_id, competitors_set, DEFAULT_FEE_BPS);
    return Result::OK;
}


Result Game::start_countdown_locked() {
    if (!m_pool) return Result::INVALID_REQUEST;  // can't happen if we came through BETTING
    m_pool->lock_betting();                       // no bets once the countdown starts
    // need to trigger the countdown here
    return Result::OK;
}


Result Game::settle_locked(){
    if (!m_pool) return Result::INVALID_REQUEST;               // betting never started
    if (m_finish_order.empty()) return Result::INVALID_REQUEST; // nobody finished, no winner
    return m_pool->settle(m_finish_order[0]);
}


Result Game::cancel_locked() {
    if (!m_pool) return Result::OK;   // cancelled before BETTING: no bets to refund, and no games row

    // ("cancel_all:<game_id>"), so retrying after a failed refund never refunds twice.
    Result r = m_pool->cancel_all_bets(true);
    if (r == Result::DUPLICATE) r = Result::OK;   // pool already closed out
    if (r == Result::OK) record_cancel_locked();  // best-effort: refunds already done
    return r;
}


Result Game::record_start_locked() {
    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }

    const char* sql =
        "INSERT INTO games (game_id, passage_id, game_size, fee_bps, status, created_at) "
        "VALUES (?, ?, ?, ?, 'IN_PROGRESS', ?);";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "record_start: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return Result::DB_ERROR;
    }

    sqlite3_bind_int64(stmt, 1, m_game_id);
    sqlite3_bind_int64(stmt, 2, std::stoll(m_passage.p_id));
    sqlite3_bind_int64(stmt, 3, static_cast<std::int64_t>(m_game_size));
    sqlite3_bind_int64(stmt, 4, DEFAULT_FEE_BPS);
    sqlite3_bind_int64(stmt, 5, now_unix_ms());

    int rc = sqlite3_step(stmt);
    Result result = Result::OK;
    if (rc != SQLITE_DONE) {
        std::cerr << "record_start: insert failed for game " << m_game_id << ": " << sqlite3_errmsg(db) << '\n';
        result = rc == SQLITE_CONSTRAINT ? Result::DUPLICATE : Result::DB_ERROR;
    }

    sqlite3_finalize(stmt);
    return result;
}


Result Game::record_finish_locked() {
    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }

    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        std::cerr << "record_finish: begin failed: " << sqlite3_errmsg(db) << '\n';
        return Result::DB_ERROR;
    }

    sqlite3_stmt* update_game = nullptr;
    sqlite3_stmt* insert_result = nullptr;

    // Rolls back, cleans up, and returns DB_ERROR
    auto fail = [&]() -> Result {
        std::cerr << "record_finish: game " << m_game_id << ": " << sqlite3_errmsg(db) << '\n';
        sqlite3_finalize(update_game);
        sqlite3_finalize(insert_result);
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        return Result::DB_ERROR;
    };

    if (sqlite3_prepare_v2(db, "UPDATE games SET status = 'FINISHED', winner = ?, started_at = ?, ended_at = ? WHERE game_id = ?;", -1, &update_game, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT INTO game_results (game_id, account_id, place, finish_ms, chars_correct, disconnected) VALUES (?, ?, ?, ?, ?, ?);", -1, &insert_result, nullptr) != SQLITE_OK) {
        return fail();
    }

    if (m_finish_order.empty()) sqlite3_bind_null(update_game, 1);
    else                        sqlite3_bind_int64(update_game, 1, m_finish_order[0]);
    if (m_started_at_ms == 0)   sqlite3_bind_null(update_game, 2);
    else                        sqlite3_bind_int64(update_game, 2, m_started_at_ms);
    sqlite3_bind_int64(update_game, 3, now_unix_ms());
    sqlite3_bind_int64(update_game, 4, m_game_id);
    if (sqlite3_step(update_game) != SQLITE_DONE) return fail();

    for (const auto& [id, c] : m_competitors) {
        sqlite3_reset(insert_result);
        sqlite3_bind_int64(insert_result, 1, m_game_id);
        sqlite3_bind_int64(insert_result, 2, id);

        // place is 1-based finish order; NULL (with finish_ms) if they didn't finish
        auto pos = std::find(m_finish_order.begin(), m_finish_order.end(), id);
        if (pos == m_finish_order.end() || !c.finish_time) {
            sqlite3_bind_null(insert_result, 3);
            sqlite3_bind_null(insert_result, 4);
        } else {
            sqlite3_bind_int64(insert_result, 3, (pos - m_finish_order.begin()) + 1);
            sqlite3_bind_int64(insert_result, 4, std::chrono::duration_cast<std::chrono::milliseconds>(*c.finish_time - m_race_start).count());
        }
        sqlite3_bind_int64(insert_result, 5, static_cast<std::int64_t>(c.chars_correct));
        sqlite3_bind_int(insert_result, 6, c.m_connected ? 0 : 1);

        if (sqlite3_step(insert_result) != SQLITE_DONE) return fail();
    }

    sqlite3_finalize(update_game);
    sqlite3_finalize(insert_result);
    update_game = insert_result = nullptr;
    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) return fail();
    return Result::OK;
}


Result Game::record_cancel_locked() {
    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE games SET status = 'CANCELLED', started_at = ?, ended_at = ? WHERE game_id = ?;", -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "record_cancel: prepare failed: " << sqlite3_errmsg(db) << '\n';
        return Result::DB_ERROR;
    }

    if (m_started_at_ms == 0) sqlite3_bind_null(stmt, 1);
    else                      sqlite3_bind_int64(stmt, 1, m_started_at_ms);
    sqlite3_bind_int64(stmt, 2, now_unix_ms());
    sqlite3_bind_int64(stmt, 3, m_game_id);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "record_cancel: update failed for game " << m_game_id << ": " << sqlite3_errmsg(db) << '\n';
        
        sqlite3_finalize(stmt);
        return Result::DB_ERROR;
    }

    sqlite3_finalize(stmt);

    return Result::OK;
}


// Picks a random passage from the passages database (built by tools/build_passages.py)
// and stores it in m_passage.
//
// Each call opens its own read-only connection, so games on different threads never
// share an sqlite3 handle. Opening is cheap compared to how often games are created.
Result Game::assign_passage(){
    sqlite3* db = passages_db();
    if (!db) {
        return Result::NOT_FOUND;
    }

    const char* sql = "SELECT passage_id, text FROM passages ORDER BY RANDOM() LIMIT 1;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "assign_passage: query failed: " << sqlite3_errmsg(db) << std::endl;
        return Result::NOT_FOUND;
    }

    Passage passage;
    bool found = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        passage.p_id = std::to_string(sqlite3_column_int64(stmt, 0));
        // sqlite3_column_text gives a pointer to SQLite's own buffer (freed by sqlite3_finalize),
        // so copy it into a std::string we own.
        const char* raw_text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (raw_text) {   // NULL if the column is NULL or SQLite ran out of memory
            passage.text = std::string(raw_text);
            passage.length = passage.text.size();
            found = true;
        }
    }

    sqlite3_finalize(stmt);

    if (!found) return Result::NOT_FOUND;   // table is empty

    // Only hold the lock while writing the member, not during the database work.
    std::lock_guard<std::mutex> lock(m_mutex);
    m_passage = std::move(passage);
    return Result::OK;
}


GameSummary Game::summary() const {
    std::lock_guard<std::mutex> lock(m_mutex);   
    return {m_game_id, m_phase, m_competitors.size(), m_game_size, m_spectators.size()};
}


// The id, size and passage never change once the game is built, so reading them needs no lock
GameId Game::id() const {
    return m_game_id;
}


GamePhase Game::phase() const {
    return m_phase;
}


std::size_t Game::game_size() const {
    return m_game_size;
}


Passage Game::passage() const {
    return m_passage;
}


Pool* Game::pool() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pool.get();
}


std::unordered_map<AccountId, Competitor> Game::competitors() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_competitors;
}


std::vector<RacerStatus> Game::standings() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<RacerStatus> out;

    for (const AccountId& id : m_finish_order) {
        const Competitor& c = m_competitors.at(id);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*c.finish_time - m_race_start).count();
        out.push_back({id, c.chars_correct, c.m_connected, out.size() + 1, ms});
    }

    const std::size_t finishers = out.size();
    for (const auto& [id, c] : m_competitors) {
        if (!c.finish_time) out.push_back({id, c.chars_correct, c.m_connected, 0, std::nullopt, c.disqualified});
    }
    std::sort(out.begin() + finishers, out.end(), [](const RacerStatus& a, const RacerStatus& b) {
        if (a.disqualified != b.disqualified) return b.disqualified;   // disqualified racers go last
        if (a.chars_correct != b.chars_correct) return a.chars_correct > b.chars_correct;
        return a.id < b.id;   // ties in a fixed order, so positions don't flicker
    });
    return out;
}


std::chrono::milliseconds Game::phase_time_left() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_phase != GamePhase::BETTING && m_phase != GamePhase::COUNTDOWN && m_phase != GamePhase::LIVE) return std::chrono::milliseconds{0};
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(m_phase_deadline - std::chrono::steady_clock::now());
    return std::max(left, std::chrono::milliseconds{0});
}


std::chrono::milliseconds Game::race_elapsed() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_started_at_ms == 0) return std::chrono::milliseconds{0};
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_race_start);
}


bool Game::all_ready() const{
    for (const auto& [key, value] : m_competitors) {
        if (value.m_ready == false) return false;
    }
    return true;
}


std::unordered_map<AccountId, Spectator> Game::spectators() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_spectators;
}
