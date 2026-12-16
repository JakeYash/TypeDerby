// Full-screen terminal client. Run: ./build/cli [host]   (default host: localhost)
//
// One thread: the main loop polls the keyboard and the socket, updates App, and redraws.
// Nothing here decides game state. Keys send requests, and the server's replies move the
// screens forward (see App::on_message).

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include "ascii_art.h"

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr const char* PORT = "9003";
constexpr int MIN_W = 80, MIN_H = 24;          // smallest window everything fits in
constexpr int MIN_PLAYERS = 2, MAX_PLAYERS = 20;
constexpr std::size_t MAX_FIELD = 24;          // longest username / password you can type

constexpr int HORSE_W = 31, HORSE_H = 9;       // size of one HORSE_FRAMES frame
constexpr milliseconds FRAME_TIME{80};
constexpr int HORSE_STEP = 2;                  // columns moved per frame
constexpr milliseconds HORSE_PAUSE{2000};      // wait between runs

constexpr const char* INTRO_SOUND = "sounds/intro.mp3";   // played after login; silent if it's missing
constexpr const char* BETTING_SOUND = "sounds/betting.mp3";   // when betting opens; spectators get no game sounds
constexpr const char* WIN_SOUND = "sounds/win.mp3";           // with the results, for the race winner; stops on leaving them
constexpr const char* LOSE_SOUND = "sounds/lose.mp3";         // the same, for the other racers
constexpr milliseconds INTRO_TIME{5000};       // how long the loading screen stays up

// 256-colour palette indexes
enum Color : int { DEFAULT = -1, GREEN = 46, YELLOW = 226, RED = 203, GOLD = 214, GREY = 244, DIM = 238, WHITE = 255, CYAN = 81, BROWN = 137 };


// ---------------------------------------------------------------- terminal

static volatile sig_atomic_t g_quit = 0;
static void on_signal(int) { g_quit = 1; }


static void write_all(const std::string& s) {
    std::size_t done = 0;
    while (done < s.size()) {
        ssize_t n = write(STDOUT_FILENO, s.data() + done, s.size() - done);
        if (n > 0) done += static_cast<std::size_t>(n);
        else if (n == -1 && errno == EINTR) continue;
        else return;
    }
}


// Raw mode and the alternate screen while it exists; the destructor puts the terminal back.
class Terminal {
public:
    Terminal() {
        tcgetattr(STDIN_FILENO, &m_saved);
        termios raw = m_saved;
        raw.c_lflag &= ~(ICANON | ECHO | IEXTEN);   // ISIG stays on so Ctrl+C still works
        raw.c_iflag &= ~(ICRNL | IXON);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        write_all("\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[2J");   // alternate screen, no cursor, no line wrap
    }
    ~Terminal() {
        write_all("\x1b[0m\x1b[?7h\x1b[?25h\x1b[?1049l");
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &m_saved);
    }
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

private:
    termios m_saved{};
};


// Splits UTF-8 into one string per character. Control characters and broken bytes become '?', so
// text from the server can't smuggle in escape codes.
static std::vector<std::string> split_chars(const std::string& s) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        bool ok = n > 0 && i + n <= s.size() && !(n == 1 && (c < 0x20 || c == 0x7f));
        for (std::size_t k = 1; ok && k < n; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok && n == 2 && c == 0xC2 && static_cast<unsigned char>(s[i + 1]) < 0xA0) ok = false;   // C1 controls
        out.push_back(ok ? s.substr(i, n) : "?");
        i += ok ? n : 1;
    }
    return out;
}

static int text_width(const std::string& s) { return static_cast<int>(split_chars(s).size()); }

static int art_width(const std::vector<std::string>& art) {
    int w = 0;
    for (const auto& line : art) w = std::max(w, text_width(line));
    return w;
}

// Names come from other players: keep plain ASCII (so each character is one column) and cap the length
static std::string clean_name(const std::string& name, std::size_t max) {
    std::string out;
    for (const auto& c : split_chars(name)) out += c.size() == 1 ? c : "?";
    if (out.size() > max) out = out.substr(0, max - 1) + "~";
    return out;
}


// A grid of characters. Draw with put(), then flush() writes only the rows that changed.
class Screen {
public:
    int w = 0, h = 0;

    void begin() {
        winsize ws{};
        int nw = MIN_W, nh = MIN_H;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) { nw = ws.ws_col; nh = ws.ws_row; }
        if (nw != w || nh != h) {
            w = nw; h = nh;
            m_shown.assign(h, "");
            write_all("\x1b[0m\x1b[2J");
        }
        m_cells.assign(static_cast<std::size_t>(w) * h, Cell{});
    }

    void put(int x, int y, const std::string& text, int color = DEFAULT, bool bold = false) {
        if (y < 0 || y >= h) return;
        for (const auto& c : split_chars(text)) {
            if (x >= 0 && x < w) m_cells[static_cast<std::size_t>(y) * w + x] = {c, color, bold};
            ++x;
        }
    }

    void center(int y, const std::string& text, int color = DEFAULT, bool bold = false) {
        put((w - text_width(text)) / 2, y, text, color, bold);
    }

    void art(int x, int y, const std::vector<std::string>& lines, int color, bool bold = false) {
        for (std::size_t i = 0; i < lines.size(); ++i) put(x, y + static_cast<int>(i), lines[i], color, bold);
    }

    void box(int x, int y, int bw, int bh, int color, bool bold = false) {
        std::string bar;
        for (int i = 0; i < bw - 2; ++i) bar += "─";
        put(x, y, "┌" + bar + "┐", color, bold);
        put(x, y + bh - 1, "└" + bar + "┘", color, bold);
        for (int i = 1; i < bh - 1; ++i) {
            put(x, y + i, "│", color, bold);
            put(x + bw - 1, y + i, "│", color, bold);
        }
    }

    // A 3-row box, centered, with centered text
    void button(int y, const std::string& text, int color, bool bold = true) {
        int bw = text_width(text) + 6;
        box((w - bw) / 2, y, bw, 3, color, bold);
        center(y + 1, text, color, bold);
    }

    void flush() {
        std::string out;
        for (int y = 0; y < h; ++y) {
            std::string row;
            int color = DEFAULT;
            bool bold = false;
            for (int x = 0; x < w; ++x) {
                const Cell& c = m_cells[static_cast<std::size_t>(y) * w + x];
                if (c.color != color || c.bold != bold) {
                    row += "\x1b[0";
                    if (c.bold) row += ";1";
                    if (c.color != DEFAULT) row += ";38;5;" + std::to_string(c.color);
                    row += "m";
                    color = c.color;
                    bold = c.bold;
                }
                row += c.ch;
            }
            if (row == m_shown[y]) continue;
            out += "\x1b[" + std::to_string(y + 1) + ";1H\x1b[0m" + row;
            m_shown[y] = std::move(row);
        }
        if (!out.empty()) write_all(out + "\x1b[0m");
    }

private:
    struct Cell { std::string ch = " "; int color = DEFAULT; bool bold = false; };
    std::vector<Cell> m_cells;
    std::vector<std::string> m_shown;   // rows currently on the terminal
};


// ---------------------------------------------------------------- keyboard

enum class Key { NONE, CHAR, ENTER, ESC, TAB, BACKSPACE, UP, DOWN, LEFT, RIGHT };
struct KeyPress { Key key = Key::NONE; char ch = 0; };

// Turns raw bytes into key presses. Arrow keys arrive as "ESC [ C", so a lone ESC only counts as
// the Esc key once nothing has followed it for a moment.
class Keyboard {
public:
    void feed(const char* data, std::size_t n) {
        m_buf.append(data, n);
        m_last = Clock::now();
    }

    bool waiting() const { return !m_buf.empty(); }   // half a sequence: check again soon

    KeyPress next() {
        while (!m_buf.empty()) {
            char c = m_buf[0];
            if (c == '\x1b') {
                bool timed_out = Clock::now() - m_last > milliseconds(40);
                if (m_buf.size() == 1) {
                    if (!timed_out) return {};
                    m_buf.clear();
                    return {Key::ESC};
                }
                if (m_buf[1] != '[' && m_buf[1] != 'O') { m_buf.erase(0, 1); return {Key::ESC}; }

                std::size_t end = 2;   // the sequence runs up to its first byte in @..~
                while (end < m_buf.size() && !(m_buf[end] >= 0x40 && m_buf[end] <= 0x7e)) ++end;
                if (end == m_buf.size()) {
                    if (!timed_out) return {};
                    m_buf.clear();
                    return {};
                }
                char code = m_buf[end];
                m_buf.erase(0, end + 1);
                switch (code) {
                    case 'A': return {Key::UP};
                    case 'B': return {Key::DOWN};
                    case 'C': return {Key::RIGHT};
                    case 'D': return {Key::LEFT};
                    default:  continue;        // some other special key
                }
            }
            m_buf.erase(0, 1);
            if (c == '\r' || c == '\n') return {Key::ENTER};
            if (c == '\t')              return {Key::TAB};
            if (c == 127 || c == 8)     return {Key::BACKSPACE};
            if (c >= 0x20 && c < 127)   return {Key::CHAR, c};
        }
        return {};
    }

private:
    std::string m_buf;
    Clock::time_point m_last;
};


// ---------------------------------------------------------------- server connection

class Connection {
public:
    explicit Connection(std::string host) : m_host(std::move(host)) {}
    ~Connection() { disconnect(); }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    int fd() const { return m_fd; }
    bool connected() const { return m_fd != -1; }

    bool open() {
        disconnect();
        addrinfo hints{}, *list = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(m_host.c_str(), PORT, &hints, &list) != 0) return false;
        for (addrinfo* p = list; p && m_fd == -1; p = p->ai_next) {
            int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd == -1) continue;
            if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) m_fd = fd;
            else close(fd);
        }
        freeaddrinfo(list);
        return connected();
    }

    void disconnect() {
        if (m_fd != -1) close(m_fd);
        m_fd = -1;
        m_pending.clear();
    }

    void send(const json& j) {
        std::string msg = j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        std::size_t done = 0;
        while (connected() && done < msg.size()) {
            ssize_t n = ::send(m_fd, msg.data() + done, msg.size() - done, 0);
            if (n > 0) done += static_cast<std::size_t>(n);
            else if (n == -1 && errno == EINTR) continue;
            else return;   // a broken connection also shows up in receive()
        }
    }

    // Call when the socket is readable. Returns the complete messages; disconnects if the server is gone.
    std::vector<json> receive() {
        std::vector<json> out;
        char buf[16384];
        ssize_t n = recv(m_fd, buf, sizeof buf, 0);
        if (n == -1 && errno == EINTR) return out;
        if (n <= 0) { disconnect(); return out; }

        m_pending.append(buf, static_cast<std::size_t>(n));
        std::size_t pos;
        while ((pos = m_pending.find('\n')) != std::string::npos) {
            json j = json::parse(m_pending.substr(0, pos), nullptr, false);
            m_pending.erase(0, pos + 1);
            if (j.is_object()) out.push_back(std::move(j));
        }
        return out;
    }

private:
    std::string m_host;
    int m_fd = -1;
    std::string m_pending;   // start of a message whose end hasn't arrived yet
};


// ---------------------------------------------------------------- sound

// Plays one sound file at a time in a separate process, so the main loop never waits for it.
// Uses afplay (comes with macOS), or on Linux/WSL whichever of ffplay, mpv and mpg123 is installed.
// Without any of them it stays silent.
class Sound {
public:
    Sound() = default;
    ~Sound() { stop(); }
    Sound(const Sound&) = delete;
    Sound& operator=(const Sound&) = delete;

    void play(const char* path) {
        stop();
        if (access(path, R_OK) != 0) return;
        m_pid = fork();
        if (m_pid != 0) return;   // the client (or a failed fork, which just means no sound)

        // The player must not draw on our screen, read our keys, or keep the server connection open
        const int null = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; ++fd) dup2(null, fd);
        for (int fd = 3; fd < 256; ++fd) close(fd);
        execlp("afplay", "afplay", path, static_cast<char*>(nullptr));
        // Each of these only returns if that player isn't installed
        execlp("ffplay", "ffplay", "-nodisp", "-autoexit", path, static_cast<char*>(nullptr));
        execlp("mpv", "mpv", "--no-video", path, static_cast<char*>(nullptr));
        execlp("mpg123", "mpg123", "-q", path, static_cast<char*>(nullptr));
        _exit(127);
    }

    void stop() {
        if (m_pid <= 0) return;
        kill(m_pid, SIGKILL);
        while (waitpid(m_pid, nullptr, 0) == -1 && errno == EINTR) {}
        m_pid = -1;
    }

private:
    pid_t m_pid = -1;
};


// ---------------------------------------------------------------- app

enum class View { TITLE, AUTH_CHOICE, AUTH_FORM, LOADING, MENU, CREATE, JOIN, LOBBY, BETTING, COUNTDOWN, RACE, RESULTS };

struct GameRow { long long id = 0; int size = 0, players = 0; std::string phase; };
struct Player  { long long id = 0; std::string name; bool ready = false; };
struct ChatLine { std::string from, text; bool spectator = false, mine = false; };
struct Racer   { long long id = 0; int position = 0; bool finished = false, connected = true; long long finish_ms = 0; bool disqualified = false; };
struct MyBet   { std::string id; long long racer = 0, stake = 0; };
struct Result  { long long id = 0; std::string name; int place = 0, chars = 0; long long finish_ms = 0; bool disqualified = false; };   // place 0 = didn't finish
struct Winning { long long id = 0; std::string name; long long net = 0; };


// Money arrives as text like "-12.5000". Kept as whole ten-thousandths so adding it up is exact.
static long long parse_money(const std::string& text) {
    long long units = 0;
    int decimals = -1;
    for (char c : text) {
        if (c == '.') decimals = 0;
        else if (c >= '0' && c <= '9' && decimals < 4) {
            units = units * 10 + (c - '0');
            if (decimals >= 0) ++decimals;
        }
    }
    for (int d = std::max(decimals, 0); d < 4; ++d) units *= 10;
    return !text.empty() && text[0] == '-' ? -units : units;
}

// 112850 -> "11.285", 100000 -> "10.00"
static std::string money(long long units) {
    const long long n = std::llabs(units);
    char buf[48];
    snprintf(buf, sizeof buf, "%s%lld.%04lld", units < 0 ? "-" : "", n / 10000, n % 10000);
    std::string out = buf;
    for (int i = 0; i < 2 && out.back() == '0'; ++i) out.pop_back();
    return out;
}

// Standard typing speed: a word is 5 characters
static int wpm(int chars, long long ms) {
    return ms < 500 ? 0 : static_cast<int>(chars / 5.0 / (ms / 60000.0) + 0.5);
}


class App {
public:
    explicit App(Connection& conn) : m_conn(conn) {}

    bool quit() const { return m_quit; }

    void on_key(const KeyPress& k) {
        if (m_disqualified) {   // our account is gone, so all that's left is to leave
            if (k.key == Key::ESC || (k.key == Key::ENTER && m_view == View::RESULTS)) log_out();
            return;
        }
        if (m_chat_open && chat_allowed()) { on_chat_key(k); return; }
        if (k.key == Key::TAB && chat_allowed()) { m_chat_open = true; return; }
        if (k.key == Key::ESC) { go_back(); return; }
        const bool left = k.key == Key::LEFT, right = k.key == Key::RIGHT, enter = k.key == Key::ENTER;

        switch (m_view) {
            case View::TITLE:
                if (!enter) break;
                if (!m_conn.connected() && !m_conn.open()) error("Can't reach the server. Hit ENTER to try again.");
                else show(View::AUTH_CHOICE);
                break;

            case View::AUTH_CHOICE:
                if (left)  m_login = false;
                if (right) m_login = true;
                if (enter) { m_username.clear(); m_password.clear(); m_on_password = false; show(View::AUTH_FORM); }
                break;

            case View::AUTH_FORM: on_form_key(k); break;

            case View::LOADING:
                if (enter) finish_intro();
                break;

            case View::MENU:
                if (left)  m_join = false;
                if (right) m_join = true;
                if (enter && m_join) { m_games.clear(); m_games_loaded = false; show(View::JOIN); request_games(); }
                else if (enter) show(View::CREATE);
                break;

            case View::CREATE:
                if (left)  m_size = std::max(MIN_PLAYERS, m_size - 1);
                if (right) m_size = std::min(MAX_PLAYERS, m_size + 1);
                if (enter) request({{"type", "create_game"}, {"game_size", m_size}});
                break;

            case View::JOIN: {
                if (m_games.empty()) break;
                int i = selected_index(), last = static_cast<int>(m_games.size()) - 1;
                if (left)  i = std::max(0, i - 1);
                if (right) i = std::min(last, i + 1);
                m_selected_game = m_games[i].id;
                if (k.key == Key::CHAR && (k.ch == 's' || k.ch == 'S'))
                    request({{"type", "join_game_spectator"}, {"game_id", m_selected_game}});
                if (enter) request({{"type", "join_game_comp"}, {"game_id", m_selected_game}});
                break;
            }

            case View::LOBBY:
                if (enter && !m_spectating && lobby_full() && m_phase == "WAITING_FOR_PLAYERS")
                    request({{"type", "ready"}, {"ready", !me_ready()}});
                break;

            case View::BETTING: on_betting_key(k); break;
            case View::COUNTDOWN: break;
            case View::RACE:
                if (k.key == Key::CHAR && !m_spectating) type_char(k.ch);
                break;
            case View::RESULTS:
                if (enter) go_back();
                break;
        }
    }

    void on_message(const json& j) {
        const std::string type = j.value("type", ""), result = j.value("result", "");
        const bool ok = result == "OK";

        if (type == "register" || type == "login") {
            m_busy = false;
            if (ok) {
                m_me = j.value("account_id", -1LL);
                m_password.clear();
                m_balance = -1;   // might be a different account than last time
                m_intro_start = Clock::now();
                m_sound.play(INTRO_SOUND);
                show(View::LOADING);
            }
            else if (result == "DUPLICATE")       error("That username is already taken.");
            else if (result == "BANNED")          error("This account was terminated for breaking the rules.");
            else if (result == "BAD_CREDENTIALS") error("Wrong username or password.");
            else                                  error(j.value("text", "Something went wrong: " + result));
        }
        else if (type == "create_game" || type == "join_game_comp" || type == "join_game_spectator") {
            m_busy = false;
            if (ok) {
                m_game_id = j.value("game_id", 0LL);
                m_spectating = type == "join_game_spectator";
                m_staked.clear();
                m_my_bets.clear();
                m_pool_total = 0;
                m_racers.clear();
                m_phase = "WAITING_FOR_PLAYERS";
                m_phase_text.clear();
                m_chat.clear();
                m_chat_text.clear();
                m_chat_open = false;
                m_unread = 0;
                m_spectators.clear();
                m_players.clear();              // the server sends "lobby" right after this
                m_lobby_size = 0;
                show(View::LOBBY);
            }
            else if (result == "GAME_FULL")    error("That game is already full.");
            else if (result == "WRONG_PHASE")  error("That game has already started.");
            else if (result == "NO_SUCH_GAME") error("That game no longer exists.");
            else                               error(j.value("text", "Something went wrong: " + result));
        }
        else if (type == "list_games" && ok) {
            int old = selected_index();         // if the selected game is gone, stay near the same spot
            m_games.clear();
            for (const json& g : j.at("games"))
                m_games.push_back({g.value("id", 0LL), g.value("size", 0), g.value("competitors", 0), g.value("phase", "")});
            std::sort(m_games.begin(), m_games.end(), [](const GameRow& a, const GameRow& b) { return a.id < b.id; });
            m_games_loaded = true;

            bool still_there = std::any_of(m_games.begin(), m_games.end(), [&](const GameRow& g) { return g.id == m_selected_game; });
            if (!still_there && !m_games.empty())
                m_selected_game = m_games[std::min(old, static_cast<int>(m_games.size()) - 1)].id;
        }
        else if (type == "lobby" && j.value("game_id", 0LL) == m_game_id) {
            m_lobby_size = std::clamp(j.value("game_size", 0), 0, MAX_PLAYERS);
            m_phase = j.value("phase", m_phase);
            m_players.clear();
            for (const json& p : j.at("players"))
                m_players.push_back({p.value("account_id", 0LL), p.value("name", "?"), p.value("ready", false)});
            m_spectators.clear();
            if (j.contains("spectators"))
                for (const json& w : j["spectators"]) m_spectators.push_back(clean_name(w.value("name", "?"), 16));
        }
        else if (type == "game_chat" && !result.empty()) {   // only refusals have a result
            add_chat({"", "Not sent: " + j.value("text", result), false, false});
        }
        else if (type == "game_chat" && j.value("game_id", 0LL) == m_game_id) {
            add_chat({clean_name(j.value("from", "?"), 16), clean_name(j.value("text", ""), MAX_CHAT),
                      j.value("spectator", false), j.value("account_id", 0LL) == m_me});
        }
        else if (type == "ready") {
            m_busy = false;
            if (ok) m_message.clear();
            else if (m_phase == "WAITING_FOR_PLAYERS") error("Couldn't change ready status: " + result);
        }
        else if (type == "leave_game") {
            m_busy = false;
            if (ok || result == "NOT_FOUND") leave_to_menu();
            else error("You can't leave now: you're in this race.");
        }
        else if (type == "phase" && j.value("game_id", 0LL) == m_game_id) {
            m_phase = j.value("phase", "");
            m_phase_text = j.value("text", "");
            on_phase(j);
        }
        else if (type == "pool" && j.value("game_id", 0LL) == m_game_id) {
            m_pool_total = parse_money(j.value("total", ""));
            m_staked.clear();
            for (const json& r : j.at("racers")) m_staked[r.value("account_id", 0LL)] = parse_money(r.value("staked", ""));
            m_my_bets.clear();
            for (const json& b : j.at("my_bets"))
                m_my_bets.push_back({b.value("bet_id", ""), b.value("competitor", 0LL), parse_money(b.value("stake", ""))});
            refresh_stake();
        }
        else if (type == "balance" && ok) {
            m_balance = parse_money(j.at("balance").value("available", ""));
        }
        else if (type == "set_bet") {
            m_busy = false;
            if (ok) {
                const long long stake = j.value("stake", 0LL);
                const std::string who = clean_name(name_of(j.value("competitor", 0LL)), 20);
                notice(stake ? "Your bet on " + who + " is now " + money(stake * 10000) : "Removed your bet on " + who);
                m_stake_edited = m_stake_typing = false;   // the "pool" message that follows refreshes the box
            }
            else if (result == "INSUFFICIENT_FUNDS") error("You don't have enough money for that bet.");
            else if (result == "INVALID_AMOUNT")     error("That's not a valid amount.");
            else if (m_view == View::BETTING)        error("Couldn't change the bet: " + result);
            request_balance();
        }
        else if (type == "progress" && j.value("game_id", 0LL) == m_game_id) {
            m_length = j.value("length", 0);
            m_racers.clear();
            for (const json& r : j.at("racers"))
                m_racers.push_back({r.value("account_id", 0LL), r.value("position", 0), r.value("finished", false),
                                    r.value("connected", true), r.value("finish_ms", 0LL), r.value("disqualified", false)});
        }
        else if (type == "submit_char") {
            if (ok) m_confirmed = j.value("position", m_confirmed);
            else if (result == "WRONG_CHAR") m_position = m_confirmed;   // the server disagrees, and it's the one that counts
        }
        else if (type == "player_finished" && j.value("game_id", 0LL) == m_game_id) {
            m_event = j.value("text", "");
            start_timer(j.value("seconds", 0LL));
            m_someone_finished = true;
        }
        else if (type == "player_disqualified" && j.value("game_id", 0LL) == m_game_id) {
            m_event = j.value("text", "");
            if (j.value("account_id", 0LL) == m_me) m_disqualified = true;
        }
    }

    void on_disconnect() {
        m_sound.stop();
        m_busy = false;
        m_password.clear();
        m_game_id = 0;
        m_disqualified = false;
        show(View::TITLE);
        error("Lost the connection to the server. Hit ENTER to reconnect.");
    }

    // Called every time round the main loop
    void tick() {
        // The sound itself may run on into the menu
        if (m_view == View::LOADING && Clock::now() - m_intro_start >= INTRO_TIME) show(View::MENU);
        if (m_view == View::JOIN && Clock::now() - m_last_list > std::chrono::seconds(1)) request_games();
    }

    void draw(Screen& s) {
        s.begin();
        if (s.w < MIN_W || s.h < MIN_H) {
            s.center(s.h / 2, "Please make this window at least 80x24");
            s.flush();
            return;
        }

        // Header on top, horse at the bottom, content centered between them. If the content needs
        // the room, the horse goes first, then the header shrinks to one line.
        const std::vector<std::string>& big = s.w >= art_width(HEADER_WIDE) + 2 ? HEADER_WIDE : HEADER_NARROW;
        const int big_h = static_cast<int>(big.size()) + 1;
        // The chat sits under everything else and takes its rows first.
        const int chat = chat_rows(s);
        const int room = s.h - 1 - chat, need = content_height(s);   // last row is the Esc hint
        const bool big_header = need <= room - big_h;
        const int top = big_header ? big_h : 1;
        const bool horse = need <= room - top - HORSE_H;
        const int bottom = horse ? room - HORSE_H : room;

        if (big_header) s.art((s.w - art_width(big)) / 2, 0, big, GOLD, true);
        else            s.center(0, "* HORSE RACING *", GOLD, true);
        if (horse) draw_horse(s, bottom);

        draw_content(s, top + std::max(0, (bottom - top - need) / 2));

        // With no free rows it stays hidden until opened, then covers the bottom of the screen
        const bool cover = chat == 0 && m_chat_open && chat_allowed();
        m_chat_shown = chat > 0 || cover;
        if (m_chat_shown) {
            m_unread = 0;
            draw_chat(s, s.h - 1 - (cover ? CHAT_MAX : chat), cover ? CHAT_MAX : chat);
        }
        s.center(s.h - 1, hint(), GREY);
        s.flush();
    }

private:
    // ---- actions

    void show(View v) {
        m_view = v;
        m_message.clear();
        if (v == View::MENU || v == View::BETTING || v == View::RESULTS) request_balance();   // these show it
    }
    void error(const std::string& text)  { m_message = text; m_message_color = RED; }
    void notice(const std::string& text) { m_message = text; m_message_color = GREEN; }

    void start_timer(long long seconds) { m_deadline = Clock::now() + std::chrono::seconds(seconds); }
    long long timer() const {   // whole seconds left, rounded up
        return std::max(0LL, static_cast<long long>(std::chrono::ceil<std::chrono::seconds>(m_deadline - Clock::now()).count()));
    }

    void leave_to_menu() {
        m_sound.stop();
        m_game_id = 0;   // ignore anything else the server sends about this game
        show(View::MENU);
    }

    // The server moved the game to a new phase, or we joined one as a spectator
    void on_phase(const json& j) {
        start_timer(j.value("seconds", 0LL));
        if (m_phase == "BETTING") {
            select_bet_row(0);
            if (!m_spectating) m_sound.play(BETTING_SOUND);
            show(View::BETTING);
        }
        else if (m_phase == "COUNTDOWN") show(View::COUNTDOWN);
        else if (m_phase == "LIVE") {
            m_passage = j.value("passage", "");
            m_length = static_cast<int>(m_passage.size());
            if (!m_spectating) { m_chat_open = false; m_chat_text.clear(); }   // the keys are for racing now
            m_position = m_confirmed = 0;
            m_wrong_until = {};
            m_event.clear();
            m_disqualified = m_someone_finished = false;
            m_racers.clear();   // "progress" follows right away
            m_race_start = Clock::now() - milliseconds(j.value("elapsed_ms", 0LL));
            show(View::RACE);
        }
        else if (m_phase == "FINISHED") {
            m_results.clear();
            for (const json& r : j.at("results")) {
                Result row{r.value("account_id", 0LL), r.value("name", "?"), 0, r.value("chars_correct", 0), 0, r.value("disqualified", false)};
                if (r.contains("place") && r["place"].is_number_integer()) {   // null if they didn't finish
                    row.place = r["place"].get<int>();
                    row.finish_ms = r.value("finish_ms", 0LL);
                }
                m_results.push_back(row);
            }
            m_winnings.clear();
            for (const json& w : j.at("winnings"))
                m_winnings.push_back({w.value("account_id", 0LL), w.value("name", "?"), parse_money(w.value("net", ""))});
            const bool i_won = !m_results.empty() && m_results[0].place == 1 && m_results[0].id == m_me;
            if (!m_spectating) m_sound.play(i_won ? WIN_SOUND : LOSE_SOUND);
            show(View::RESULTS);
        }
        else if (m_phase == "CANCELLED") show(View::LOBBY);   // its button shows why
    }

    void request_balance() { m_conn.send({{"type", "balance"}}); }

    // The stake box holds your total bet on the selected racer, so raising, lowering and removing a
    // bet are all the same thing: change the number, hit ENTER.
    void on_betting_key(const KeyPress& k) {
        if (m_players.empty()) return;
        const int last = static_cast<int>(m_players.size()) - 1;
        const long long stake = m_stake.empty() ? 0 : std::stoll(m_stake);

        switch (k.key) {
            case Key::UP:   select_bet_row(std::max(0, m_bet_row - 1)); break;
            case Key::DOWN: select_bet_row(std::min(last, m_bet_row + 1)); break;
            case Key::LEFT:
            case Key::RIGHT:
                m_stake = std::to_string(std::clamp(stake + (k.key == Key::LEFT ? -10 : 10), 0LL, 99999999LL));
                m_stake_edited = true;
                m_stake_typing = false;
                m_message.clear();   // an old message would hide "Not saved yet"
                break;
            case Key::BACKSPACE:
                if (!m_stake.empty()) m_stake.pop_back();
                m_stake_edited = m_stake_typing = true;
                m_message.clear();
                break;
            case Key::CHAR:
                if (k.ch >= '0' && k.ch <= '9') {
                    if (!m_stake_typing || m_stake == "0") m_stake.clear();   // the first digit replaces the number shown
                    m_stake_edited = m_stake_typing = true;
                    m_message.clear();
                    if (m_stake.size() < 8) m_stake += k.ch;
                }
                else if (k.ch == 'x' || k.ch == 'X') set_bet(0);
                break;
            case Key::ENTER:
                if (m_stake.empty()) error("Type how much to bet first.");
                else set_bet(stake);
                break;
            default: break;
        }
    }

    void select_bet_row(int row) {
        m_bet_row = row;
        m_message.clear();
        m_stake_edited = m_stake_typing = false;
        refresh_stake();
    }

    // Shows the current bet on the selected racer, unless you're in the middle of changing it
    void refresh_stake() {
        if (!m_stake_edited) m_stake = std::to_string(my_stake_on(bet_target()) / 10000);
    }

    void set_bet(long long stake) {
        if (stake * 10000 == my_stake_on(bet_target())) {
            error(stake ? "That's already your bet." : "You have no bet on " + clean_name(name_of(bet_target()), 20) + ".");
            return;
        }
        request({{"type", "set_bet"}, {"competitor", bet_target()}, {"stake", stake}});
    }

    // Checked here first so the passage moves the moment a key is hit. The server checks every
    // key again and its count is the real one. Wrong keys don't move you, so they aren't sent.
    void type_char(char ch) {
        if (done_typing()) return;
        if (ch != m_passage[m_position]) {
            m_wrong_until = Clock::now() + milliseconds(250);
            return;
        }
        m_wrong_until = {};
        ++m_position;
        m_conn.send({{"type", "submit_char"}, {"char", std::string(1, ch)}});
    }

    // ---- chat

    static constexpr std::size_t MAX_CHAT = 200;        // the server's limit too
    static constexpr int CHAT_MIN = 4, CHAT_MAX = 7;    // panel height: title, messages, input line

    bool done_typing() const { return m_disqualified || m_position >= static_cast<int>(m_passage.size()); }

    // Everyone in a game can chat, except a racer who is still typing the passage
    bool chat_allowed() const {
        if (m_disqualified) return false;
        switch (m_view) {
            case View::LOBBY:
            case View::BETTING:
            case View::COUNTDOWN:
            case View::RESULTS: return true;
            case View::RACE:    return m_spectating || done_typing();
            default:            return false;
        }
    }

    void on_chat_key(const KeyPress& k) {
        switch (k.key) {
            case Key::ESC:
            case Key::TAB:       m_chat_open = false; break;
            case Key::CHAR:      if (m_chat_text.size() < MAX_CHAT) m_chat_text += k.ch; break;
            case Key::BACKSPACE: if (!m_chat_text.empty()) m_chat_text.pop_back(); break;
            case Key::ENTER:
                if (m_chat_text.find_first_not_of(' ') != std::string::npos)
                    m_conn.send({{"type", "game_chat"}, {"game_id", m_game_id}, {"text", m_chat_text}});
                m_chat_text.clear();
                break;
            default: break;
        }
    }

    void add_chat(const ChatLine& line) {
        m_chat.push_back(line);
        if (m_chat.size() > 50) m_chat.erase(m_chat.begin());
        if (!m_chat_shown) ++m_unread;
    }

    // Rows free for the chat under the current screen; 0 if there are too few
    int chat_rows(const Screen& s) const {
        if (!chat_allowed()) return 0;
        const int rows = std::min(CHAT_MAX, s.h - 2 - content_height(s));
        return rows >= CHAT_MIN ? rows : 0;
    }

    void draw_chat(Screen& s, int y, int rows) {
        for (int i = 0; i < rows; ++i) s.put(0, y + i, std::string(s.w, ' '));   // it may cover part of the screen
        std::string line;
        for (int i = 0; i < s.w - 4; ++i) line += "─";
        s.put(2, y, line, m_chat_open ? GREEN : DIM);
        s.put(4, y, " CHAT ", m_chat_open ? GREEN : GREY, true);

        // Wrap every message, then show the rows that fit, newest at the bottom
        struct Row { std::string name, text; int color; };
        std::vector<Row> out;
        const std::size_t width = static_cast<std::size_t>(s.w - 6);
        for (const ChatLine& c : m_chat) {
            std::string name = c.from.empty() ? "" : c.from + (c.spectator ? " (spectator): " : ": ");
            std::string rest = c.text;
            const int color = c.from.empty() ? RED : c.mine ? CYAN : c.spectator ? WHITE : GOLD;
            do {
                const std::size_t take = width - name.size();
                out.push_back({name, rest.substr(0, take), color});
                rest = rest.size() > take ? rest.substr(take) : "";
                name.clear();
            } while (!rest.empty());
        }
        const int space = rows - 2, skip = std::max(0, static_cast<int>(out.size()) - space);
        for (int i = skip; i < static_cast<int>(out.size()); ++i) {
            s.put(3, y + 1 + i - skip, out[i].name, out[i].color, true);
            s.put(3 + static_cast<int>(out[i].name.size()), y + 1 + i - skip, out[i].text, out[i].name.empty() && out[i].color == RED ? RED : WHITE);
        }

        if (!m_chat_open) { s.put(3, y + rows - 1, "Press TAB to chat", GREY); return; }
        // A long message shows its end, where you're typing
        const std::size_t from = m_chat_text.size() > width - 4 ? m_chat_text.size() - (width - 4) : 0;
        s.put(3, y + rows - 1, "> " + m_chat_text.substr(from) + "_", YELLOW, true);
    }

    std::string chat_hint() const { return m_unread ? "TAB chat(" + std::to_string(m_unread) + ")" : "TAB chat"; }

    // Sends something we need an answer to. Ignored while still waiting for the previous answer.
    void request(const json& j) {
        if (m_busy) return;
        m_busy = true;
        m_message.clear();
        m_conn.send(j);
    }

    void request_games() {
        m_last_list = Clock::now();
        m_conn.send({{"type", "list_games"}});
    }

    void log_out() {
        m_sound.stop();
        m_me = -1;
        m_game_id = 0;
        m_busy = m_disqualified = false;
        if (m_conn.open()) show(View::AUTH_CHOICE);
        else on_disconnect();
    }

    void finish_intro() {
        m_sound.stop();
        show(View::MENU);
    }

    void go_back() {
        if (m_busy) return;   // the answer may be about to change the screen
        switch (m_view) {
            case View::TITLE:       m_quit = true; break;
            case View::AUTH_CHOICE: show(View::TITLE); break;
            case View::AUTH_FORM:   m_password.clear(); show(View::AUTH_CHOICE); break;
            case View::LOADING:     finish_intro(); break;
            case View::MENU:
                // Going back to register/login means logging out. The server ties the login to the
                // connection, so start a new one.
                log_out();
                break;
            case View::CREATE:
            case View::JOIN:        show(View::MENU); break;
            case View::LOBBY:
            case View::BETTING:
            case View::COUNTDOWN:
            case View::RACE:
            case View::RESULTS:
                if (m_phase == "FINISHED" || m_phase == "CANCELLED") leave_to_menu();   // already out of it
                else request({{"type", "leave_game"}});
                break;
        }
    }

    void on_form_key(const KeyPress& k) {
        if (m_busy) return;
        std::string& field = m_on_password ? m_password : m_username;
        switch (k.key) {
            case Key::CHAR:      if (field.size() < MAX_FIELD) field += k.ch; break;
            case Key::BACKSPACE: if (!field.empty()) field.pop_back(); break;
            case Key::TAB:       m_on_password = !m_on_password; break;
            case Key::UP:        m_on_password = false; break;
            case Key::DOWN:      m_on_password = true; break;
            case Key::ENTER:
                if (!m_on_password) { m_on_password = true; break; }
                if (m_username.empty() || m_password.empty()) { error("Enter a username and a password."); break; }
                request({{"type", m_login ? "login" : "register"}, {"username", m_username}, {"password", m_password}});
                break;
            default: break;
        }
    }

    // ---- state helpers

    int selected_index() const {
        for (std::size_t i = 0; i < m_games.size(); ++i)
            if (m_games[i].id == m_selected_game) return static_cast<int>(i);
        return 0;
    }

    bool lobby_full() const { return m_lobby_size > 0 && static_cast<int>(m_players.size()) == m_lobby_size; }

    bool me_ready() const {
        for (const Player& p : m_players) if (p.id == m_me) return p.ready;
        return false;
    }

    std::string balance_text() const { return "Balance: " + (m_balance < 0 ? "..." : money(m_balance)); }

    std::string name_of(long long id) const {
        for (const Player& p : m_players) if (p.id == id) return p.name;
        return "player " + std::to_string(id);
    }

    // Who a bet would go on. Racers may only back themselves; spectators can back anyone.
    long long bet_target() const {
        if (!m_spectating || m_players.empty()) return m_me;
        return m_players[std::clamp(m_bet_row, 0, static_cast<int>(m_players.size()) - 1)].id;
    }

    long long my_stake_on(long long racer) const {
        long long sum = 0;
        for (const MyBet& b : m_my_bets) if (b.racer == racer) sum += b.stake;
        return sum;
    }

    long long race_ms() const { return (Clock::now() - m_race_start) / milliseconds(1); }

    // Racers from the server, leader first, with our own position as up to date as our typing
    std::vector<Racer> live_racers() const {
        std::vector<Racer> out = m_racers;
        for (Racer& r : out) if (r.id == m_me && !m_spectating) r.position = std::max(r.position, m_position);
        std::stable_sort(out.begin(), out.end(), [](const Racer& a, const Racer& b) {
            if (a.finished != b.finished) return a.finished;
            if (a.finished) return a.finish_ms < b.finish_ms;
            if (a.disqualified != b.disqualified) return b.disqualified;   // last
            return a.position > b.position;
        });
        return out;
    }

    // ---- drawing

    static constexpr int STABLE_SLOT = 27;              // columns per stable on the join screen
    static constexpr int PLAYER_W = 13, PLAYER_H = 4;   // one lobby horse and its name

    int lobby_columns(const Screen& s) const { return std::clamp(m_lobby_size, 1, (s.w - 2) / PLAYER_W); }

    int lobby_rows(const Screen& s) const {
        int cols = lobby_columns(s);
        return std::max(1, (m_lobby_size + cols - 1) / cols);
    }

    int lobby_height(const Screen& s) const { return 2 + lobby_rows(s) * PLAYER_H + 4; }   // with one line of spectators

    // Up to MAX_SPECTATORS names, wrapped onto more lines if the window has room, then "+N more".
    // The first line is shorter because it shares its row with the corner texts.
    std::vector<std::string> spectator_lines(const Screen& s) const {
        constexpr std::size_t MAX_SPECTATORS = 10;
        if (m_spectators.empty()) return {"No spectators yet"};

        const std::size_t total = m_spectators.size();
        const int max_lines = 1 + std::clamp(s.h - 2 - CHAT_MIN - lobby_height(s), 0, 3);
        std::vector<std::string> lines = {"Spectators (" + std::to_string(total) + "):"};
        std::size_t shown = 0;
        for (; shown < std::min(total, MAX_SPECTATORS); ++shown) {
            const std::string name = " " + m_spectators[shown] + (shown + 1 < total ? "," : "");
            const std::size_t width = static_cast<std::size_t>(lines.size() == 1 ? s.w - 36 : s.w - 18);   // leaves room for "+N more"
            if (lines.back().size() + name.size() > width) {
                if (static_cast<int>(lines.size()) == max_lines) break;
                lines.emplace_back();
            }
            lines.back() += name;
        }
        if (shown < total) lines.back() += " +" + std::to_string(total - shown) + " more";
        return lines;
    }

    int content_height(const Screen& s) const {
        switch (m_view) {
            case View::TITLE:       return 5;
            case View::AUTH_CHOICE: return 5;
            case View::AUTH_FORM:   return 6;
            case View::LOADING:     return 5;
            case View::MENU:        return 7;
            case View::CREATE:      return 7;
            case View::JOIN:        return static_cast<int>(STABLE.size()) + 4;
            case View::LOBBY:       return lobby_height(s) + static_cast<int>(spectator_lines(s).size()) - 1;
            case View::BETTING:     return betting_rows(s) + BETTING_EXTRA;
            case View::COUNTDOWN:   return 11;
            case View::RACE:        return m_spectating ? 2 + static_cast<int>(m_players.size()) * lane_height(s) : 15;
            case View::RESULTS:     return result_rows(s) + 4;
        }
        return 0;
    }

    std::string hint() const {
        if (m_disqualified) return "ESC leave";
        if (m_chat_open && chat_allowed()) return "ENTER send   ESC close chat";
        switch (m_view) {
            case View::TITLE:       return "ENTER start   ESC quit";
            case View::AUTH_CHOICE: return "LEFT/RIGHT choose   ENTER select   ESC go back";
            case View::AUTH_FORM:   return "UP/DOWN switch field   ENTER next/submit   ESC go back";
            case View::LOADING:     return "ENTER skip";
            case View::MENU:        return "LEFT/RIGHT choose   ENTER select   ESC go back (logs out)";
            case View::CREATE:      return "LEFT/RIGHT change players   ENTER create   ESC go back";
            case View::JOIN:        return "LEFT/RIGHT choose a stable   ENTER race   S spectate   ESC go back";
            case View::LOBBY:       return (m_spectating || m_phase == "CANCELLED" ? "" : "ENTER ready/unready   ") + chat_hint() + "   ESC leave the game";
            case View::BETTING:     return m_spectating ? "UP/DOWN racer  LEFT/RIGHT amount  ENTER save  X remove  " + chat_hint() + "  ESC leave"
                                                        : "LEFT/RIGHT or type amount   ENTER save   X remove your bet   " + chat_hint();
            case View::COUNTDOWN:   return (m_spectating ? "ESC go back   " : "Get your fingers on the keys!   ") + chat_hint();
            case View::RACE:        return m_spectating ? "ESC go back   " + chat_hint() : done_typing() ? chat_hint() : "Type the passage! Wrong keys don't move you.";
            case View::RESULTS:     return "ENTER or ESC back to the menu   " + chat_hint();
        }
        return "";
    }

    void draw_horse(Screen& s, int y) {
        const auto now = Clock::now();
        const auto step = static_cast<int>((now - m_run_start) / FRAME_TIME);
        const int x = -HORSE_W + step * HORSE_STEP;

        // Run the ground lines across the whole window; the horse's own piece is drawn over them
        std::string ground, track;
        for (int i = 0; i < s.w; ++i) { ground += "_"; track += "-"; }
        s.put(0, y + HORSE_H - 2, ground, BROWN);
        s.put(0, y + HORSE_H - 1, track, BROWN);

        if (x < s.w) {
            const auto& frame = HORSE_FRAMES[step % HORSE_FRAMES.size()];
            for (int i = 0; i < HORSE_H; ++i) s.put(x, y + i, frame[i], i < HORSE_H - 2 ? WHITE : BROWN);
        }
        const int run_steps = (s.w + HORSE_W + HORSE_STEP - 1) / HORSE_STEP;
        if (now >= m_run_start + run_steps * FRAME_TIME + HORSE_PAUSE) m_run_start = now;
    }

    // Two boxes side by side, the chosen one green
    void draw_choice(Screen& s, int y, const std::string& a, const std::string& b, bool second) {
        constexpr int bw = 24, gap = 6;
        const int x = (s.w - 2 * bw - gap) / 2;
        for (int i = 0; i < 2; ++i) {
            const std::string& text = i ? b : a;
            const bool on = second == (i == 1);
            const int bx = x + i * (bw + gap);
            s.box(bx, y, bw, 5, on ? GREEN : GREY, on);
            s.put(bx + (bw - text_width(text)) / 2, y + 2, text, on ? GREEN : GREY, on);
        }
    }

    void draw_content(Screen& s, int y) {
        switch (m_view) {
            case View::TITLE:
                s.button(y, "Hit ENTER", GREEN);
                s.center(y + 4, m_message, RED);
                break;
            case View::AUTH_CHOICE: draw_choice(s, y, "REGISTER", "LOGIN", m_login); break;
            case View::AUTH_FORM:   draw_form(s, y); break;
            case View::LOADING:     draw_loading(s, y); break;
            case View::MENU:
                draw_choice(s, y, "CREATE", "JOIN", m_join);
                s.center(y + 6, "Account: " + clean_name(m_username, MAX_FIELD) + "     " + balance_text(), GOLD, true);
                break;
            case View::CREATE:
                s.center(y, "Players in this game", WHITE);
                s.center(y + 1, std::string(m_size > MIN_PLAYERS ? "<" : " ") + "   " + std::to_string(m_size) + "   " +
                                (m_size < MAX_PLAYERS ? ">" : " "), YELLOW, true);
                s.button(y + 3, "CREATE", GREEN);
                s.center(y + 6, m_message, RED);
                break;
            case View::JOIN:  draw_join(s, y); break;
            case View::LOBBY: draw_lobby(s, y); break;
            case View::BETTING:   draw_betting(s, y); break;
            case View::COUNTDOWN: draw_countdown(s, y); break;
            case View::RACE:
                if (m_spectating) draw_race_spectator(s, y);
                else              draw_race_typing(s, y);
                break;
            case View::RESULTS:   draw_results(s, y); break;
        }
    }

    void draw_loading(Screen& s, int y) {
        constexpr int bw = 50, inside = bw - 2;
        const int x = (s.w - bw) / 2;
        const auto passed = std::min<Clock::duration>(Clock::now() - m_intro_start, INTRO_TIME);
        const int filled = static_cast<int>(inside * passed / INTRO_TIME);
        std::string bar;
        for (int i = 0; i < filled; ++i) bar += "█";
        s.center(y, "Opening the gates...", GOLD, true);
        s.box(x, y + 1, bw, 3, GOLD);
        s.put(x + 1, y + 2, bar, GREEN);
        s.center(y + 4, std::to_string(100 * passed / INTRO_TIME) + "%", WHITE);
    }

    void draw_form(Screen& s, int y) {
        constexpr int bw = 44;
        const int x = (s.w - bw) / 2;
        s.box(x, y, bw, 4, GREEN, true);
        s.put(x + 2, y, m_login ? " LOGIN " : " REGISTER ", GREEN, true);
        for (int i = 0; i < 2; ++i) {
            const bool on = m_on_password == (i == 1);
            const std::string value = i ? std::string(m_password.size(), '*') : m_username;
            s.put(x + 3, y + 1 + i, i ? "Password:" : "Username:", on ? YELLOW : GREY, on);
            s.put(x + 14, y + 1 + i, value + (on ? "█" : ""), WHITE);
        }
        s.center(y + 5, m_busy ? "Checking..." : m_message, m_busy ? GREY : RED);
    }

    void draw_join(Screen& s, int y) {
        const int art_h = static_cast<int>(STABLE.size());
        if (m_games.empty()) {
            s.center(y + art_h / 2, m_games_loaded ? "No games yet. Go back and create one!" : "Loading games...", GREY);
            return;
        }
        const int total = static_cast<int>(m_games.size()), selected = selected_index();
        const int visible = std::min(total, (s.w - 6) / STABLE_SLOT);
        const int first = std::clamp(selected - visible / 2, 0, total - visible);   // keeps the selected one in view
        const int x0 = (s.w - visible * STABLE_SLOT) / 2, art_x = (STABLE_SLOT - art_width(STABLE)) / 2;

        for (int i = 0; i < visible; ++i) {
            const GameRow& g = m_games[first + i];
            const bool on = first + i == selected;
            const int x = x0 + i * STABLE_SLOT, color = on ? GREEN : GREY;
            auto label = [&](int row, const std::string& text, int c) {
                s.put(x + (STABLE_SLOT - text_width(text)) / 2, row, text, c, on);
            };
            s.art(x + art_x, y, STABLE, color, on);
            label(y + art_h, (on ? "> GAME " : "GAME ") + std::to_string(g.id) + (on ? " <" : ""), color);
            label(y + art_h + 1, std::to_string(g.players) + "/" + std::to_string(g.size) + " players", color);
            const bool open = g.phase == "WAITING_FOR_PLAYERS" && g.players < g.size;
            label(y + art_h + 2, open ? "OPEN" : g.phase == "WAITING_FOR_PLAYERS" ? "FULL - S to watch" : "STARTED - S to watch", open ? color : RED);
        }
        if (first > 0)               s.put(1, y + art_h / 2, "<", YELLOW, true);
        if (first + visible < total) s.put(s.w - 2, y + art_h / 2, ">", YELLOW, true);
        s.center(y + art_h + 3, m_message, RED);
    }

    void draw_lobby(Screen& s, int y) {
        const int joined = static_cast<int>(m_players.size());
        const int ready = static_cast<int>(std::count_if(m_players.begin(), m_players.end(), [](const Player& p) { return p.ready; }));
        const std::string size = std::to_string(m_lobby_size);

        // Counts in the window's top right corner, or just under the header if it's in the way
        const std::string players_text = std::to_string(joined) + "/" + size + " players", ready_text = std::to_string(ready) + "/" + size + " ready";
        const bool header_in_way = s.w < art_width(HEADER_WIDE) + 34;
        const int cy = header_in_way ? y : 0;
        s.put(s.w - 2 - text_width(players_text), cy, players_text, WHITE, true);
        s.put(s.w - 2 - text_width(ready_text), cy + 1, ready_text, lobby_full() && ready == joined ? GREEN : YELLOW, true);
        s.put(2, cy, "GAME " + std::to_string(m_game_id), WHITE, true);
        if (m_spectating) s.put(2, cy + 1, "SPECTATING", CYAN, true);

        const std::vector<std::string> watching = spectator_lines(s);
        for (std::size_t i = 0; i < watching.size(); ++i)
            s.center(y + 1 + static_cast<int>(i), watching[i], m_spectators.empty() ? DIM : CYAN);
        y += static_cast<int>(watching.size()) - 1;   // extra lines push the horses down

        const int cols = lobby_columns(s), x0 = (s.w - cols * PLAYER_W) / 2;
        const auto legs = (Clock::now().time_since_epoch() / milliseconds(250)) % 2;
        for (int i = 0; i < m_lobby_size; ++i) {
            const int x = x0 + (i % cols) * PLAYER_W, py = y + 2 + (i / cols) * PLAYER_H;
            const bool taken = i < joined;
            const int color = !taken ? DIM : m_players[i].ready ? GREEN : YELLOW;
            s.art(x + 1, py, SMALL_HORSE[taken && m_players[i].ready ? legs : 0], color, taken);

            const bool me = taken && m_players[i].id == m_me;
            const std::string name = taken ? clean_name(m_players[i].name, PLAYER_W - 2) : "empty";
            s.put(x + (PLAYER_W - text_width(name)) / 2, py + 3, name, me ? CYAN : color, me);
        }

        const int by = y + 2 + lobby_rows(s) * PLAYER_H;
        if (m_phase != "WAITING_FOR_PLAYERS") {
            const bool cancelled = m_phase == "CANCELLED";
            s.button(by, m_phase_text.empty() ? "Everyone is ready!" : m_phase_text, cancelled ? RED : GREEN);
        }
        else if (!lobby_full()) {
            const int missing = m_lobby_size - joined;
            s.button(by, "Waiting for " + std::to_string(missing) + " more player" + (missing == 1 ? "" : "s"), GREY, false);
        }
        else if (m_spectating) s.button(by, "Waiting for everyone to ready", YELLOW, false);
        else if (me_ready()) s.button(by, "READY! Hit ENTER to unready", GREEN);
        else                 s.button(by, "Hit ENTER to ready", YELLOW);
        s.center(by + 3, m_message, RED);
    }

    // ---- betting

    static constexpr int BETTING_EXTRA = 7;   // betting screen rows that aren't racers

    int betting_rows(const Screen& s) const {
        return std::clamp(static_cast<int>(m_players.size()), 1, s.h - 2 - BETTING_EXTRA);
    }

    void draw_betting(Screen& s, int y) {
        constexpr int W = 72, BAR = 20;
        const int x = (s.w - W) / 2;
        const long long left = timer();
        const std::string closes = "Closes in " + std::to_string(left) + "s";

        s.put(x, y, balance_text(), WHITE);
        s.center(y, "POOL " + money(m_pool_total), GOLD, true);
        s.put(x + W - text_width(closes), y, closes, left <= 5 ? RED : YELLOW, true);

        s.put(x + 2, y + 2, "RACER", GREY);
        s.put(x + 20, y + 2, "TOTAL BET", GREY);
        s.put(x + 33, y + 2, "SHARE OF POOL", GREY);
        s.put(x + 60, y + 2, "YOUR BETS", GREY);

        const int total = static_cast<int>(m_players.size()), rows = betting_rows(s);
        int selected = 0;
        for (int i = 0; i < total; ++i) if (m_players[i].id == bet_target()) selected = i;
        const int first = std::clamp(selected - rows / 2, 0, std::max(0, total - rows));   // scroll with the selection

        for (int i = 0; i < rows && first + i < total; ++i) {
            const Player& p = m_players[first + i];
            const bool on = first + i == selected;
            const int row = y + 3 + i, color = on ? GREEN : WHITE;
            const auto found = m_staked.find(p.id);
            const long long staked = found == m_staked.end() ? 0 : found->second, mine = my_stake_on(p.id);
            const double share = m_pool_total > 0 ? static_cast<double>(staked) / m_pool_total : 0;

            s.put(x, row, (on ? "> " : "  ") + clean_name(p.name, 16), color, on);
            s.put(x + 20, row, money(staked), color, on);
            std::string bar;
            for (int b = 0; b < static_cast<int>(share * BAR + 0.5); ++b) bar += "█";
            s.put(x + 33, row, bar, GOLD);
            s.put(x + 33 + BAR + 1, row, std::to_string(static_cast<int>(share * 100 + 0.5)) + "%", GREY);
            s.put(x + 60, row, mine ? money(mine) : "-", mine ? CYAN : DIM, mine > 0);
        }

        const int by = y + 3 + rows;
        const std::string who = m_spectating ? clean_name(name_of(bet_target()), 16) : "yourself";
        s.center(by + 1, "Your bet on " + who + ":  < " + (m_stake.empty() ? "_" : m_stake) + " >", YELLOW, true);
        const long long current = my_stake_on(bet_target());
        if (m_message.empty() && m_stake_edited && !m_stake.empty() && std::stoll(m_stake) * 10000 != current) {
            const std::string change = current == 0 ? "place this bet" : m_stake == "0" ? "remove this bet" : "change it from " + money(current);
            s.center(by + 2, "Not saved yet - hit ENTER to " + change, RED, true);
            return;
        }
        if (!m_message.empty())  s.center(by + 2, m_message, m_message_color);
        else if (!m_spectating)  s.center(by + 2, "You're racing, so you can only bet on yourself.", GREY);
    }

    // ---- race

    // A number in 6-row digits, centered
    void draw_big_number(Screen& s, int y, int number, int color) {
        std::vector<std::vector<std::string>> parts;
        for (char d : std::to_string(number)) parts.push_back(BIG_DIGITS[d - '0']);

        int w = 0;
        for (const auto& part : parts) w += art_width(part) + 1;
        int x = (s.w - w) / 2;
        for (const auto& part : parts) {
            s.art(x, y, part, color, true);
            x += art_width(part) + 1;
        }
    }

    void draw_countdown(Screen& s, int y) {
        s.center(y, "Betting is closed. Race starts in", WHITE, true);

        draw_big_number(s, y + 2, static_cast<int>(std::min(99LL, timer())), timer() <= 3 ? RED : YELLOW);

        long long mine = 0;
        for (const MyBet& b : m_my_bets) mine += b.stake;
        s.center(y + 9, "POOL " + money(m_pool_total) + "    Your bets: " + money(mine), GOLD);
        s.center(y + 10, m_message, m_message_color);
    }

    // Full horses if every lane fits with the one-line header and the chat, otherwise one row each
    int lane_height(const Screen& s) const {
        return 2 + static_cast<int>(m_players.size()) * 3 <= s.h - 2 - CHAT_MIN ? 3 : 1;
    }

    // One racer's lane: place, name and speed on the left, then the horse running to the finish line
    void draw_lane(Screen& s, int y, const Racer& r, int place, int height, bool show_percent = true) {
        const int chars = r.position, percent = m_length > 0 ? std::min(100, chars * 100 / m_length) : 0;
        const bool me = r.id == m_me;
        const bool gone = !r.connected && !r.finished;
        const int color = r.disqualified ? RED : gone ? DIM : r.finished ? GREEN : place == 1 && chars > 0 ? GOLD : me ? CYAN : WHITE;
        const std::string who = "#" + std::to_string(place) + " " + clean_name(name_of(r.id), 12);
        const std::string speed = r.disqualified ? "DQ" : gone ? "left" : std::to_string(wpm(chars, r.finished ? r.finish_ms : race_ms())) + " wpm";
        const int track = 36, finish = s.w - 3;

        if (height == 3) {
            s.put(2, y, who, color, true);
            s.put(2, y + 1, speed, color);
            s.put(2, y + 2, std::to_string(percent) + "%", color);
            for (int x = track - 14; x < finish; x += 2) s.put(x, y + 2, ".", DIM);
            for (int i = 0; i < 3; ++i) s.put(finish, y + i, "║", WHITE);
            const int x = track - 14 + (finish - track + 14 - art_width(SMALL_HORSE[0])) * percent / 100;
            const auto legs = chars > 0 && !r.finished && !gone && !r.disqualified ? (Clock::now().time_since_epoch() / milliseconds(150)) % 2 : 0;
            s.art(x, y, SMALL_HORSE[legs], color, true);
        } else {
            s.put(2, y, who, color, true);
            s.put(19, y, speed, color);
            if (show_percent) s.put(28, y, std::to_string(percent) + "%", color);
            const std::string horse = "~//^>";
            const int x = track + (finish - track - text_width(horse)) * percent / 100;
            for (int d = track; d < x; ++d) s.put(d, y, "-", DIM);
            s.put(x, y, horse, color, true);
            s.put(finish, y, "║", WHITE);
        }
    }

    std::string race_status() const {
        if (!m_message.empty()) return m_message;
        if (m_event.empty()) return "";
        if (!m_someone_finished) return m_event;   // the finish timer hasn't started
        return m_event + "   (" + std::to_string(timer()) + "s left to finish)";
    }

    static std::string clock_text(long long ms) {
        char buf[32];
        snprintf(buf, sizeof buf, "%lld:%02lld", ms / 60000, ms / 1000 % 60);
        return buf;
    }

    void draw_race_spectator(Screen& s, int y) {
        s.put(2, y, "RACE  " + clock_text(race_ms()), YELLOW, true);
        const std::string pool = "POOL " + money(m_pool_total);
        s.put(s.w - 2 - text_width(pool), y, pool, GOLD, true);

        // Lanes keep the lobby order so horses don't swap rows; the # shows who's ahead
        const std::vector<Racer> order = live_racers();
        const int height = lane_height(s);
        for (std::size_t lane = 0; lane < m_players.size(); ++lane)
            for (std::size_t i = 0; i < order.size(); ++i)
                if (order[i].id == m_players[lane].id)
                    draw_lane(s, y + 1 + static_cast<int>(lane) * height, order[i], static_cast<int>(i) + 1, height);

        s.center(y + 1 + static_cast<int>(m_players.size()) * height, race_status(), YELLOW);
    }

    // Our progress, like pacman's download bar: [-------C o  o  o  o ]  47%
    void draw_progress_bar(Screen& s, int y, int percent) {
        const int width = s.w - 24, x = 9;   // the inside of the brackets
        const int eaten = (width - 1) * percent / 100;
        const bool done = percent >= 100;

        s.put(x - 1, y, "[", WHITE, true);
        s.put(x + width, y, "]", WHITE, true);
        for (int i = 0; i < width; ++i) {
            if (i < eaten || done)  s.put(x + i, y, "-", done ? GREEN : CYAN, true);
            else if (i % 3 == 2)    s.put(x + i, y, "o", WHITE);   // fixed spots, so they get eaten one by one
        }
        if (!done) s.put(x + eaten, y, m_position % 2 ? "c" : "C", YELLOW, true);   // chomps with every letter
        s.put(x + width + 2, y, std::to_string(percent) + "%", done ? GREEN : YELLOW, true);
    }

    void draw_race_typing(Screen& s, int y) {
        const std::vector<Racer> order = live_racers();
        int my_place = 0;
        for (std::size_t i = 0; i < order.size(); ++i) if (order[i].id == m_me) my_place = static_cast<int>(i) + 1;

        // The leader on top, whoever that is
        s.put(2, y, my_place == 1 && m_position > 0 ? "YOU'RE IN THE LEAD!" : "IN THE LEAD", GOLD, true);
        const std::string time = clock_text(race_ms());
        s.put(s.w - 2 - text_width(time), y, time, YELLOW, true);
        if (!order.empty()) draw_lane(s, y + 1, order[0], 1, 3);

        s.put(2, y + 5, "YOU", CYAN, true);
        if (my_place) draw_lane(s, y + 6, order[my_place - 1], my_place, 1, false);   // our % is on the bar below

        const int size = static_cast<int>(m_passage.size());
        if (!done_typing()) draw_passage(s, y + 8);
        else if (m_disqualified) s.button(y + 8, "YOU HAVE BEEN DISQUALIFIED", RED);
        else s.center(y + 9, "You finished! Waiting for the others...", GREEN, true);

        if (m_disqualified) s.center(y + 12, "Your account has been terminated for breaking the rules.", WHITE, true);
        else draw_progress_bar(s, y + 12, size > 0 ? std::min(100, m_position * 100 / size) : 0);
        s.center(y + 14, race_status(), YELLOW);
    }

    // The typing line: an arrow over the current letter, typed text in green, and the
    // passage scrolling once you pass the middle.
    void draw_passage(Screen& s, int y) {
        const int width = s.w - 4, size = static_cast<int>(m_passage.size());
        int begin = 0;   // first character of the passage that's on screen
        if (size > width) begin = std::clamp(m_position - width / 2, 0, size - width);
        const int col = m_position - begin, x = size > width ? 2 : (s.w - size) / 2;
        const bool wrong = Clock::now() < m_wrong_until;

        s.put(x + col, y, "v", wrong ? RED : YELLOW, true);
        s.put(x, y + 1, m_passage.substr(begin, col), GREEN);
        s.put(x + col, y + 1, m_passage.substr(m_position, 1), wrong ? RED : YELLOW, true);
        s.put(x + col + 1, y + 1, m_passage.substr(m_position + 1, width - col - 1), WHITE);
    }

    // ---- results

    int result_rows(const Screen& s) const {
        return std::clamp(static_cast<int>(std::max(m_results.size(), m_winnings.size())), 1, s.h - 2 - 4);
    }

    void draw_results(Screen& s, int y) {
        const bool won = !m_results.empty() && m_results[0].place == 1;
        s.center(y, won ? (m_results[0].id == m_me ? "YOU WIN!" : clean_name(m_results[0].name, 24) + " WINS!") : "Race finished!", GOLD, true);

        bool bet = false;
        for (const Winning& w : m_winnings) {
            if (w.id != m_me) continue;
            bet = true;
            s.center(y + 1, (w.net > 0 ? "You won " + money(w.net) : w.net < 0 ? "You lost " + money(-w.net) : "You broke even") + "     " + balance_text(),
                     w.net > 0 ? GREEN : w.net < 0 ? RED : WHITE, true);
        }
        if (!bet) s.center(y + 1, "You didn't bet on this race.     " + balance_text(), GREY);

        // Said here too, because a long list can cut our own row off
        for (const Result& r : m_results)
            if (r.id == m_me) s.center(y + 2, r.place ? "You finished #" + std::to_string(r.place) : r.disqualified ? "You were disqualified and your account has been terminated" : "You didn't finish", r.disqualified ? RED : CYAN);

        constexpr int W = 74, BETS = 48;
        const int x = (s.w - W) / 2, rows = result_rows(s);
        s.put(x, y + 3, "RACE", GREY);
        s.put(x + BETS, y + 3, m_winnings.empty() ? "" : "BETS", GREY);

        // If a list is too long for the window, its last row says how many are missing
        auto list = [&](int lx, int count, auto draw_row) {
            const int shown = count > rows ? rows - 1 : count;
            for (int i = 0; i < shown; ++i) draw_row(i, y + 4 + i);
            if (count > shown) s.put(lx, y + 4 + shown, "...and " + std::to_string(count - shown) + " more", GREY);
        };
        list(x, static_cast<int>(m_results.size()), [&](int i, int row) {
            const Result& r = m_results[i];
            const int color = r.id == m_me ? CYAN : r.place == 0 ? GREY : r.place == 1 ? GOLD : WHITE;
            s.put(x, row, r.place ? "#" + std::to_string(r.place) : "--", color, true);
            s.put(x + 4, row, clean_name(r.name, 16), color);
            if (!r.place) { s.put(x + 22, row, r.disqualified ? "disqualified" : "didn't finish", r.disqualified ? RED : color); return; }
            char time[32];
            snprintf(time, sizeof time, "%.2fs", r.finish_ms / 1000.0);
            s.put(x + 22, row, time, color);
            s.put(x + 33, row, std::to_string(wpm(r.chars, r.finish_ms)) + " wpm", color);
        });
        list(x + BETS, static_cast<int>(m_winnings.size()), [&](int i, int row) {
            const Winning& w = m_winnings[i];
            s.put(x + BETS, row, clean_name(w.name, 14), w.id == m_me ? CYAN : WHITE);
            s.put(x + BETS + 15, row, (w.net > 0 ? "+" : "") + money(w.net), w.net > 0 ? GREEN : w.net < 0 ? RED : GREY, true);
        });
    }

    // ---- state

    Connection& m_conn;
    View m_view = View::TITLE;
    bool m_quit = false;
    bool m_busy = false;            // waiting for the server to answer a request
    std::string m_message;          // error or confirmation line for the current screen
    int m_message_color = RED;
    Clock::time_point m_run_start = Clock::now();   // when the horse last left the left edge

    Sound m_sound;
    Clock::time_point m_intro_start{};   // when the loading screen came up

    bool m_login = false;           // auth choice: login rather than register
    std::string m_username, m_password;
    bool m_on_password = false;     // which field is being typed in
    long long m_me = -1;            // our account id

    bool m_join = false;            // menu choice: join rather than create
    int m_size = MIN_PLAYERS;

    std::vector<GameRow> m_games;
    bool m_games_loaded = false;
    long long m_selected_game = 0;
    Clock::time_point m_last_list{};

    long long m_game_id = 0;
    int m_lobby_size = 0;
    std::vector<Player> m_players;
    std::string m_phase, m_phase_text;
    bool m_spectating = false;
    std::vector<std::string> m_spectators;   // names, shown in the lobby

    std::vector<ChatLine> m_chat;    // this game's messages, oldest first
    std::string m_chat_text;         // what we're writing
    bool m_chat_open = false;        // keys go to the chat
    bool m_chat_shown = false;       // the chat was on screen last time we drew
    int m_unread = 0;                // messages that arrived while it wasn't
    Clock::time_point m_deadline{};  // when the on-screen timer reaches 0; the server decides the real end

    // Betting. Money is in ten-thousandths, see parse_money
    long long m_balance = -1;        // -1 until the server tells us
    long long m_pool_total = 0;
    std::unordered_map<long long, long long> m_staked;   // racer -> total bet on them
    std::vector<MyBet> m_my_bets;
    std::string m_stake = "0";       // the number in the stake box
    bool m_stake_edited = false;     // changed since it last showed the real bet
    bool m_stake_typing = false;     // the next digit is added on rather than starting over
    int m_bet_row = 0;               // selected racer (spectators only)

    // Race
    std::string m_passage, m_event;
    bool m_disqualified = false;     // us, for typing too fast
    bool m_someone_finished = false; // so the finish timer is running
    int m_length = 0;
    int m_position = 0;              // how far we've typed
    int m_confirmed = 0;             // how far the server says we've typed
    Clock::time_point m_wrong_until{}, m_race_start{};
    std::vector<Racer> m_racers;

    std::vector<Result> m_results;
    std::vector<Winning> m_winnings;
};


int main(int argc, char* argv[]) {
    if (argc > 2) {
        fprintf(stderr, "usage: cli [hostname]\n");
        return 1;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "cli: needs to run in a terminal\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);       // a dead connection is handled where we read it
    struct sigaction sa{};
    sa.sa_handler = on_signal;      // no SA_RESTART, so Ctrl+C also interrupts a slow connect
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);

    const std::string host = argc == 2 ? argv[1] : "localhost";
    Connection conn(host);
    if (!conn.open()) {
        fprintf(stderr, "cli: can't connect to %s:%s. Is the server running?\n", host.c_str(), PORT);
        return 2;
    }

    Terminal terminal;
    Screen screen;
    Keyboard keyboard;
    App app(conn);

    while (!g_quit && !app.quit()) {
        app.tick();
        app.draw(screen);

        pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {conn.fd(), POLLIN, 0}};   // poll skips fd -1
        const int timeout = keyboard.waiting() ? 20 : static_cast<int>(FRAME_TIME.count()) / 2;
        if (poll(fds, 2, timeout) == -1 && errno != EINTR) break;

        if (fds[0].revents) {
            char buf[256];
            ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
            if (n == 0 || (n == -1 && errno != EINTR)) break;   // terminal closed
            if (n > 0) keyboard.feed(buf, static_cast<std::size_t>(n));
        }

        if (fds[1].revents && conn.connected()) {
            for (const json& j : conn.receive()) {
                try { app.on_message(j); }
                catch (const json::exception&) {}   // a field had the wrong type: skip the message
            }
            if (!conn.connected()) app.on_disconnect();
        }

        for (KeyPress k = keyboard.next(); k.key != Key::NONE; k = keyboard.next()) app.on_key(k);
    }
    return 0;
}
