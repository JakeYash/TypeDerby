#ifndef BETTING_H
#define BETTING_H

#include "common.h"
#include "ledger.h"
#include <optional>

inline constexpr Credits DEFAULT_FEE_BPS = 100;   // 1%


enum class BetStatus {
    PLACED, 
    CANCELLED, // Cancelled by user.
    REFUNDED, 
    WON, 
    LOST 
};


inline const char* bet_status_string(BetStatus s) {
    switch (s) {
        case BetStatus::PLACED:    return "PLACED";
        case BetStatus::CANCELLED: return "CANCELLED";
        case BetStatus::REFUNDED:  return "REFUNDED";
        case BetStatus::WON:       return "WON";
        case BetStatus::LOST:      return "LOST";
    }
    return "PLACED";
}


struct Bet {
    std::string bet_id;
    GameId game_id;      // copied from the owning Pool, so DB rows can be looked up by game
    AccountId bettor;
    AccountId competitor; // this is the person they bet on
    Credits stake;
    BetStatus status = BetStatus::PLACED;
    Credits payout = 0; // profit and loss, calculated at settlement
};



class Pool {
public:
    Pool(Ledger* ledger, GameId game_id, std::unordered_set<AccountId> competitors, Credits platform_fee_bps = DEFAULT_FEE_BPS);

    Result validate_bet(const AccountId& bettor, const AccountId& competitor);
    Result place_bet(const AccountId& bettor, const std::string& bet_id, const AccountId& competitor, Credits stake); // Reserving the user's funds from their account for this bet
    void lock_betting(); // no more bets can be placed after this point
    std::unordered_map<AccountId, Credits> get_bets() const; // returns a map of competitor -> total stake
    Credits get_total_staked() const;
    std::unordered_map<std::string, Bet> bets() const; // returns all bets placed in this pool

    Result settle(const AccountId& winner); // settles the pool, paying out the winner and house fee
    Result cancel_bet(const AccountId& bettor, const std::string& bet_id); // cancel 1 user's bet - we may allow this funtionality as we may allow user to do so before the lock
    Result cancel_all_bets(bool override_lock); // cancels all bets in this pool, refunding the users

    // Access m_ledger
    Ledger* ledger() const;

    void print_bets() const; // prints all bets in this pool to stdout

private:
    mutable std::mutex m_mutex;
    GameId m_game_id;
    Ledger* m_ledger;
    std::unordered_set<AccountId> m_competitors;
    bool m_locked = false;
    std::unordered_map<std::string, Bet> m_bets; // bet_id -> Bet
    std::unordered_map<AccountId, Credits> m_total_stakes; // competitor -> total
    bool m_settled = false;
    AccountId m_winner = -1;   // -1 until settled (0 is the house)
    Credits m_fee_bps = DEFAULT_FEE_BPS;

};

#endif