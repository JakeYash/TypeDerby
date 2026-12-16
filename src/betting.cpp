#include "db.h"
#include "betting.h"
#include <functional>
#include <iostream>


// Bet history writes. They run after the ledger call succeeds and only record what happened,
// so a failure is logged and doesn't undo the bet. Runs `sql` once per binder, all in one transaction.
static void write_bets(const char* what, const char* sql, const std::vector<std::function<void(sqlite3_stmt*)>>& rows) {
    if (rows.empty()) return;

    sqlite3* db = casino_db();
    if (!db) {
        return;
    }

    sqlite3_stmt* stmt = nullptr;
    bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK;

    for (const auto& bind : rows) {
        if (!ok) break;
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        bind(stmt);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
    }

    if (ok) {
        ok = sqlite3_finalize(stmt) == SQLITE_OK;
        stmt = nullptr;   // finalized either way; don't do it again below
        ok = ok && sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    if (!ok) {
        std::cerr << what << ": " << sqlite3_errmsg(db) << '\n';
        sqlite3_finalize(stmt);   // safe on nullptr
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}


Pool::Pool(Ledger* ledger, GameId game_id, std::unordered_set<AccountId> competitors, Credits platform_fee_bps){
    m_ledger = ledger;
    m_game_id = game_id;
    m_competitors = competitors;
    m_fee_bps = platform_fee_bps;
}



Result Pool::validate_bet(const AccountId& bettor, const AccountId& competitor){
    if (!m_competitors.count(competitor)) return Result::INVALID_REQUEST;
    if (m_competitors.count(bettor) && competitor != bettor) return Result::INVALID_REQUEST;
    return Result::OK;
}



Result Pool::place_bet(const AccountId& bettor, const std::string& bet_id, const AccountId& competitor, Credits stake){
    std::lock_guard<std::mutex> lock(m_mutex);
    // first check if betting is open
    if (m_locked) return Result::BETTING_LOCKED;

    Result res = validate_bet(bettor, competitor);
    if ( res != Result::OK) return res;

    if (m_bets.count(bet_id)) return Result::DUPLICATE; // bet_id must be unique

    Result result = m_ledger->reserve("bet:" + std::to_string(m_game_id) + ":" + bet_id, bettor, stake);
    if (result != Result::OK) return result;

    //Build the bet object for later use
    Bet bet{bet_id, m_game_id, bettor, competitor, stake, BetStatus::PLACED, 0};
    // Add it to the individual bet map and the totals
    m_bets[bet_id] = bet;
    m_total_stakes[competitor] += stake;

    write_bets("place_bet",
        "INSERT INTO bets (bet_id, game_id, bettor, competitor, stake, status, created_at) VALUES (?, ?, ?, ?, ?, 'PLACED', ?);",
        {[&](sqlite3_stmt* s) {
            sqlite3_bind_text(s, 1, bet_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(s, 2, m_game_id);
            sqlite3_bind_int64(s, 3, bettor);
            sqlite3_bind_int64(s, 4, competitor);
            sqlite3_bind_int64(s, 5, stake);
            sqlite3_bind_int64(s, 6, now_unix_ms());
        }});
    return Result::OK;
}


void Pool::lock_betting(){
    std::lock_guard<std::mutex> lock(m_mutex);
    m_locked = true;
    return;
}


std::unordered_map<AccountId, Credits> Pool::get_bets() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total_stakes;
}


std::unordered_map<std::string, Bet> Pool::bets() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_bets;
}


Credits Pool::get_total_staked() const{
    Credits total_staked{0};
    for (const auto& entry : m_total_stakes) {
        total_staked += entry.second;
    }
    return total_staked;
}



Result Pool::settle(const AccountId& winner){
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_settled) return Result::DUPLICATE;                  // already paid out
    if (!m_locked) return Result::INVALID_REQUEST;            // betting must be closed first
    if (!m_competitors.count(winner)) return Result::INVALID_REQUEST;

    if (m_bets.empty()) {                                     // nobody bet: nothing to pay
        m_winner = winner;
        m_settled = true;
        return Result::OK;
    }

    Credits total_staked = get_total_staked();
    Credits winner_total_staked = 0;
    if (m_total_stakes.count(winner)) {
        winner_total_staked = m_total_stakes.at(winner);
    }

    Credits fee = total_staked * m_fee_bps / 10'000;
    Credits distributable = total_staked - fee;

    std::vector<Posting> postings;
    Credits paid_out = 0;

    for (auto& [key, bet] : m_bets) {
        if (bet.status != BetStatus::PLACED) continue;
        // every stake leaves reserved
        postings.push_back({bet.bettor, 0, -bet.stake, Reason::BET_SETTLED});

        Credits back = 0;
        Reason reason = Reason::BET_PAYOUT;

        if (winner_total_staked == 0) {
            // nobody backed the winner: everyone gets their stake
            back = bet.stake;
            reason = Reason::BET_REFUND;
        } else if (bet.competitor == winner) {
            // winner's backers split the pot by stake
            __int128 stake_128 = static_cast<__int128>(bet.stake); // need to up it to 128 so it doesn't overflow 
            __int128 payout_128 = stake_128 * distributable / winner_total_staked;
            back = static_cast<Credits>(payout_128);

        }

        if (back > 0) {
            postings.push_back({bet.bettor, back, 0, reason});
            paid_out += back;
            bet.payout = back; 
        }
    }

    // house gets the fee plus any rounding error remaining funds
    Credits house = total_staked - paid_out;
    if (house > 0) postings.push_back({HOUSE_ID, house, 0, Reason::PLATFORM_FEE});

    if (postings.empty()){
        m_winner = winner; 
        m_settled = true; 
        return Result::OK; 
    }
    
    Result r = m_ledger->apply("settle:" + std::to_string(m_game_id), postings);
    if (r == Result::OK) {
        std::vector<std::function<void(sqlite3_stmt*)>> rows;
        for (auto& [key, bet] : m_bets) {
            if (bet.status != BetStatus::PLACED) continue;
            if (winner_total_staked == 0)       bet.status = BetStatus::REFUNDED;
            else if (bet.competitor == winner)  bet.status = BetStatus::WON;
            else                                bet.status = BetStatus::LOST;

            rows.push_back([this, &bet](sqlite3_stmt* s) {
                sqlite3_bind_text(s, 1, bet_status_string(bet.status), -1, SQLITE_STATIC);
                sqlite3_bind_int64(s, 2, bet.payout);
                sqlite3_bind_int64(s, 3, m_game_id);
                sqlite3_bind_text(s, 4, bet.bet_id.c_str(), -1, SQLITE_TRANSIENT);
            });
        }
        write_bets("settle", "UPDATE bets SET status = ?, payout = ? WHERE game_id = ? AND bet_id = ?;", rows);
        m_winner = winner;
        m_settled = true;
        return Result::OK;
    }
    return r;
}



Result Pool::cancel_bet(const AccountId& bettor, const std::string& bet_id){
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_settled) return Result::DUPLICATE;                  
    if (m_locked) return Result::INVALID_REQUEST;           
    
    auto it = m_bets.find(bet_id);
    if (it == m_bets.end()) return Result::INVALID_REQUEST;

    Bet& saved_bet = it->second;
    if (saved_bet.bettor != bettor) return Result::INVALID_REQUEST; // can only cancel your own bet
    if (saved_bet.status != BetStatus::PLACED) return Result::INVALID_REQUEST;

    // Release the user's funds from their account
    Result r = m_ledger->refund("cancel:" + std::to_string(m_game_id) + ":" + bet_id, saved_bet.bettor, saved_bet.stake);
    if (r == Result::OK) {
        m_total_stakes[saved_bet.competitor] -= saved_bet.stake;
        saved_bet.status = BetStatus::CANCELLED;

        write_bets("cancel_bet", "UPDATE bets SET status = 'CANCELLED' WHERE game_id = ? AND bet_id = ?;",
            {[&](sqlite3_stmt* s) {
                sqlite3_bind_int64(s, 1, m_game_id);
                sqlite3_bind_text(s, 2, bet_id.c_str(), -1, SQLITE_TRANSIENT);
            }});
        return Result::OK;
    }

    return r;
}



Result Pool::cancel_all_bets(bool override_lock){
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_settled) return Result::DUPLICATE;                  
    if (m_locked && !override_lock) return Result::INVALID_REQUEST;  // we might change our mind and still want to be able to cancel all bets even if they have been locked         
    if (m_bets.empty()){
        m_settled = true; 
        return Result::OK;
    } 

    // Get all bets and carry out the refund process
    std::vector<Posting> postings;
    for (const auto& [key, bet] : m_bets) {
        if (bet.status != BetStatus::PLACED) continue;
        postings.push_back({bet.bettor, +bet.stake, -bet.stake, Reason::BET_REFUND});
    }

    if (postings.empty()){ 
        m_settled = true;
        return Result::OK; 
    }

    // Apply the refund postings to the ledger
    Result r = m_ledger->apply("cancel_all:" + std::to_string(m_game_id), postings);
    if (r == Result::OK) {
        for (auto& [key, bet] : m_bets){
            if (bet.status != BetStatus::PLACED) continue;
            bet.status = BetStatus::REFUNDED;
        }
        m_total_stakes.clear();
        m_settled = true;         // game is over, nothing else can happen to this pool

        write_bets("cancel_all_bets", "UPDATE bets SET status = 'REFUNDED' WHERE game_id = ? AND status = 'PLACED';",
            {[&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, m_game_id); }});
        return Result::OK;
    }
    return r;
}


Ledger* Pool::ledger() const{
    return m_ledger;
}


void Pool::print_bets() const{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::cout << "Bets for game " << m_game_id << ":\n";
    for (const auto& [bet_id, bet] : m_bets) {
        std::cout << "Bet ID: " << bet_id 
                  << ", Bettor: " << bet.bettor 
                  << ", Competitor: " << bet.competitor 
                  << ", Stake: " << format_credits(bet.stake)
                  << ", Status: ";
        switch (bet.status) {
            case BetStatus::PLACED: std::cout << "PLACED"; break;
            case BetStatus::CANCELLED: std::cout << "CANCELLED"; break;
            case BetStatus::REFUNDED: std::cout << "REFUNDED"; break;
            case BetStatus::WON: std::cout << "WON"; break;
            case BetStatus::LOST: std::cout << "LOST"; break;
        }
        std::cout << ", Payout: " << format_credits(bet.payout);
        std::cout << "\n";
    }
}
