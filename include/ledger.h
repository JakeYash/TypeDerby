#ifndef LEDGER_H
#define LEDGER_H

#include <string>
#include <cstdint>
#include <chrono>
#include <vector>
#include <unordered_map>
#include "common.h"
#include "user.h"

constexpr Credits UNITS_PER_CREDIT = 10000;   // 4 decimal places , way easier for us to work in ints as we won't have unpredictable rounding error issues.
constexpr Credits MAX_AMOUNT = 1'000'000'000'000;   // 100 million credits per posting


struct Balance {
    Credits available = 0;
    Credits reserved  = 0;
};

struct Posting {
    AccountId account;
    Credits   delta_available = 0;
    Credits   delta_reserved  = 0;
    Reason    reason;
};

struct LedgerEntry {
    std::uint64_t entry_id;      // 1, 2, 3, ... in the order applied
    std::string   request_id;    // which transaction this belongs to
    AccountId     account;
    Credits       delta_available;
    Credits       delta_reserved;
    Reason        reason;
    std::chrono::system_clock::time_point time;
};


class Ledger {
public:  
    Ledger(const UserStore& user_store);  // Make sure we auto create the house account in this ledger initilization
    
    Result create_account(const AccountId& account, bool add_initial_credits = false); //
    Balance get_account_balance(const AccountId& account) const; // throws std::out_of_range if the account doesn't exist
    void print_account_balances(const AccountId& account) const;

    std::vector<LedgerEntry> entries() const; // returns all ledger entries

    // We must validate all posted transactions before executing them.
    Result apply(const std::string& request_id, const std::vector<Posting>& postings);

    Result admin_debit(const std::string& req, const AccountId& id, const AccountId& admin_id, Credits amount); //  outflow
    Result admin_credit(const std::string& req, const AccountId& id, const AccountId& admin_id,  Credits amount); // inflow
    Result reserve(const std::string& req, const AccountId& id, Credits amount); 
    Result refund(const std::string& req, const AccountId& id, Credits amount); 

private:
    const UserStore& m_users;   // we're using this just for admin checks
};


#endif