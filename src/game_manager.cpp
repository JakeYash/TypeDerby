#include <algorithm>
#include "game_manager.h"



GameManager::GameManager(Ledger* ledger){
    m_ledger = ledger;
    Game::seed_next_id_from_db();   // so IDs carry on from the last run instead of restarting at 1
    if (m_ledger) Game::recover_unfinished_games(*m_ledger);
}


std::pair<Result, GameId> GameManager::create_game(std::size_t game_size){
    if (game_size < 2) return {Result::INVALID_REQUEST, -1};
    
    std::shared_ptr<Game> game;
    try {
        game = std::make_shared<Game>(game_size, m_ledger);   // slow (SQLite), so outside the lock
    } catch (const std::runtime_error&) {
        return {Result::NO_PASSAGE_FOUND, -1};
    }

    GameId id = game->id();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_games[id] = game;
    return {Result::OK, id};
}


Result GameManager::join_as_competitor(GameId id, int fd, const AccountId& acct){
    std::shared_ptr<Game> game;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Already in a game (this one or another): must leave first.
        if (m_player_game.count(acct)) return Result::INVALID_REQUEST;

        auto it = m_games.find(id);
        if (it == m_games.end()) return Result::NO_SUCH_GAME;
        game = it->second;

        m_player_game[acct] = id;   // reserve now so a second join can't slip in
    }

    // Outside the manager lock: Game has its own mutex.
    Result r = game->add_competitor(fd, acct);
    if (r != Result::OK) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_player_game.erase(acct);  // game said no (full, wrong phase): undo the reservation
    }
    return r;
}


Result GameManager::join_as_spectator(GameId id, int fd, const AccountId& acct){
    std::shared_ptr<Game> game;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Already in a game (this one or another): must leave first.
        if (m_player_game.count(acct)) return Result::INVALID_REQUEST;

        auto it = m_games.find(id);
        if (it == m_games.end()) return Result::NO_SUCH_GAME;
        game = it->second;

        m_player_game[acct] = id;   // reserve now so a second join can't slip in
    }

    // Outside the manager lock: Game has its own mutex.
    Result r = game->add_spectator(fd, acct);
    if (r != Result::OK) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_player_game.erase(acct);  // If rejected we unwind the addition
    }
    return r;
}


std::pair<Result, GameId> GameManager::quick_join(int fd, const AccountId& acct, std::size_t game_size){
    if (game_for(acct)) return {Result::INVALID_REQUEST, -1};   // already in a game: must leave first

    // Open games, fullest first so games start sooner instead of everyone waiting in separate ones
    std::vector<GameSummary> open;
    for (const GameSummary& s : list_games()) {
        if (s.phase == GamePhase::WAITING_FOR_PLAYERS && s.competitors < s.game_size) open.push_back(s);
    }
    std::sort(open.begin(), open.end(), [](const GameSummary& a, const GameSummary& b) {
        return a.competitors > b.competitors;
    });

    // The list is only a snapshot: another player can take the last slot first. join_as_competitor
    // re-checks under the locks, so on GAME_FULL / WRONG_PHASE just try the next one.
    for (const GameSummary& s : open) {
        Result r = join_as_competitor(s.id, fd, acct);
        if (r == Result::OK) return {Result::OK, s.id};
        if (r == Result::INVALID_REQUEST) return {r, -1};   // joined something else meanwhile
    }

    // Nothing open: start a new game and take the first slot
    auto [created, id] = create_game(game_size);
    if (created != Result::OK) return {created, -1};
    Result r = join_as_competitor(id, fd, acct);
    if (r != Result::OK) return {r, -1};
    return {Result::OK, id};
}


Result GameManager::leave(const AccountId& acct){
    std::shared_ptr<Game> game;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_player_game.find(acct);
        if (it == m_player_game.end()) return Result::NOT_FOUND;   // not in a game

        auto g = m_games.find(it->second);
        if (g == m_games.end()) {             // game already removed (e.g. by tick)
            m_player_game.erase(it);          // just clean up the stale entry
            return Result::OK;
        }
        game = g->second;
    }

    // Outside the manager lock. Try spectator first; if they aren't one, they're a competitor.
    Result r = game->remove_spectator(acct);
    if (r == Result::NOT_FOUND) r = game->remove_competitor(acct);
    if (r != Result::OK) return r;            // e.g. WRONG_PHASE: competitor can't leave mid-race

    std::lock_guard<std::mutex> lock(m_mutex);
    m_player_game.erase(acct);
    return Result::OK;
}


Result GameManager::on_disconnect(const AccountId& acct) {
    std::shared_ptr<Game> game;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_player_game.find(acct);
        if (it == m_player_game.end()) return Result::NOT_FOUND;   // not in a game

        auto g = m_games.find(it->second);
        if (g != m_games.end()) game = g->second;
        m_player_game.erase(it);       // always erase since the socket is gone
    }

    if (!game) return Result::OK;      // game already removed (e.g. by tick)
    return game->handle_disconnect(acct);   // caller can log a failure; nothing to undo here
}



std::shared_ptr<Game> GameManager::find(GameId id){
    std::lock_guard<std::mutex> lock(m_mutex);
    auto g = m_games.find(id);
    if (g != m_games.end()) return g->second;
    return nullptr;
}


std::shared_ptr<Game> GameManager::game_for(const AccountId& acct){
    std::lock_guard<std::mutex> lock(m_mutex);
    auto p = m_player_game.find(acct);
    if (p == m_player_game.end()) return nullptr;
    
    // if the player is found we need to see which game they were in
    auto g = m_games.find(p->second);
    if (g != m_games.end()) return g->second;
    return nullptr;
}


std::vector<std::shared_ptr<Game>> GameManager::games() const{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::shared_ptr<Game>> out;
    for (const auto& [id, g] : m_games) out.push_back(g);
    return out;
}


std::vector<GameSummary> GameManager::list_games() const{
    std::vector<GameSummary> out;
    for (const auto& g : games()) {
        GameSummary s = g->summary();
        if (s.phase != GamePhase::FINISHED && s.phase != GamePhase::CANCELLED)
            out.push_back(s);
    }
    return out;
}

std::vector<std::shared_ptr<Game>> GameManager::tick(){
    return tick(std::chrono::steady_clock::now());
}


std::vector<std::shared_ptr<Game>> GameManager::tick(std::chrono::steady_clock::time_point now, const RunSlow& run_slow){
    // This functions should be called regularly (e.g. every 100ms) to advance the phases of games by their deadlines and remove finished games.
    std::vector<GameId> ended;
    std::vector<std::shared_ptr<Game>> changed;

    auto run_tick = [now](const std::shared_ptr<Game>& g) {
        Result r = g->tick(now);
        if (r != Result::OK) std::cerr << "game " << g->id() << " tick failed: " << r << " (retrying next tick)\n";
    };

    for (const auto& g : games()){
        if (g->tick_queued()) continue;   // still being paid out or refunded on the other thread

        if (!run_slow) run_tick(g);
        else {
            TickWork work = g->work_due(now);
            if (work == TickWork::QUICK) run_tick(g);
            else if (work == TickWork::SLOW) {
                g->set_tick_queued(true);
                run_slow([g, run_tick] {
                    struct Unqueue { Game& game; ~Unqueue() { game.set_tick_queued(false); } } unqueue{*g};   // even if it throws
                    run_tick(g);
                });
                continue;
            }
        }

        GamePhase p = g->phase();   // read once: the phase could change between two calls
        if (p == GamePhase::FINISHED || p == GamePhase::CANCELLED) ended.push_back(g->id());

        std::lock_guard<std::mutex> lock(m_mutex);
        auto [it, added] = m_last_phase.try_emplace(g->id(), GamePhase::WAITING_FOR_PLAYERS);
        if (it->second != p) {
            it->second = p;
            changed.push_back(g);
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (GameId id : ended) {
        auto [it, first_time] = m_ended_at.try_emplace(id, now);

        if (first_time) {
            // Game just ended: free its players so they can join something else.
            for (auto p = m_player_game.begin(); p != m_player_game.end(); ) {
                if (p->second == id) p = m_player_game.erase(p);   // erase returns the next valid iterator
                else ++p;
            }
        }

        // Keep the game around for RESULTS_GRACE so clients can still see the results.
        if (now - it->second >= RESULTS_GRACE) {
            m_games.erase(id);
            m_last_phase.erase(id);
            m_ended_at.erase(it);
        }
    }
    return changed;
}                         
