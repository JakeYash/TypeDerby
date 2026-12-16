#ifndef GAMEMANAGER_H
#define GAMEMANAGER_H

#include "common.h"
#include "game.h"
#include "ledger.h"
#include <functional>
#include <iostream>

inline constexpr std::chrono::seconds RESULTS_GRACE{120}; // keep the game around for 2 minutes after it finishes.

class GameManager {
public:
    explicit GameManager(Ledger* ledger);

    std::pair<Result, GameId> create_game(std::size_t game_size);
    Result join_as_competitor(GameId id, int fd, const AccountId& acct);
    Result join_as_spectator(GameId id, int fd, const AccountId& acct);
    // Joins the fullest waiting game that still has a free slot, or creates a new one of
    // `game_size` if there isn't any. Returns the game joined, or the error with -1.
    std::pair<Result, GameId> quick_join(int fd, const AccountId& acct, std::size_t game_size = 2);
    Result leave(const AccountId& acct);
    Result on_disconnect(const AccountId& acct);  // server calls this when a socket closes

    std::shared_ptr<Game> find(GameId id);
    std::shared_ptr<Game> game_for(const AccountId& acct);
    std::vector<GameSummary> list_games() const;
    std::vector<std::shared_ptr<Game>> games() const;   // every game, including ended ones not removed yet

    // Advance phases by deadline and remove finished games. Returns every game whose phase changed
    // since the last tick, whatever changed it (deadline, ready-up, disconnect), so the server can announce it.
    std::vector<std::shared_ptr<Game>> tick();
    // Same, at a given time (lets tests skip ahead). If run_slow is given, payouts and refunds are passed
    // to it to run on another thread, and that game is reported by a later tick, once they're done.
    using RunSlow = std::function<void(std::function<void()>)>;
    std::vector<std::shared_ptr<Game>> tick(std::chrono::steady_clock::time_point now, const RunSlow& run_slow = {});

private:
    mutable std::mutex m_mutex;          // protects the maps only
    Ledger* m_ledger;
    std::unordered_map<GameId, std::shared_ptr<Game>> m_games;
    std::unordered_map<AccountId, GameId> m_player_game;   // which game each user is in
    std::unordered_map<GameId, std::chrono::steady_clock::time_point> m_ended_at;
    std::unordered_map<GameId, GamePhase> m_last_phase;    // last phase tick() reported for each game
};


#endif