/*
** From Beej's Guide to Network Programming, §6.1 "A Simple Stream Server"
** https://beej.us/guide/bgnet/source/examples/server.c  (public domain)
*/

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <signal.h>
#include <thread>
#include <mutex>
#include <utility>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <fcntl.h>
#include <optional>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <nlohmann/json.hpp>
#include "server.h"


void add_client(int fd){
    static std::uint64_t next_id = 1;
    clients[fd].id = next_id++;
    clients[fd].name = "user" + std::to_string(fd);
}


void remove_client(int fd){
    clients.erase(fd);
}


void set_name(int fd, const std::string& name){
    clients[fd].name = name;
}


void set_channel(int fd, const std::string& channel){
    clients[fd].channel = channel;
}


std::string get_name(int fd){
    return clients[fd].name;
}

std::string get_channel(int fd){
    return clients[fd].channel;
}


// Basically exists to add \n so client can parse correctly
void send_json(int epfd, int fd, const json& j){
    queue_msg(epfd, fd, j.dump() + "\n");
}


// send j to everyone in the sender's channel
void broadcast_from(int epfd, int sender_fd, const json& j, bool include_sender){
    std::string channel = clients[sender_fd].channel;

    for (auto& [fd, c] : clients){
        if ((fd != sender_fd || include_sender) && c.channel == channel)
            send_json(epfd, fd, j);
    }
}


// Send to one person in a game. Checks the fd still belongs to them: they may have disconnected with
// the database thread still to take them out of the game, and the fd may be someone else's by now.
static void send_to_member(int epfd, const Adherent& a, const json& j) {
    auto it = clients.find(a.m_fd);
    if (a.m_connected && it != clients.end() && it->second.account == a.m_accountId) send_json(epfd, a.m_fd, j);
}


// send j to every competitor and spectator in a game
static void broadcast_game(int epfd, const Game& game, const json& j) {
    for (const auto& [id, c] : game.competitors()) send_to_member(epfd, c, j);
    for (const auto& [id, s] : game.spectators())  send_to_member(epfd, s, j);
}


bool LoopTasks::open() {
    m_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    return m_fd != -1;
}


void LoopTasks::post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tasks.push_back(std::move(task));
    }
    std::uint64_t one = 1;
    if (write(m_fd, &one, sizeof one) == -1 && errno != EAGAIN) perror("eventfd write");   // EAGAIN: already awake
}


void LoopTasks::run() {
    // Reset the eventfd before taking the tasks: one posted in between then just wakes us again
    std::uint64_t count;
    if (read(m_fd, &count, sizeof count) == -1 && errno != EAGAIN) perror("eventfd read");

    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tasks.swap(m_tasks);
    }
    for (auto& task : tasks) task();   // without the lock, since a task may lead to another post
}


// On Linux this only affects the calling thread
void lower_thread_priority() {
    if (setpriority(PRIO_PROCESS, 0, 10) == -1) perror("setpriority");
}


// One per core, at least 2. Each hash also needs 64 MB of memory, so no more than 4.
int auth_thread_count() {
    return std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 2, 4);
}


// Handles a client's message on a worker thread.
//   work()            runs on the worker and returns a result. It must not touch sockets or `clients`.
//   done(to, result)  runs back on the event loop and replies. `to` is the client's fd, or -1 if they
//                     disconnected meanwhile (sending to -1 does nothing).
// The client's next messages wait until done has run, so their requests still happen in order.
template <typename Work, typename Done>
static void run_job(WorkerPool& pool, int epfd, int fd, const std::string& type, Work work, Done done) {
    Client& client = clients[fd];
    client.waiting = true;
    const std::uint64_t id = client.id;

    pool.submit([=]() -> WorkerPool::Finish {
        std::optional<decltype(work())> result;
        try {
            result = work();
        } catch (const std::exception& e) {
            std::cerr << type << " failed: " << e.what() << std::endl;
        }
        return [=] {
            auto it = clients.find(fd);
            const bool still_here = it != clients.end() && it->second.id == id;
            const int to = still_here ? fd : -1;

            if (result) done(to, *result);
            else send_json(epfd, to, {{"type", type}, {"result", "DB_ERROR"}, {"text", "something went wrong, try again"}});

            if (!still_here) return;
            clients[fd].waiting = false;
            process_lines(epfd, fd);   // whatever they sent while we were busy
        };
    });
}


// Call after a competitor joins: if they took the last slot, ask for ready-ups
static void announce_if_full(int epfd, GameId id) {
    auto game = backend->gm.find(id);
    if (!game) return;

    GameSummary s = game->summary();
    if (s.phase != GamePhase::WAITING_FOR_PLAYERS || s.competitors != s.game_size) return;

    broadcast_game(epfd, *game, {
        {"type", "game_full"},
        {"game_id", id},
        {"text", "Game is full! All competitors must ready up to begin."}
    });
}


// Usernames by account. They never change, so each is read from the database once at most, and
// logging in fills it in without reading at all. Only the event loop thread uses this.
static std::unordered_map<AccountId, std::string> account_names;

// Accounts banned since the server started. The database has every ban, and is what login checks; this
// also covers connections that were already logged in. Only the event loop thread uses it.
static std::unordered_set<AccountId> banned_accounts;

// Also works for players who have disconnected
static std::string account_name(AccountId id) {
    if (auto it = account_names.find(id); it != account_names.end()) return it->second;

    auto user = backend->users.find_user(id);
    if (!user) return "player " + std::to_string(id);   // not remembered, so a failed lookup is tried again
    return account_names[id] = user->username;
}


// Send the room who is in the game and who is ready. Call after anyone joins, leaves or readies up,
// so every client can redraw its lobby from one message.
static void broadcast_lobby(int epfd, const Game& game) {
    std::vector<std::pair<AccountId, bool>> racers;
    for (const auto& [id, c] : game.competitors()) racers.push_back({id, c.m_ready});
    std::sort(racers.begin(), racers.end());   // fixed order, so players don't jump around on screen

    json players = json::array();
    for (const auto& [id, ready] : racers)
        players.push_back({{"account_id", id}, {"name", account_name(id)}, {"ready", ready}});

    std::vector<AccountId> watching;
    for (const auto& [id, s] : game.spectators()) if (s.m_connected) watching.push_back(id);
    std::sort(watching.begin(), watching.end());
    json spectators = json::array();
    for (AccountId id : watching) spectators.push_back({{"account_id", id}, {"name", account_name(id)}});

    broadcast_game(epfd, game, {
        {"type", "lobby"},
        {"game_id", game.id()},
        {"game_size", game.game_size()},
        {"phase", std::string(game_phase_string(game.phase()))},
        {"players", players},
        {"spectators", spectators}
    });
}


// Send everyone in the game how much is bet on each racer, the total, and their own bets. Call
// when betting opens and after every bet or cancel. Pass only_fd to send it to just one person.
static void broadcast_pool(int epfd, const Game& game, int only_fd = -1) {
    Pool* pool = game.pool();
    if (!pool) return;   // betting hasn't opened

    Credits total = 0;
    std::unordered_map<AccountId, Credits> staked;
    std::unordered_map<AccountId, json> bets_by;   // bettor -> their bets
    for (const auto& [bet_id, bet] : pool->bets()) {
        if (bet.status == BetStatus::CANCELLED) continue;
        total += bet.stake;
        staked[bet.competitor] += bet.stake;
        json& mine = bets_by.try_emplace(bet.bettor, json::array()).first->second;
        mine.push_back({{"bet_id", bet_id}, {"competitor", bet.competitor}, {"stake", format_credits(bet.stake)}});
    }

    const auto competitors = game.competitors();
    json racers = json::array();
    for (const auto& [id, c] : competitors)
        racers.push_back({{"account_id", id}, {"staked", format_credits(staked[id])}});

    json j = {{"type", "pool"}, {"game_id", game.id()}, {"total", format_credits(total)}, {"racers", racers}};

    // my_bets differs for each person, so nobody is sent anyone else's individual bets
    auto send_to = [&](const Adherent& a) {
        if (only_fd != -1 && a.m_fd != only_fd) return;
        auto mine = bets_by.find(a.m_accountId);
        j["my_bets"] = mine == bets_by.end() ? json::array() : mine->second;
        send_to_member(epfd, a, j);
    };
    for (const auto& [id, c] : competitors) send_to(c);
    for (const auto& [id, s] : game.spectators()) send_to(s);
}


// Milliseconds -> whole seconds, rounded up, for on-screen timers
static long long seconds_left(const Game& game) {
    return std::chrono::ceil<std::chrono::seconds>(game.phase_time_left()).count();
}


// 42310 -> "42.31s"
static std::string format_race_time(std::int64_t ms) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.2fs", ms / 1000.0);
    return buf;
}


// Winnings with a sign: "+12.5000", "-3.0000", "0.0000"
static std::string format_net(Credits net) {
    if (net == 0) return format_credits(0);
    return net > 0 ? "+" + format_credits(net) : "-" + format_credits(-net);
}


// Tell the room someone crossed the line. Call right after their last correct character.
static void announce_finish(int epfd, const Game& game, AccountId id) {
    for (const RacerStatus& r : game.standings()) {
        if (r.id != id || !r.finish_ms) continue;
        std::string name = account_name(id);
        broadcast_game(epfd, game, {
            {"type", "player_finished"},
            {"game_id", game.id()},
            {"account_id", id},
            {"name", name},
            {"place", r.place},
            {"finish_ms", *r.finish_ms},
            {"seconds", seconds_left(game)},   // how long everyone else has left to finish
            {"text", name + " finished #" + std::to_string(r.place) + " in " + format_race_time(*r.finish_ms)}
        });
        return;
    }
}


// Final placings. place and finish_ms are null for anyone who didn't finish.
static json race_results(const Game& game) {
    json results = json::array();
    for (const RacerStatus& r : game.standings()) {
        json row = {
            {"account_id", r.id},
            {"name", account_name(r.id)},
            {"place", nullptr},
            {"finish_ms", nullptr},
            {"chars_correct", r.chars_correct},
            {"disconnected", !r.connected},
            {"disqualified", r.disqualified}
        };
        if (r.finish_ms) {
            row["place"] = r.place;
            row["finish_ms"] = *r.finish_ms;
        }
        results.push_back(row);
    }
    return results;
}


// What each bettor won or lost overall, biggest winner first. Only valid once the pool has settled.
static json betting_results(const Game& game) {
    std::unordered_map<AccountId, Credits> net;
    if (Pool* pool = game.pool()) {
        for (const auto& [bet_id, bet] : pool->bets()) {
            if (bet.status == BetStatus::CANCELLED) continue;   // taken back before the race
            net[bet.bettor] += bet.payout - bet.stake;          // payout includes the stake
        }
    }

    std::vector<std::pair<AccountId, Credits>> sorted(net.begin(), net.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    json results = json::array();
    for (const auto& [id, amount] : sorted)
        results.push_back({{"account_id", id}, {"name", account_name(id)}, {"net", format_net(amount)}});
    return results;
}


// Every racer's position, leader first
static json progress_message(const Game& game) {
    json racers = json::array();
    for (const RacerStatus& r : game.standings()) {
        json row = {{"account_id", r.id}, {"position", r.chars_correct}, {"finished", r.finish_ms.has_value()}, {"connected", r.connected},
                    {"disqualified", r.disqualified}};
        if (r.finish_ms) row["finish_ms"] = *r.finish_ms;
        racers.push_back(row);
    }
    return {{"type", "progress"}, {"game_id", game.id()}, {"length", game.passage().length}, {"racers", racers}};
}


// Send every LIVE game its racers' positions. Called once per tick; skips games where nobody
// has moved since the last one.
static void broadcast_progress(int epfd) {
    static std::unordered_map<GameId, json> last_sent;
    std::unordered_map<GameId, json> current;   // only LIVE games, so ended ones are forgotten

    for (const auto& game : backend->gm.games()) {
        if (game->phase() != GamePhase::LIVE || game->tick_queued()) continue;   // queued: being paid out right now

        json j = progress_message(*game);
        auto previous = last_sent.find(game->id());
        if (previous == last_sent.end() || previous->second != j) broadcast_game(epfd, *game, j);
        current[game->id()] = std::move(j);
    }
    last_sent = std::move(current);
}


// Describes the phase the game is in now; null if there's nothing to show for it
static json phase_message(const Game& game) {
    GamePhase p = game.phase();
    json j = {
        {"type", "phase"},
        {"game_id", game.id()},
        {"phase", std::string(game_phase_string(p))}
    };

    switch (p) {
        case GamePhase::BETTING:
            j["seconds"] = seconds_left(game);
            j["text"] = "Betting is open!";
            break;
        case GamePhase::COUNTDOWN:
            j["seconds"] = seconds_left(game);
            j["text"] = "Betting is closed. Race starts soon!";
            break;
        case GamePhase::LIVE:
            j["passage"] = game.passage().text;   // not sent earlier, so nobody can practise it
            j["elapsed_ms"] = game.race_elapsed().count();   // not 0 for a spectator who joins mid-race
            j["text"] = "GO!";
            break;
        case GamePhase::FINISHED:
            j["text"] = "Race finished!";
            j["results"] = race_results(game);
            j["winnings"] = betting_results(game);   // payouts are already done by now
            break;
        case GamePhase::CANCELLED:
            j["text"] = "Game cancelled. All bets refunded.";
            break;
        default:
            return nullptr;   // WAITING is covered by announce_if_full; SETTLING becomes FINISHED in the same tick
    }
    return j;
}


// Tell everyone in the game which phase it just entered. Called for each game tick() reports.
static void announce_phase(int epfd, const Game& game) {
    json j = phase_message(game);
    if (j.is_null()) return;
    broadcast_game(epfd, game, j);
    if (game.phase() == GamePhase::BETTING) broadcast_pool(epfd, game);
}


// Client should always be removed using this function so they're removed from the dict
void disconnect_client(int epfd, int fd){
    auto it = clients.find(fd);
    if (it != clients.end()) {
        if (it->second.account != -1) {
            // May refund a whole game, so it goes to the database thread. That also puts it after
            // anything this client asked for that's still in the queue.
            const AccountId acct = it->second.account;
            backend->db_worker.submit([epfd, acct]() -> WorkerPool::Finish {
                auto game = backend->gm.game_for(acct);   // look up first: on_disconnect forgets it
                backend->gm.on_disconnect(acct);
                return [epfd, game] { if (game) broadcast_lobby(epfd, *game); };
            });
        }
        broadcast_from(epfd, fd, {{"type", "system"}, {"text", get_name(fd) + " has disconnected"}});
    }

    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
    remove_client(fd);   // remove FIRST...
    close(fd);           // ...then close, so the fd number can't be reused while still in the list
}


// get sockaddr, IPv4 or IPv6:
void *get_in_addr(struct sockaddr *sa)
{
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in*)sa)->sin_addr);
    }

    return &(((struct sockaddr_in6*)sa)->sin6_addr);
}


// Reads "username" and "password"; false (and an error sent) if either is missing or empty
static bool read_credentials(int epfd, int fd, const json& j, const std::string& type,
                             std::string& username, std::string& password) {
    if (!j.contains("username") || !j["username"].is_string() ||
        !j.contains("password") || !j["password"].is_string()) {
        send_json(epfd, fd, {{"type", type}, {"result", "INVALID_REQUEST"}, {"text", "username and password are required"}});
        return false;
    }
    username = j["username"].get<std::string>();
    password = j["password"].get<std::string>();
    if (username.empty() || password.empty()) {
        send_json(epfd, fd, {{"type", type}, {"result", "INVALID_REQUEST"}, {"text", "username and password can't be empty"}});
        return false;
    }
    return true;
}


// Creates the user and their account (with the starting credits), then logs them in
static void handle_register(int epfd, int fd, const json& j) {
    if (clients[fd].account != -1) {
        send_json(epfd, fd, {{"type", "register"}, {"result", "INVALID_REQUEST"}, {"text", "already logged in"}});
        return;
    }
    std::string username, password;
    if (!read_credentials(epfd, fd, j, "register", username, password)) return;

    run_job(backend->auth_workers, epfd, fd, "register",
        [username, password] {
            AccountId id = -1;
            Result r = backend->users.create_user(username, password, Role::USER, id);
            if (r == Result::OK) r = backend->ledger.create_account(id, true);
            return std::pair{r, id};
        },
        [epfd, username](int to, const std::pair<Result, AccountId>& result) {
            auto [r, id] = result;
            if (to == -1) return;   // they left before we finished
            if (r == Result::OK) {
                clients[to].account = id;
                clients[to].name = username;
                account_names[id] = username;
            }
            send_json(epfd, to, {{"type", "register"}, {"result", std::string(result_string(r))}, {"account_id", id}});
        });
}


static void handle_login(int epfd, int fd, const json& j) {
    if (clients[fd].account != -1) {
        send_json(epfd, fd, {{"type", "login"}, {"result", "INVALID_REQUEST"}, {"text", "already logged in"}});
        return;
    }
    std::string username, password;
    if (!read_credentials(epfd, fd, j, "login", username, password)) return;

    run_job(backend->auth_workers, epfd, fd, "login",
        [username, password] {
            AccountId id = -1;
            Result r = backend->users.authenticate_user(username, password, id);
            return std::pair{r, id};
        },
        [epfd, username](int to, const std::pair<Result, AccountId>& result) {
            auto [r, id] = result;
            if (to == -1) return;   // they left before we finished
            if (banned_accounts.count(id)) r = Result::BANNED;   // banned while we were checking the password
            if (r == Result::BANNED) {
                send_json(epfd, to, {{"type", "login"}, {"result", "BANNED"}, {"text", "this account was terminated for breaking the rules"}});
                return;
            }
            if (r == Result::OK) {
                clients[to].account = id;
                clients[to].name = username;
                account_names[id] = username;
            }
            send_json(epfd, to, {{"type", "login"}, {"result", std::string(result_string(r))}, {"account_id", id}});
        });
}


static void handle_list_games(int epfd, int fd) {
    json games = json::array();
    for (const auto& game : backend->gm.list_games()) {
        games.push_back({
            {"id", game.id},
            {"size", game.game_size},
            {"phase", std::string(game_phase_string(game.phase))},
            {"competitors", game.competitors},
            {"spectators", game.spectators}
        });
    }
    send_json(epfd, fd, {{"type", "list_games"}, {"result", "OK"}, {"games", games}});
}


static void handle_balance(int epfd, int fd) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "balance"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    run_job(backend->db_worker, epfd, fd, "balance",
        [acct]() -> std::optional<Balance> {
            try { return backend->ledger.get_account_balance(acct); }
            catch (const std::out_of_range&) { return std::nullopt; }   // no such account
        },
        [epfd](int to, const std::optional<Balance>& balance) {
            if (!balance) {
                send_json(epfd, to, {{"type", "balance"}, {"result", "NO_SUCH_ACCOUNT"}, {"text", "account not found"}});
                return;
            }
            send_json(epfd, to, {{"type", "balance"}, {"result", "OK"},
                         {"balance", {{"available", format_credits(balance->available)}, {"reserved", format_credits(balance->reserved)}}}});
        });
}


// Creates a game of "game_size" and puts the creator in it as its first competitor
static void handle_create_game(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "create_game"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    // Check before creating: if the join failed afterwards, the empty game would never be cleaned up
    if (backend->gm.game_for(acct)) {
        send_json(epfd, fd, {{"type", "create_game"}, {"result", "INVALID_REQUEST"}, {"text", "already in a game"}});
        return;
    }
    if (!j.contains("game_size") || !j["game_size"].is_number_integer() || j["game_size"].get<long long>() < 2 || j["game_size"].get<long long>() > MAX_GAME_SIZE) {
        send_json(epfd, fd, {{"type", "create_game"}, {"result", "INVALID_REQUEST"}, {"text", "game_size must be between 2 and 20 mfs"}});
        return;
    }
    std::size_t game_size = j["game_size"].get<std::size_t>();

    run_job(backend->db_worker, epfd, fd, "create_game",   // picking a passage reads the database
        [fd, acct, game_size] {
            auto [r, id] = backend->gm.create_game(game_size);
            if (r == Result::OK) r = backend->gm.join_as_competitor(id, fd, acct);
            return std::pair{r, id};
        },
        [epfd, game_size](int to, const std::pair<Result, GameId>& result) {
            auto [r, id] = result;
            if (r != Result::OK) {
                send_json(epfd, to, {{"type", "create_game"}, {"result", std::string(result_string(r))}, {"text", "couldn't create the game"}});
                return;
            }
            send_json(epfd, to, {{"type", "create_game"}, {"result", "OK"}, {"game_id", id}, {"game_size", game_size}});
            if (auto game = backend->gm.find(id)) broadcast_lobby(epfd, *game);
        });
}


static void handle_join_game_comp(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "join_game_comp"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("game_id") || !j["game_id"].is_number_integer()) {
        send_json(epfd, fd, {{"type", "join_game_comp"}, {"result", "INVALID_REQUEST"}, {"text", "game_id is required"}});
        return;
    }
    GameId id = j["game_id"].get<GameId>();
    Result r = backend->gm.join_as_competitor(id, fd, acct);
    send_json(epfd, fd, {{"type", "join_game_comp"}, {"result", std::string(result_string(r))}, {"game_id", id}});
    if (r != Result::OK) return;
    if (auto game = backend->gm.find(id)) broadcast_lobby(epfd, *game);
    announce_if_full(epfd, id);
}


static void handle_quick_join(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "quick_join_comp"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    std::size_t game_size = 2;   // default
    if (j.contains("game_size") && j["game_size"].is_number_integer()) {
        game_size = j["game_size"].get<std::size_t>();
        if (game_size < 2 || game_size > MAX_GAME_SIZE) {
            send_json(epfd, fd, {{"type", "quick_join_comp"}, {"result", "INVALID_REQUEST"}, {"text", "game_size must be between 2 and 20 mfs"}});
            return;
        }
    }

    run_job(backend->db_worker, epfd, fd, "quick_join_comp",   // may create a game
        [fd, acct, game_size] { return backend->gm.quick_join(fd, acct, game_size); },
        [epfd](int to, const std::pair<Result, GameId>& result) {
            auto [r, id] = result;
            send_json(epfd, to, {{"type", "quick_join_comp"}, {"result", std::string(result_string(r))}, {"game_id", id}});
            if (r != Result::OK) return;
            if (auto game = backend->gm.find(id)) broadcast_lobby(epfd, *game);
            announce_if_full(epfd, id);
        });
}


static void handle_join_game_spectator(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "join_game_spectator"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("game_id") || !j["game_id"].is_number_integer()) {
        send_json(epfd, fd, {{"type", "join_game_spectator"}, {"result", "INVALID_REQUEST"}, {"text", "game_id is required"}});
        return;
    }
    GameId id = j["game_id"].get<GameId>();
    Result r = backend->gm.join_as_spectator(id, fd, acct);
    send_json(epfd, fd, {{"type", "join_game_spectator"}, {"result", std::string(result_string(r))}, {"game_id", id}});
    if (r != Result::OK) return;

    // Spectators can join at any point, so catch them up on everything already announced
    auto game = backend->gm.find(id);
    if (!game) return;
    broadcast_lobby(epfd, *game);
    json phase = phase_message(*game);
    if (!phase.is_null()) send_json(epfd, fd, phase);
    broadcast_pool(epfd, *game, fd);
    if (game->phase() == GamePhase::LIVE) send_json(epfd, fd, progress_message(*game));
}


static void handle_leave_game(int epfd, int fd) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "leave_game"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    auto game = backend->gm.game_for(acct);   // look up first: leave forgets it
    Result r = backend->gm.leave(acct);
    send_json(epfd, fd, {{"type", "leave_game"}, {"result", std::string(result_string(r))}});
    if (r == Result::OK && game) broadcast_lobby(epfd, *game);
}


static void handle_ready(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "ready"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("ready") || !j["ready"].is_boolean()) {
        send_json(epfd, fd, {{"type", "ready"}, {"result", "INVALID_REQUEST"}, {"text", "ready must be true or false"}});
        return;
    }
    bool ready = j["ready"].get<bool>();
    auto game = backend->gm.game_for(acct);
    run_job(backend->db_worker, epfd, fd, "ready",   // the last ready-up records the game in the database
        [game, acct, ready] { return game ? game->set_ready_status(acct, ready) : Result::NOT_FOUND; },
        [epfd, game, acct, ready](int to, Result r) {
            send_json(epfd, to, {{"type", "ready"}, {"result", std::string(result_string(r))}, {"ready", ready}});
            if (r != Result::OK) return;

            // If this was the last ready-up, the next tick announces that betting is open
            broadcast_game(epfd, *game, {
                {"type", "player_ready"},
                {"game_id", game->id()},
                {"account_id", acct},
                {"ready", ready},
                {"text", account_name(acct) + (ready ? " is ready" : " is not ready")}
            });
            broadcast_lobby(epfd, *game);
        });
}


static void handle_place_bet(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "place_bet"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("bet_id") || !j["bet_id"].is_string() ||
        !j.contains("competitor") || !j["competitor"].is_number_integer() ||
        !j.contains("stake") || !j["stake"].is_number_integer()) {
        send_json(epfd, fd, {{"type", "place_bet"}, {"result", "INVALID_REQUEST"}, {"text", "bet_id, competitor and stake are required"}});
        return;
    }
    std::string bet_id = j["bet_id"].get<std::string>();
    AccountId competitor = j["competitor"].get<AccountId>();
    Credits stake = j["stake"].get<Credits>();

    auto game = backend->gm.game_for(acct);
    run_job(backend->db_worker, epfd, fd, "place_bet",
        [game, acct, bet_id, competitor, stake] { return game ? game->place_bet(acct, bet_id, competitor, stake) : Result::NOT_FOUND; },
        [epfd, game, bet_id](int to, Result r) {
            send_json(epfd, to, {{"type", "place_bet"}, {"result", std::string(result_string(r))}, {"bet_id", bet_id}});
            if (r == Result::OK) broadcast_pool(epfd, *game);
        });
}


// Changes the sender's total bet on one racer to "stake" whole credits, up or down. 0 removes it.
static void handle_set_bet(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "set_bet"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("competitor") || !j["competitor"].is_number_integer() ||
        !j.contains("stake") || !j["stake"].is_number_integer()) {
        send_json(epfd, fd, {{"type", "set_bet"}, {"result", "INVALID_REQUEST"}, {"text", "competitor and stake are required"}});
        return;
    }
    AccountId competitor = j["competitor"].get<AccountId>();
    Credits stake = j["stake"].get<Credits>();

    auto game = backend->gm.game_for(acct);
    run_job(backend->db_worker, epfd, fd, "set_bet",
        [game, acct, competitor, stake] { return game ? game->set_bet(acct, competitor, stake) : Result::NOT_FOUND; },
        [epfd, game, competitor, stake](int to, Result r) {
            send_json(epfd, to, {{"type", "set_bet"}, {"result", std::string(result_string(r))}, {"competitor", competitor}, {"stake", stake}});
            if (r == Result::OK) broadcast_pool(epfd, *game);
        });
}


static void handle_cancel_bet(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "cancel_bet"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("bet_id") || !j["bet_id"].is_string()) {
        send_json(epfd, fd, {{"type", "cancel_bet"}, {"result", "INVALID_REQUEST"}, {"text", "bet_id is required"}});
        return;
    }
    std::string bet_id = j["bet_id"].get<std::string>();

    auto game = backend->gm.game_for(acct);
    run_job(backend->db_worker, epfd, fd, "cancel_bet",
        [game, acct, bet_id] { return game ? game->cancel_bet(acct, bet_id) : Result::NOT_FOUND; },
        [epfd, game, bet_id](int to, Result r) {
            send_json(epfd, to, {{"type", "cancel_bet"}, {"result", std::string(result_string(r))}, {"bet_id", bet_id}});
            if (r == Result::OK) broadcast_pool(epfd, *game);
        });
}


static void handle_submit_char(int epfd, int fd, const json& j) {
    const AccountId acct = clients[fd].account;
    if (acct == -1) {
        send_json(epfd, fd, {{"type", "submit_char"}, {"result", "INVALID_REQUEST"}, {"text", "log in first"}});
        return;
    }
    if (!j.contains("char") || !j["char"].is_string() || j["char"].get<std::string>().size() != 1) {
        send_json(epfd, fd, {{"type", "submit_char"}, {"result", "INVALID_REQUEST"}, {"text", "char must be a single character"}});
        return;
    }
    char c = j["char"].get<std::string>()[0];

    auto game = backend->gm.game_for(acct);
    TypedCharResult t = game ? game->submit_char(acct, c) : TypedCharResult{Result::NOT_FOUND, 0, false};
    json reply = {{"type", "submit_char"}, {"result", std::string(result_string(t.result))}, {"char", std::string(1, c)}, {"finished", t.finished}};
    if (t.result == Result::OK) reply["position"] = t.position;   // only a correct key reports the new position
    send_json(epfd, fd, reply);

    if (t.finished) announce_finish(epfd, *game, acct);

    // position is only set for the key that did it, so keys still on their way don't announce it again
    if (t.result == Result::DISQUALIFIED && t.position > 0) {
        const std::string name = account_name(acct);

        // Terminate the account. They stay connected to see why, but handle_line refuses everything else.
        // Never tell players the reason or the limit, or they'd know how fast a bot can go. The real reason
        // is only in the log and the banned_users table.
        banned_accounts.insert(acct);
        std::string reason = "typed too fast in game " + std::to_string(game->id());
        std::cout << "banned " << name << " (account " << acct << "): " << reason << std::endl;
        backend->db_worker.submit([acct, reason]() -> WorkerPool::Finish {
            backend->users.ban_user(acct, reason);   // logs its own errors
            return {};
        });
        broadcast_game(epfd, *game, {
            {"type", "player_disqualified"},
            {"game_id", game->id()},
            {"account_id", acct},
            {"name", name},
            {"text", name + " was disqualified and banned for breaking the rules"}
        });
    }
}


// Chat between everyone in one game. Spectators can talk at any time, racers whenever they aren't
// in the middle of typing the passage. Takes the game_id because players are already released from
// a game while its results are on screen, so game_for wouldn't find it.
static void handle_game_chat(int epfd, int fd, const json& j) {
    constexpr std::size_t MAX_CHAT = 200;
    auto reject = [&](Result r, const std::string& why) {
        send_json(epfd, fd, {{"type", "game_chat"}, {"result", std::string(result_string(r))}, {"text", why}});
    };

    const AccountId acct = clients[fd].account;
    if (acct == -1) { reject(Result::INVALID_REQUEST, "log in first"); return; }
    if (!j.contains("game_id") || !j["game_id"].is_number_integer() || !j.contains("text") || !j["text"].is_string()) {
        reject(Result::INVALID_REQUEST, "game_id and text are required");
        return;
    }
    std::string text = j["text"].get<std::string>();
    for (char& c : text) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';   // no terminal control codes
    if (text.find_first_not_of(' ') == std::string::npos || text.size() > MAX_CHAT) {
        reject(Result::INVALID_REQUEST, "messages must be 1 to " + std::to_string(MAX_CHAT) + " characters");
        return;
    }

    auto game = backend->gm.find(j["game_id"].get<GameId>());
    if (!game) { reject(Result::NO_SUCH_GAME, "that game is over"); return; }

    const bool spectator = game->spectators().count(acct) > 0;
    if (!spectator) {
        const auto racers = game->competitors();
        auto me = racers.find(acct);
        if (me == racers.end()) { reject(Result::NOT_FOUND, "you aren't in that game"); return; }
        if (game->phase() == GamePhase::LIVE && !me->second.finish_time) {
            reject(Result::WRONG_PHASE, "finish the race first");
            return;
        }
    }

    broadcast_game(epfd, *game, {
        {"type", "game_chat"},
        {"game_id", game->id()},
        {"account_id", acct},
        {"from", account_name(acct)},
        {"spectator", spectator},
        {"text", text}
    });
}


void handle_line(int epfd, int fd, const std::string& line){
    json j = json::parse(line, nullptr, false);   // false means don't throw on bad input
    if (j.is_discarded() || !j.is_object() || !j["type"].is_string()) {
        send_json(epfd, fd, {{"type", "error"}, {"text", "invalid message"}});
        return;
    }

    std::string type = j["type"];
    std::string text = j["text"].is_string() ? j["text"].get<std::string>() : "";

    // A banned account that's still connected can only watch the race end (late keys get DISQUALIFIED)
    if (banned_accounts.count(clients[fd].account) && type != "submit_char" && type != "balance" && type != "list_games") {
        send_json(epfd, fd, {{"type", type}, {"result", "BANNED"}, {"text", "your account has been terminated"}});
        return;
    }

    if (type == "register") {
        handle_register(epfd, fd, j);
    }
    else if (type == "login") {
        handle_login(epfd, fd, j);
    }
    else if (type == "chat") {
        broadcast_from(epfd, fd, {
            {"type", "chat"},
            {"from", get_name(fd)},
            {"text", text}
        });
    }
    else if (type == "balance") {
        handle_balance(epfd, fd);
    }
    else if (type == "create_game") {
        handle_create_game(epfd, fd, j);
    }
    else if (type == "list_games") {
        handle_list_games(epfd, fd);
    }
    else if (type == "join_game_comp") {
        handle_join_game_comp(epfd, fd, j);
    }
    else if (type == "quick_join_comp") {
        handle_quick_join(epfd, fd, j); // as a competitor you want to join any game that's a certain size, or create one if none exist.
    }
    else if (type == "join_game_spectator") {
        handle_join_game_spectator(epfd, fd, j);
    }
    else if (type == "leave_game") {
        handle_leave_game(epfd, fd); // as a competitor or spectator
    }
    else if (type == "ready") {
        handle_ready(epfd, fd, j); // Once the game has reached the max number of competitors we should ready up.
    }
    else if (type == "place_bet") {
        handle_place_bet(epfd, fd, j);
    }
    else if (type == "set_bet") {
        handle_set_bet(epfd, fd, j);
    }
    else if (type == "cancel_bet") {
        handle_cancel_bet(epfd, fd, j);
    }
    else if (type == "submit_char") {
        handle_submit_char(epfd, fd, j);
    }
    else if (type == "game_chat") {
        handle_game_chat(epfd, fd, j);
    }
    
    else if (type == "name") {
        std::string old_name = get_name(fd);
        set_name(fd, text);
        send_json(epfd, fd, {{"type", "system"}, {"text", "You are now " + text}});
        broadcast_from(epfd, fd, {{"type", "system"}, {"text", old_name + " is now " + text}});
    }
    else if (type == "connect") {
        std::string name = get_name(fd);
        broadcast_from(epfd, fd, {{"type", "system"}, {"text", name + " has left #" + get_channel(fd)}});
        set_channel(fd, text);
        send_json(epfd, fd, {{"type", "system"}, {"text", "Joined #" + text}});
        broadcast_from(epfd, fd, {{"type", "system"}, {"text", name + " has joined #" + text}});
    }
    else {
        send_json(epfd, fd, {{"type", "error"}, {"text", "unknown command: /" + type}});
    }
}


// Handles every complete line the client has sent, stopping while a worker is busy with one of
// them. run_job calls this again once it's done.
void process_lines(int epfd, int fd) {
    while (true) {
        auto it = clients.find(fd);
        if (it == clients.end() || it->second.waiting) return;

        // will update this to a better protocol
        std::string& pending = it->second.pending;
        size_t pos = pending.find('\n');
        if (pos == std::string::npos) return;                      // no full line yet
        std::string line = pending.substr(0, pos);                 // take it, without the \n
        pending.erase(0, pos + 1);                                 // remove it from pending
        if (!line.empty() && line.back() == '\r') line.pop_back(); // handle Windows line endings
        handle_line(epfd, fd, line);
    }
}


void handle_read(int epfd, int fd) {
    auto client_it = clients.find(fd);
    if (client_it == clients.end()) return;

    Client& client = client_it->second;
    char buf[4096];  // 4KB

    while (true){
        ssize_t numbytes = recv(fd, buf, sizeof buf, 0);

        if (numbytes > 0){
            client.pending.append(buf, numbytes);             // add the new bytes to the end

            process_lines(epfd, fd);
        }

        else if (numbytes == 0) {
            printf("server: socket %d disconnected\n", fd);
            disconnect_client(epfd, fd);
            return;
        }

        else if (errno == EINTR) {
            continue;
        }

        else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // nothing left to read
            return;
        }

        else {
            // numbytes == -1 and real error
            perror("recv");
            disconnect_client(epfd, fd);
            return;
        }
    }
}


void queue_msg(int epfd, int fd, const std::string& msg) {
    auto client_it = clients.find(fd);
    if (client_it == clients.end()) return;

    client_it->second.outbound += msg;

    epoll_event event{};
    event.data.fd = fd;
    event.events = EPOLLIN | EPOLLOUT;

    if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &event) == -1) {
        perror("epoll_ctl: enable EPOLLOUT for write");
    }
}


void handle_write(int epfd, int fd) {
    auto client_it = clients.find(fd);
    if (client_it == clients.end()) return;

    std::string& output = client_it->second.outbound;

    while (!output.empty()) {
        ssize_t sent = send(
            fd,
            output.data(),
            output.size(),
            MSG_NOSIGNAL
        );

        if (sent > 0) {
            output.erase(0, static_cast<size_t>(sent));
            continue;
        }

        else if (sent == -1) {
            if (errno == EINTR) continue;

            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
        }

        perror("send");
        disconnect_client(epfd, fd);
        return;
    }

    epoll_event event{};
    event.data.fd = fd;
    event.events = EPOLLIN;

    if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &event) == -1)
        perror("epoll_ctl: disable EPOLLOUT for write");
}


bool set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags == -1)
        return false;

    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)
        return false;

    return true;
}


int main(void)
{
    // listen on sock_fd, new connection on new_fd
    int sockfd, new_fd;

    // epoll instance
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd == -1) {
        perror("epoll_create");
        return 1;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;

    struct addrinfo hints, *servinfo, *p;
    struct sockaddr_storage their_addr; // connector's address info
    socklen_t sin_size;
    int yes=1;
    char s[INET6_ADDRSTRLEN];
    int rv;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE; // use my IP

    if ((rv = getaddrinfo(NULL, PORT, &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rv));
        return 1;
    }

    // loop through all the results and bind to the first we can
    for(p = servinfo; p != NULL; p = p->ai_next) {
        if ((sockfd = socket(p->ai_family, p->ai_socktype,
                p->ai_protocol)) == -1) {
            perror("server: socket");
            continue;
        }

        if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes,
                sizeof(int)) == -1) {
            perror("setsockopt");
            exit(1);
        }

        if (bind(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
            close(sockfd);
            perror("server: bind");
            continue;
        }

        break;
    }

    freeaddrinfo(servinfo); // all done with this structure

    if (p == NULL)  {
        fprintf(stderr, "server: failed to bind\n");
        exit(1);
    }

    if (listen(sockfd, BACKLOG) == -1) {
        perror("listen");
        exit(1);
    }

    if (!set_nonblocking(sockfd)) {
        perror("set_nonblocking");
        close(sockfd);
        close(epfd);
        return 1;
    }

    // register listening socket
    ev.data.fd = sockfd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, sockfd, &ev) == -1) {
        perror("epoll_ctl: listener");
        close(sockfd);
        close(epfd);
        return 1;
    }
    epoll_event events[64];

    // lets worker threads wake the loop
    ev.data.fd = loop_tasks.open() ? loop_tasks.fd() : -1;
    if (ev.data.fd == -1 || epoll_ctl(epfd, EPOLL_CTL_ADD, ev.data.fd, &ev) == -1) {
        perror("eventfd");
        close(sockfd);
        close(epfd);
        return 1;
    }

    Backend b;      // opens the DB, creates the house account, recovers crashed games
    backend = &b;

    printf("server: waiting for connections...\n");

    constexpr int TICK_MS = 100;
    auto last_tick = std::chrono::steady_clock::now();

    while(1) {  // event loop

        // Wake at least every TICK_MS so games advance even when nobody sends anything
        int n = epoll_wait(epfd, events, 64, TICK_MS);

        if (n == -1) {
            if (errno == EINTR) continue;

            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; ++i){
            int fd = events[i].data.fd;

            if (fd == loop_tasks.fd()) loop_tasks.run();
            else if (fd == sockfd){
                while (true) {

                    sin_size = sizeof their_addr;
                    new_fd = accept4(sockfd, (struct sockaddr *)&their_addr,
                        &sin_size,
                        SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (new_fd == -1) {

                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;

                        perror("accept");
                        break;
                    }

                    inet_ntop(their_addr.ss_family,
                        get_in_addr((struct sockaddr *)&their_addr),
                        s, sizeof s);
                    printf("server: got connection from %s\n", s);
                    fflush(stdout);

                    epoll_event client_event{};
                    client_event.events = EPOLLIN;
                    client_event.data.fd = new_fd;

                    if (epoll_ctl(epfd, EPOLL_CTL_ADD, new_fd, &client_event) == -1) {
                        perror("epoll_ctl: add client");
                        close(new_fd);
                        continue;
                    }

                    add_client(new_fd);
                    send_json(epfd, new_fd, {{"type", "system"}, {"text", "Connection Started!"}});
                }
            }
            else {
                uint32_t event = events[i].events;

                if (event & EPOLLERR) {
                    disconnect_client(epfd, fd);
                    continue;
                }

                if (event & EPOLLIN) handle_read(epfd, fd);

                // in the case handle_read disconnets fd
                if (clients.find(fd) == clients.end()) continue;

                if (event & EPOLLOUT) handle_write(epfd, fd);
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (now - last_tick >= std::chrono::milliseconds(TICK_MS)) {
            // Payouts and refunds go to the database thread; the game is announced once they're done
            auto run_slow = [](std::function<void()> work) {
                backend->db_worker.submit([work]() -> WorkerPool::Finish { work(); return {}; });
            };
            for (const auto& game : backend->gm.tick(now, run_slow)) announce_phase(epfd, *game);
            broadcast_progress(epfd);
            last_tick = now;
        }
    }

    return 0;
}
