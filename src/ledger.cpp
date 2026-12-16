#include <iostream>
#include <stdexcept>
#include "db.h"
#include "ledger.h"


Ledger::Ledger(const UserStore& user_store) : m_users(user_store) // need this in the constructor so we can check if the admin_id is actually an admin when doing admin_debit and admin_credit
{
    Result result = create_account(HOUSE_ID); // create the house account with id 0 which matches the house account in the UserStore.  This is where all admin credits and debits will be posted to/from.
    // DUPLICATE just means the house account already exists from a previous run
    if (result != Result::OK && result != Result::DUPLICATE) {
        std::cerr << "Failed to create house account: " << static_cast<int>(result) << std::endl;
    }


}


Result Ledger::create_account(const AccountId& account, bool add_initial_credits) {
    if (account < 0) return Result::INVALID_REQUEST;

    // Write the account to the DB; available and reserved default to 0
    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }


    const char* sql =
    "INSERT INTO accounts (account_id) "
    "VALUES (?);";

    sqlite3_stmt* stmt = nullptr;

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "create_account: prepare failed: "
                  << sqlite3_errmsg(db) << '\n';

        return Result::DB_ERROR;
    }

    sqlite3_bind_int64(stmt, 1, account);

    int rc = sqlite3_step(stmt);
    Result result = Result::OK;

    if (rc != SQLITE_DONE) {
        result = rc == SQLITE_CONSTRAINT
            ? Result::DUPLICATE   // account already exists
            : Result::DB_ERROR;

        if (result == Result::DB_ERROR) {
            std::cerr << "create_account: insert failed: "
                      << sqlite3_errmsg(db) << '\n';
        }
    }

    // Cleanup
    sqlite3_finalize(stmt);

    // Every new account should be credited with 1,000 credits
    if (result == Result::OK && account != HOUSE_ID && add_initial_credits) {
        Result credit_result = admin_credit("init:" + std::to_string(account), account, HOUSE_ID, 1'000);  // admin_credit scales to units itself
        if (credit_result != Result::OK) {
            std::cerr << "create_account: failed to credit new account " << account << ": "
                      << static_cast<int>(credit_result) << '\n';
            return credit_result;
        }
    }

    return result;
}


void Ledger::print_account_balances(const AccountId& account) const{
    Balance balance = get_account_balance(account);

    std::cout   << "User: " << account << "\n"
                << "Balances: \n" 
                << "    Available: $" << format_credits(balance.available)
                << "    Reserved: $"  << format_credits(balance.reserved)
                << "\n";
}

// Throws std::out_of_range if the account doesn't exist, std::runtime_error on a DB failure
Balance Ledger::get_account_balance(const AccountId& account) const{
    sqlite3* db = casino_db();
    if (!db) {
        throw std::runtime_error("get_account_balance: can't open " + std::string(casino_db_path()));
    }

    const char* sql = "SELECT available, reserved FROM accounts WHERE account_id=?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::string err = sqlite3_errmsg(db);
        throw std::runtime_error("get_account_balance: prepare failed: " + err);
    }

    sqlite3_bind_int64(stmt, 1, account);

    int rc = sqlite3_step(stmt);
    Balance balance;
    std::string err;

    if (rc == SQLITE_ROW) {
        balance.available = sqlite3_column_int64(stmt, 0);
        balance.reserved  = sqlite3_column_int64(stmt, 1);
    } else if (rc != SQLITE_DONE) {
        err = sqlite3_errmsg(db);
    }

    sqlite3_finalize(stmt);

    if (rc == SQLITE_DONE) throw std::out_of_range("get_account_balance: no account " + std::to_string(account));
    if (rc != SQLITE_ROW)  throw std::runtime_error("get_account_balance: query failed: " + err);
    return balance;
}


// Throws std::runtime_error on a DB failure
std::vector<LedgerEntry> Ledger::entries() const{
    sqlite3* db = casino_db();
    if (!db) {
        throw std::runtime_error("entries: can't open " + std::string(casino_db_path()));
    }

    const char* sql =
        "SELECT entry_id, request_id, account_id, delta_available, delta_reserved, reason, created_at "
        "FROM ledger_entries ORDER BY entry_id;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::string err = sqlite3_errmsg(db);
        throw std::runtime_error("entries: prepare failed: " + err);
    }

    static const Reason all_reasons[] = {
        Reason::ADMIN_CREDIT, Reason::ADMIN_DEBIT, Reason::BET_RESERVATION, Reason::BET_REFUND,
        Reason::BET_SETTLED, Reason::BET_PAYOUT, Reason::PLATFORM_FEE, Reason::BET_CANCELLED,
    };

    std::vector<LedgerEntry> out;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        LedgerEntry e;
        e.entry_id        = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 0));
        e.request_id      = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        e.account         = sqlite3_column_int64(stmt, 2);
        e.delta_available = sqlite3_column_int64(stmt, 3);
        e.delta_reserved  = sqlite3_column_int64(stmt, 4);

        std::string_view reason = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        for (Reason r : all_reasons) {
            if (reason_string(r) == reason) { e.reason = r; break; }
        }

        e.time = std::chrono::system_clock::time_point{std::chrono::milliseconds{sqlite3_column_int64(stmt, 6)}};
        out.push_back(std::move(e));
    }

    std::string err = rc == SQLITE_DONE ? "" : sqlite3_errmsg(db);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) throw std::runtime_error("entries: query failed: " + err);
    return out;
}


Result Ledger::apply(const std::string& request_id, const std::vector<Posting>& postings){
    if (request_id.empty() || postings.empty()) return Result::INVALID_REQUEST;

    for (const Posting& p :postings){
        if (p.delta_available > MAX_AMOUNT || p.delta_available < -MAX_AMOUNT || p.delta_reserved > MAX_AMOUNT || p.delta_reserved < -MAX_AMOUNT) return Result::INVALID_AMOUNT;
        if (p.delta_available == 0 && p.delta_reserved == 0) return Result::INVALID_AMOUNT;
    }

    bool all_admin = true;
    Credits sum = 0;
    for (const Posting& p : postings) {
        if (p.reason != Reason::ADMIN_CREDIT && p.reason != Reason::ADMIN_DEBIT) all_admin = false;
        sum += p.delta_available + p.delta_reserved;
    }
    if (!all_admin && sum != 0) return Result::UNBALANCED;

    // Net change per account, so an account in several postings gets one UPDATE
    std::unordered_map<AccountId, Balance> net;
    for (const Posting&p : postings) {
        net[p.account].available += p.delta_available;
        net[p.account].reserved += p.delta_reserved;
    }

    sqlite3* db = casino_db();
    if (!db) {
        return Result::DB_ERROR;
    }

    // IMMEDIATE takes the write lock now, so no other apply can read or change balances until we commit
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        std::cerr << "apply: begin failed: " << sqlite3_errmsg(db) << '\n';
        return Result::DB_ERROR;
    }

    sqlite3_stmt* insert_request = nullptr;
    sqlite3_stmt* update_account = nullptr;
    sqlite3_stmt* insert_entry   = nullptr;

    // Rolls back, cleans up, and returns the given result
    auto fail = [&](Result r) {
        if (r == Result::DB_ERROR) std::cerr << "apply: " << sqlite3_errmsg(db) << '\n';
        sqlite3_finalize(insert_request);   // all safe on nullptr
        sqlite3_finalize(update_account);
        sqlite3_finalize(insert_entry);
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        return r;
    };

    if (sqlite3_prepare_v2(db, "INSERT INTO applied_requests (request_id) VALUES (?);", -1, &insert_request, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "UPDATE accounts SET available = available + ?, reserved = reserved + ? WHERE account_id = ?;", -1, &update_account, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT INTO ledger_entries (request_id, account_id, delta_available, delta_reserved, reason, created_at) VALUES (?, ?, ?, ?, ?, ?);", -1, &insert_entry, nullptr) != SQLITE_OK) {
        return fail(Result::DB_ERROR);
    }

    sqlite3_bind_text(insert_request, 1, request_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(insert_request);
    if (rc == SQLITE_CONSTRAINT) return fail(Result::DUPLICATE);
    if (rc != SQLITE_DONE)       return fail(Result::DB_ERROR);

    for (const std::pair<const AccountId, Balance>& entry : net) {
        sqlite3_reset(update_account);
        sqlite3_bind_int64(update_account, 1, entry.second.available);
        sqlite3_bind_int64(update_account, 2, entry.second.reserved);
        sqlite3_bind_int64(update_account, 3, entry.first);

        rc = sqlite3_step(update_account);
        if (rc == SQLITE_CONSTRAINT)   return fail(Result::INSUFFICIENT_FUNDS);  // CHECK (>= 0) failed
        if (rc != SQLITE_DONE)         return fail(Result::DB_ERROR);
        if (sqlite3_changes(db) == 0)  return fail(Result::NO_SUCH_ACCOUNT);
    }

    std::int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    for (const Posting& p : postings) {
        std::string_view reason = reason_string(p.reason);

        sqlite3_reset(insert_entry);
        sqlite3_bind_text(insert_entry, 1, request_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insert_entry, 2, p.account);
        sqlite3_bind_int64(insert_entry, 3, p.delta_available);
        sqlite3_bind_int64(insert_entry, 4, p.delta_reserved);
        sqlite3_bind_text(insert_entry, 5, reason.data(), static_cast<int>(reason.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(insert_entry, 6, now_ms);

        if (sqlite3_step(insert_entry) != SQLITE_DONE) return fail(Result::DB_ERROR);
    }

    sqlite3_finalize(insert_request);
    sqlite3_finalize(update_account);
    sqlite3_finalize(insert_entry);
    insert_request = update_account = insert_entry = nullptr;

    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) return fail(Result::DB_ERROR);

    return Result::OK;
}


Result Ledger::admin_debit(const std::string& req, const AccountId& id, const AccountId& admin_id, Credits amount){
    if (amount <= 0 || amount > INT64_MAX / CREDIT_SCALE) return Result::INVALID_AMOUNT;
    if (!m_users.is_admin(admin_id)) return Result::BAD_CREDENTIALS;
    return apply(req, {{id, -amount * CREDIT_SCALE, 0, Reason::ADMIN_DEBIT}}); // reminder to self: a Posting is <id, delta_available, delta_reserved, reason>
}


Result Ledger::admin_credit(const std::string& req, const AccountId& id, const AccountId& admin_id, Credits amount){
    if (amount <= 0 || amount > INT64_MAX / CREDIT_SCALE) return Result::INVALID_AMOUNT;
    if (!m_users.is_admin(admin_id)) return Result::BAD_CREDENTIALS;
    return apply(req, {{id, +amount * CREDIT_SCALE, 0, Reason::ADMIN_CREDIT}});
}


Result Ledger::reserve(const std::string& req, const AccountId& id, Credits amount){
    if (amount <= 0) return Result::INVALID_AMOUNT;
    return apply(req, {{id, -amount, +amount, Reason::BET_RESERVATION}});
}


Result Ledger::refund(const std::string& req, const AccountId& id, Credits amount){
    if (amount <= 0) return Result::INVALID_AMOUNT;
    return apply(req, {{id, +amount, -amount, Reason::BET_REFUND}});
} 


// int main() {
//     Ledger ledger;
//     Result result = ledger.create_account("user1");
//     if (result != Result::OK) {
//         std::cerr << "Failed to create account: " << static_cast<int>(result) << std::endl;
//         return 1;
//     }
//     std::cout << "Account created successfully." << std::endl;
//     Result result2 = ledger.admin_credit("req1", "user1", 10000);
//     if (result2 != Result::OK) {
//         std::cerr << "Failed to credit account: " << static_cast<int>(result2) << std::endl;
//         return 1;
//     }
//     Balance balance = ledger.get_account_balance("user1");
//     std::cout << "User1 balance: available = " << balance.available << ", reserved = " << balance.reserved << std::endl;
//     return 0;
// }

