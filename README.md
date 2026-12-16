# Typing Casino

A terminal typing race with spectating and parimutuel betting, using virtual credits only.

**[Take the tour](https://jakeyash.github.io/typing-casino/)**

## Run it

The server needs Linux (it uses `epoll`); on a Mac, build it in Docker.

```bash
docker build -t typeracer-casino .
docker run -it -v "$(pwd):/workspace" -p 9003:9003 typeracer-casino
```

Inside the container:

```bash
sqlite3 db/typeracer.db < db/schema.sql
make server cli
./build/server &
./build/cli localhost
```

The client looks for optional sound files in `sounds/` and stays silent for any that are missing.

## Contributors

[Jmasri2](https://github.com/Jmasri2) · [JakeYash](https://github.com/JakeYash) · [alfredchleong](https://github.com/alfredchleong) · [afaynin](https://github.com/afaynin) · [x-Zhora-x](https://github.com/x-Zhora-x)

**Version 1.0 · C++ backend · virtual credits only**

The diagrams use [Mermaid](https://mermaid.js.org/). GitHub renders them automatically. In VS Code, install the *Markdown Preview Mermaid Support* extension and open the preview (`Cmd+Shift+V`).

---

## 1. The Short Version

**What it is:** Players race to type the same passage. Anyone in the room — spectators and competitors — can bet fake credits on who wins (though competitors only on themselves). All the bets go into one pot, and the people who backed the winner split it.

**Who uses it:**

| Role | Does what |
|---|---|
| Competitor | Joins a game, types the passage, sees opponents' progress, can bet before betting closes |
| Spectator | Watches a race, bets credits before betting closes |
| Admin | Gives or removes credits, cancels games, reviews cheating |

**How a match goes:**
Wait for players to ready → open betting → lock betting → countdown → race → declare winner → pay out.
If anything goes wrong, cancel the match and refund every bet.

**How payouts work:**
Take a 1% fee from the pot. Split the rest among the winner's backers, in proportion to how much each one bet.

**Rules that never bend:**

1. **The server decides everything.** It sets the phase, checks the typing, picks the winner and changes balances. The client only sends requests.
2. **Credits are integers.** Never use `float` or `double` for money.
3. **No duplicates.** Clients send a `bet_id` with each bet. The server turns it into a ledger request id (`bet:<game>:<bet_id>`) and builds its own for settlement and refunds (`settle:<game>`, `cancel_all:<game>`). The ledger records every request id in the `applied_requests` table, so a retried request can never create a second bet or a second payout.
4. **Every balance change is written to a ledger** in the database, inside one transaction.
5. **Games are isolated.** A message from one game/room never reaches another.

**Build order:** rooms → typing race → accounts → betting → reliability → performance.

---

## 2. System Architecture

Everything runs in one C++ process with separate components, threads from a pool are used to handle hashing and DB updates to make sure the server can always listen. The arrows show who calls whom.

```mermaid
flowchart LR
    subgraph Clients
        C[Competitor client]
        S[Spectator client]
    end

    subgraph Server["C++ application server (one process)"]
        CM[Connection Manager]
        US[User Store]
        R[Message Router]
        GM[Game Manager]
        G[Game Engine]
        TV[Typing Validator]
        B[Betting Engine]
        LED[Ledger Service]
    end

    DB[(SQLite)]

    C <-->|JSON over TCP| CM
    S <-->|JSON over TCP| CM

    CM -->|login / register| US
    CM -->|parsed message| R
    R -->|create / join / list| GM
    R -->|ready / bet / type| G
    GM -->|owns games| G
    G -->|check keystrokes| TV
    G -->|race result| B
    B -->|reserve / pay / refund| LED
    LED -->|atomic transaction| DB
    US -->|accounts| DB
    G -->|game records| DB
```

| Component | Owns | Must NOT do |
|---|---|---|
| Connection Manager | Sockets, connection-to-user map | Game logic |
| User Store | Accounts, password hashes, bans | Touch balances |
| Message Router | Reads the message `type`, forwards to the owner | Game rules or payout math |
| Game Manager | `unordered_map<GameId, Game>`: create, join, leave, list, advance phases on a timer | Payout math |
| Game Engine | Phase transitions, countdown, winner | Write balances directly (goes through the Betting Engine) |
| Typing Validator | Verified position, errors, suspicious speed (lives inside the Game Engine) | Trust client percentages or timestamps |
| Betting Engine | Pools, lock, payout calculation | Write balances directly (goes through the Ledger) |
| Ledger Service | Balances and ledger entries | Anything that isn't atomic |

---

## 3. Match Lifecycle

Only the server moves a match between phases.

```mermaid
stateDiagram-v2
    [*] --> WAITING_FOR_PLAYERS
    WAITING_FOR_PLAYERS --> BETTING: every competitor is ready
    BETTING --> COUNTDOWN: 30s betting window ends, bets locked
    COUNTDOWN --> LIVE: 15s countdown ends, passage sent
    LIVE --> SETTLING: everyone is done, or 60s after the first finisher
    SETTLING --> FINISHED: payouts credited
    FINISHED --> [*]: game removed after 2 minutes

    BETTING --> CANCELLED: competitor disconnects
    COUNTDOWN --> CANCELLED: competitor disconnects
    LIVE --> CANCELLED: nobody finishes (10 minute limit, or all left or disqualified)
    CANCELLED --> [*]: every bet refunded
```

| Phase | Accepts bets? | Accepts typing? | Key point |
|---|:---:|:---:|---|
| WAITING_FOR_PLAYERS | No | No | Players join and ready up |
| BETTING | **Yes** | No | Pool totals broadcast live; bets can be changed or cancelled |
| COUNTDOWN | No | No | Pool is frozen; typing early is rejected |
| LIVE | No | **Yes** | Server validates every character; first to finish wins |
| SETTLING | No | No | Payouts written to the ledger |
| FINISHED | No | No | Results and winnings announced |
| CANCELLED | No | No | Refund all bets, no fee |

---

## 4. Placing a Bet

The server gets the user's identity from the session, never from a `user_id` the client sends.

```mermaid
sequenceDiagram
    participant U as Bettor (spectator or competitor)
    participant R as Router
    participant G as Game Engine
    participant B as Betting Engine
    participant L as Ledger
    participant DB as SQLite
    participant Gm as Game members

    U->>R: place_bet {bet_id, competitor, stake}
    R->>G: place_bet(user from session)
    G->>G: phase == BETTING?
    G->>B: place_bet
    B->>B: not locked? valid competitor? bet_id unused?
    B->>L: reserve("bet:<game>:<bet_id>")
    L->>DB: BEGIN · record request id (UNIQUE) · available → reserved (funds ≥ 0) · COMMIT
    DB-->>L: committed
    L-->>B: reserved
    B->>DB: insert bet row
    R-->>U: place_bet result OK (private)
    R-->>Gm: pool totals (game broadcast)
```

**If the same `bet_id` arrives again:** the server returns `DUPLICATE` and nothing new is written.
**If funds are short or betting is locked:** the ledger is not changed, and the user gets a private result (`INSUFFICIENT_FUNDS`, `BETTING_LOCKED` or `WRONG_PHASE`).
**The reply carries no balance:** the client asks for it with `balance`.
**Changing a bet:** while betting is open, `set_bet` sets your total on one racer (0 removes it) and `cancel_bet` takes back one bet. Both refund through the ledger.

---

## 5. Parimutuel Payout

Worked example: five competitors and a 1% fee. Player B wins.

The math is the same for any number of competitors (2-20). Each competitor has their own pool inside the one pot; only the winner's pool decides how the pot is split.

```mermaid
flowchart LR
    P["Total pool<br/>A 300 + B 250 + C 200 + D 150 + E 100<br/>= 1,000"] --> F["1% fee<br/>10"]
    P --> D["Distributable<br/>990"]
    D --> W["Split among B's backers<br/>(B's pool = 250)"]
    W --> Y["You bet 50 on B<br/>50 / 250 = 20%<br/>20% × 990 = 198"]
```

```
Distributable = Total Pool × (1 − Fee Rate)
Payout        = (Your Stake on Winner / Total Stakes on Winner) × Distributable
```

You get back 198 credits, which includes your 50 stake, so your profit is 148.

**Integer rounding:** Floor each payout. The house account keeps the fee plus any leftover units (as one `PLATFORM_FEE` entry), so the payouts and the house share always add up to exactly the pool.

**Special cases:**

| Situation | What happens |
|---|---|
| No bets at all | Race finishes normally, nothing to settle |
| Nobody bet on the winner | Refund everyone, no fee |
| Nobody finishes | Cancel and refund (there are no ties: the first finisher wins) |
| Competitor disconnects | Before the race: cancel and refund. During the race: they stay in and count as not finished |
| Typing too fast (cheating) | The competitor is disqualified at once and the race goes on without them |
| Server restarts during settlement | A paid-out game is left alone; any other unfinished game is cancelled and refunded. The ledger never applies `settle:<game>` twice |

---

## 6. Data Model

```mermaid
erDiagram
    USER ||--|| ACCOUNT : has
    USER ||--o| BANNED_USER : "may be"
    ACCOUNT ||--o{ LEDGER_ENTRY : "changed by"
    APPLIED_REQUEST ||--|{ LEDGER_ENTRY : "records"
    USER ||--o{ BET : places
    GAME ||--o{ BET : "receives"
    GAME ||--o{ GAME_RESULT : records
    USER ||--o{ GAME_RESULT : "competes in"

    USER {
        int user_id PK
        string username "UNIQUE"
        string password_hash
        bool is_admin
    }
    BANNED_USER {
        int user_id PK
        string reason
        int banned_at
    }
    ACCOUNT {
        int account_id PK "same as user_id"
        int available "never below 0"
        int reserved "never below 0"
    }
    APPLIED_REQUEST {
        string request_id PK
    }
    LEDGER_ENTRY {
        int entry_id PK
        string request_id FK
        int account_id FK
        int delta_available "signed"
        int delta_reserved "signed"
        string reason
        int created_at
    }
    GAME {
        int game_id PK
        int passage_id "in passages.db"
        int game_size
        int fee_bps
        string status "IN_PROGRESS, FINISHED or CANCELLED"
        int winner FK "NULL unless FINISHED"
        int created_at
        int started_at
        int ended_at
    }
    BET {
        string bet_id PK
        int game_id PK
        int bettor FK
        int competitor FK
        int stake
        int payout
        string status
        int created_at
    }
    GAME_RESULT {
        int game_id PK
        int account_id PK
        int place "NULL if not finished"
        int finish_ms
        int chars_correct
        bool disconnected
    }
```

All money columns are integer units (1 credit = 10,000 units).

**Ledger transaction types:** `ADMIN_CREDIT` · `ADMIN_DEBIT` · `BET_RESERVATION` · `BET_REFUND` · `BET_SETTLED` · `BET_PAYOUT` · `PLATFORM_FEE` · `BET_CANCELLED` (defined but not used yet)

---

## 7. Who Receives Which Messages

| Scope | Sent to | Examples |
|---|---|---|
| Channel | Everyone in the same chat channel (`connect` switches channel) | Chat, system notices (joined, left, renamed, disconnected) |
| Game | Everyone in one game (competitors and spectators) | Lobby (who's in, who's ready), phase changes with the countdown, progress (up to 10/sec, only when it changed), pool totals, player finished, results, game chat |
| Private | One user | Balance, bet results and errors (the `result` field), game list |

**Every request from a client is a flat JSON line with a `type`:**

```json
{ "type": "place_bet", "bet_id": "b1", "competitor": 7, "stake": 100 }
```

The server finds the player's game from the session, so there is no `game_id`. Replies reuse the `type` and add a `result` (`OK`, `INVALID_REQUEST`, `WRONG_PHASE` and so on).

**There is no reconnect snapshot.** A spectator who joins mid-game is caught up with the lobby, phase, pool and progress. Don't assume any client saw earlier broadcasts.
