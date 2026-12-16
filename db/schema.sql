-- Database schema for TypeRacer Casino (SQLite).
-- All money columns are INTEGER units (1 credit = 10,000 units). Never REAL.



CREATE TABLE IF NOT EXISTS users (
    user_id INTEGER PRIMARY KEY,
    username TEXT UNIQUE NOT NULL,
    password_hash TEXT NOT NULL,
    is_admin BOOLEAN NOT NULL DEFAULT FALSE
);

-- Accounts terminated for cheating: they can't log in. The user's row stays, because bets, results and
-- the ledger refer to it. To undo a ban: DELETE FROM banned_users WHERE user_id = ...; then restart the server.
CREATE TABLE IF NOT EXISTS banned_users (
    user_id   INTEGER PRIMARY KEY REFERENCES users(user_id),
    reason    TEXT    NOT NULL,
    banned_at INTEGER NOT NULL                    -- unix ms
);

-- One row per account: users and the "house" account.
-- NOTE: account_id references users, so on first spin-up create a "house" user
-- (admin = TRUE) before creating its account, or the insert fails with foreign keys on.
CREATE TABLE IF NOT EXISTS accounts (
    account_id INTEGER PRIMARY KEY REFERENCES users(user_id), 
    available  INTEGER NOT NULL DEFAULT 0 CHECK (available >= 0),
    reserved   INTEGER NOT NULL DEFAULT 0 CHECK (reserved  >= 0)
);

-- History: one row per posting, in the order applied.
CREATE TABLE IF NOT EXISTS ledger_entries (
    entry_id        INTEGER PRIMARY KEY AUTOINCREMENT,
    request_id      TEXT    NOT NULL REFERENCES applied_requests(request_id),
    account_id      INTEGER NOT NULL REFERENCES accounts(account_id),
    delta_available INTEGER NOT NULL,
    delta_reserved  INTEGER NOT NULL,
    reason          TEXT    NOT NULL,
    created_at      INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS ledger_entries_request ON ledger_entries(request_id);

-- Every request_id that succeeded. 
CREATE TABLE IF NOT EXISTS applied_requests (
    request_id TEXT PRIMARY KEY
);


CREATE TABLE IF NOT EXISTS bets (
    bet_id      TEXT,
    game_id  INTEGER NOT NULL REFERENCES games(game_id),
    bettor     INTEGER NOT NULL REFERENCES users(user_id), -- who placed the bet
    competitor  INTEGER NOT NULL REFERENCES users(user_id), -- who the bet is on
    stake      INTEGER NOT NULL CHECK (stake > 0),
    payout   INTEGER NOT NULL DEFAULT 0,               -- amount paid back at settlement (Bet::payout)
    status      TEXT NOT NULL CHECK (status IN ('PLACED', 'CANCELLED', 'REFUNDED', 'WON', 'LOST')),
    created_at  INTEGER NOT NULL, -- unix time in milliseconds
    Primary Key (bet_id, game_id)
);
CREATE INDEX IF NOT EXISTS bet_game_id ON bets(game_id);


-- One row per game: inserted as IN_PROGRESS on entering BETTING, updated when it ends.
CREATE TABLE IF NOT EXISTS games (
    game_id     INTEGER PRIMARY KEY,
    passage_id  INTEGER NOT NULL,                 -- id in passages.db (separate file, so no reference)
    game_size   INTEGER NOT NULL,
    fee_bps     INTEGER NOT NULL,                 -- fee rate used for this game (100 = 1%)
    -- IN_PROGRESS: inserted on entering BETTING (before any bet can reference it).
    -- FINISHED / CANCELLED: set in the same transaction as settlement / refunds.
    -- On startup, any IN_PROGRESS game is a crash leftover: refund its bets, mark CANCELLED.
    status      TEXT    NOT NULL DEFAULT 'IN_PROGRESS'
                        CHECK (status IN ('IN_PROGRESS', 'FINISHED', 'CANCELLED')),
    winner      INTEGER REFERENCES users(user_id),-- NULL until FINISHED; stays NULL if cancelled
    created_at  INTEGER NOT NULL,                 -- unix ms (system_clock), when the row was inserted
    started_at  INTEGER,                          -- unix ms, NULL if never went LIVE
    ended_at    INTEGER                           -- unix ms, NULL while IN_PROGRESS
);

-- startup recovery looks up unfinished games
CREATE INDEX IF NOT EXISTS games_status ON games(status);

-- One row per competitor per game.
CREATE TABLE IF NOT EXISTS game_results (
    game_id       INTEGER NOT NULL REFERENCES games(game_id),
    account_id    INTEGER NOT NULL REFERENCES users(user_id),
    place         INTEGER,                        -- 1 = winner, NULL = didn't finish
    finish_ms     INTEGER,                        -- time from race start, NULL = didn't finish
    chars_correct INTEGER NOT NULL,
    disconnected  INTEGER NOT NULL DEFAULT 0,     -- 1 if they dropped mid-game
    PRIMARY KEY (game_id, account_id)
);