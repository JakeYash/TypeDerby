#ifndef SERVER_H
#define SERVER_H

#include <nlohmann/json.hpp>
#include "game_manager.h"
#include "worker_pool.h"
#include <cstdint>
#include <mutex>
#include <vector>

using json = nlohmann::json;

inline constexpr const char* PORT = "9003";   // the port users will be connecting to
inline constexpr int BACKLOG = 10;            // how many pending connections the queue will hold

struct Client {
    std::string name;
    std::string channel = "lobby";   // everyone starts in the lobby
    AccountId account = -1;          // set on login; -1 = not logged in
    std::string pending;             // incomplete incoming line
    std::string outbound;            // bytes waiting to be sent
    std::uint64_t id = 0;            // unique per connection, because fd numbers get reused
    bool waiting = false;            // a worker is handling our last message; the next ones wait in `pending`
};

// Work that worker threads hand back to the event loop. Posting wakes the loop through an eventfd.
class LoopTasks {
public:
    bool open();                                  // false if the eventfd can't be created
    int fd() const { return m_fd; }               // readable when there's something to run
    void post(std::function<void()> task);        // from any thread
    void run();                                   // event loop only
private:
    int m_fd = -1;
    std::mutex m_mutex;                           // protects m_tasks
    std::vector<std::function<void()>> m_tasks;
};
inline LoopTasks loop_tasks;

void lower_thread_priority();
int auth_thread_count();

// The game backend. Member order matters: each one is built from the one above it.
struct Backend {
    UserStore users;
    Ledger ledger{users};
    GameManager gm{&ledger};   // its constructor seeds game IDs and runs crash recovery

    // Last, so they're stopped first: their jobs use everything above.
    // One database thread, so bets and payouts happen in the order they were asked for.
    WorkerPool db_worker{1, [](WorkerPool::Finish f) { loop_tasks.post(std::move(f)); }};
    // Hashing a password takes ~100ms of CPU on purpose. Low priority, so typing comes first on a small machine.
    WorkerPool auth_workers{auth_thread_count(), [](WorkerPool::Finish f) { loop_tasks.post(std::move(f)); }, lower_thread_priority};
};


inline std::unordered_map<int, Client> clients;   // fd -> connection state
inline Backend* backend = nullptr;                // created in main(), then used by the handlers

// connection layer
void send_json(int epfd, int fd, const json& j);
void queue_msg(int epfd, int fd, const std::string& msg);
void broadcast_from(int epfd, int sender_fd, const json& j, bool include_sender = false);
void disconnect_client(int epfd, int fd);
void handle_read(int epfd, int fd);
void process_lines(int epfd, int fd);
void handle_write(int epfd, int fd);
bool set_nonblocking(int fd);

// protocol
void handle_line(int epfd, int fd, const std::string& line);


#endif
