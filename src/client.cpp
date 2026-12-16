/*
** From Beej's Guide to Network Programming, §6.2 "A Simple Stream Client"
** https://beej.us/guide/bgnet/source/examples/client.c  (public domain)
*/
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <netdb.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <poll.h>
// Also look at this for polling: https://beej.us/guide/bgnet/html/split/slightly-advanced-techniques.html#poll

#include <chrono>
#include <string>

#include <nlohmann/json.hpp>

// Look at https://gist.github.com/lyandut/98d4eb75add96fafdc06c6f94c9317fe for examples
using json = nlohmann::json;


#define PORT "9003" // the port client will be connecting to 

#define MAXDATASIZE 69420 // max number of bytes we can get at once 

// get sockaddr, IPv4 or IPv6:
void *get_in_addr(struct sockaddr *sa)
{
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in*)sa)->sin_addr);
    }

    return &(((struct sockaddr_in6*)sa)->sin6_addr);
}

/* 
Json has only two fields, type and text. Feel free to add more as needed (i.e. timestamp)?
The first /something command a user gives changes type accordingly, text is everything else user typed
*/
json to_json(const std::string& line)
{
    if (line.rfind("/", 0) != 0)
        return {{"type", "chat"}, {"text", line}};

    return {{"type", line.substr(1, line.find(' ') - 1)}, {"text", line.substr(line.find(' ') + 1)}};
}

// Counts down the current phase on screen. The server sends the length once, when the phase
// starts, and decides when it really ends: this is only for display.
struct PhaseTimer {
    using clock = std::chrono::steady_clock;

    bool active = false;
    std::string label;
    clock::time_point deadline;
    long long last_shown = 0;

    void start(const std::string& name, long long seconds) {
        active = seconds > 0;
        label = name;
        deadline = clock::now() + std::chrono::seconds(seconds);
        last_shown = seconds + 1;   // so the first tick prints the full length
    }

    void stop() { active = false; }

    // Seconds left, rounded up
    long long remaining() const {
        return std::chrono::ceil<std::chrono::seconds>(deadline - clock::now()).count();
    }

    // Prints when a new second is worth showing: every 10s, then every second for the last 15
    void tick() {
        if (!active) return;
        long long left = remaining();
        if (left <= 0) { stop(); return; }
        if (left >= last_shown) return;

        last_shown = left;
        if (left <= 15 || left % 10 == 0) {
            printf("%s: %llds\n", label.c_str(), left);
            fflush(stdout);
        }
    }
};

/*
Server sends something like: {"type":"chat","from":"bob","text":"hi"}
When connecting features like betting, type racing etc it should probably be connected here
*/
void handle_server_msg(const json& j, PhaseTimer& timer)
{
    std::string type = j.value("type", "");
    std::string text = j.value("text", "");

    if (type == "chat")
        printf("[%s] %s\n", j.value("from", "").c_str(), text.c_str());
    else if (type == "error")
        printf("! %s\n", text.c_str());
    else if (type == "phase") {
        printf("\n*** %s ***\n", text.c_str());

        // Every phase replaces the old timer; LIVE, FINISHED and CANCELLED have no "seconds"
        timer.stop();
        if (j.contains("seconds") && j["seconds"].is_number_integer())
            timer.start(j.value("phase", "") == "BETTING" ? "Betting closes in" : "Race starts in",
                        j["seconds"].get<long long>());

        if (j.contains("passage") && j["passage"].is_string())
            printf("\n%s\n\n", j["passage"].get<std::string>().c_str());

        if (j.contains("results") && j["results"].is_array()) {
            for (const json& r : j["results"]) {
                std::string name = r.value("name", "?");
                if (r.contains("finish_ms") && r["finish_ms"].is_number_integer())
                    printf("  #%d  %s  %.2fs\n", r.value("place", 0), name.c_str(), r["finish_ms"].get<long long>() / 1000.0);
                else
                    printf("  --  %s  did not finish\n", name.c_str());
            }
        }
        if (j.contains("winnings") && j["winnings"].is_array() && !j["winnings"].empty()) {
            printf("\nBets:\n");
            for (const json& w : j["winnings"])
                printf("  %s  %s\n", w.value("name", "?").c_str(), w.value("net", "").c_str());
        }
    }
    else if (type == "progress") {
        // Arrives up to 10 times a second, so only print it every 2 seconds
        static std::chrono::steady_clock::time_point last_print{};
        auto now = std::chrono::steady_clock::now();
        if (now - last_print < std::chrono::seconds(2) || !j.contains("racers") || !j["racers"].is_array()) return;
        last_print = now;
        for (const json& r : j["racers"])
            printf("[player %lld: %d/%d] ", r.value("account_id", 0LL), r.value("position", 0), j.value("length", 0));
        printf("\n");
    }
    else 
        printf("%s\n", text.c_str());

    fflush(stdout);
}

int main(int argc, char *argv[])
{
    int sockfd, numbytes;  
    char buf[MAXDATASIZE];
    struct addrinfo hints, *servinfo, *p;
    int rv;
    char s[INET6_ADDRSTRLEN];

    if (argc != 2) {
        fprintf(stderr,"usage: client hostname\n");
        exit(1);
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if ((rv = getaddrinfo(argv[1], PORT, &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rv));
        return 1;
    }

    // loop through all the results and connect to the first we can
    for(p = servinfo; p != NULL; p = p->ai_next) {
        if ((sockfd = socket(p->ai_family, p->ai_socktype,
                p->ai_protocol)) == -1) {
            perror("client: socket");
            continue;
        }

        inet_ntop(p->ai_family,
            get_in_addr((struct sockaddr *)p->ai_addr),
            s, sizeof s);
        printf("client: attempting connection to %s\n", s);

        if (connect(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
            perror("client: connect");
            close(sockfd);
            continue;
        }

        break;
    }

    if (p == NULL) {
        fprintf(stderr, "client: failed to connect\n");
        return 2;
    }

    inet_ntop(p->ai_family,
            get_in_addr((struct sockaddr *)p->ai_addr),
            s, sizeof s);
    printf("client: connected to %s\n", s);

    freeaddrinfo(servinfo); // all done with this structure

    pollfd fds[2] = {
        {STDIN_FILENO, POLLIN, 0},   // user updates
        {sockfd,       POLLIN, 0},   // server updates
    };

    std::string pending; // bytes from the server that don't make a full line yet

    PhaseTimer timer;

    while (true) {
        // sleep until either user or server has stuff; while a timer runs, also wake to update it
        int ready = poll(fds, 2, timer.active ? 100 : -1);
        if (ready == -1) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (fds[0].revents & POLLIN) { // user pressed enter
            numbytes = read(STDIN_FILENO, buf, MAXDATASIZE);
            if (numbytes <= 0) break; // quit with ctrl d

            std::string line(buf, numbytes);
            if (!line.empty() && line.back() == '\n') line.pop_back();

            // replace = don't crash on invalid UTF-8 input
            std::string msg = to_json(line).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
            send(sockfd, msg.data(), msg.size(), 0);
        }

        if (fds[1].revents & (POLLIN | POLLHUP)) { // server sent something
            numbytes = recv(sockfd, buf, MAXDATASIZE, 0);
            if (numbytes <= 0) break; // server closed the connection

            // recv can return half a message or several at once, so buffer until '\n'
            pending.append(buf, numbytes);

            size_t pos;
            while ((pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                pending.erase(0, pos + 1);

                json j = json::parse(line, nullptr, false); // false = don't throw on bad input
                if (!j.is_discarded() && j.is_object())
                    handle_server_msg(j, timer);
            }
        }

        timer.tick();   // after reading, so a new phase replaces the old timer first
    }

    close(sockfd);

    return 0;
}
