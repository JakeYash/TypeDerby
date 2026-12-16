#ifndef USER_H
#define USER_H

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <optional> 
#include "common.h"


enum class Role {
    ADMIN,
    USER
};


struct User {
    AccountId user_id; // same ID used in the Ledger and betting Pool
    std::string username;
    std::string password_hash;
    Role role;
};


// What callers outside UserStore get back: everything except the password hash which is only needed when authenticating
struct UserInfo {
    AccountId user_id;
    std::string username;
    Role role;
};


class UserStore {
public:
    UserStore();

    Result create_user(const std::string& username, std::string_view password, Role role, AccountId& out_user_id);
    // BANNED only if the password was right
    Result authenticate_user(const std::string& username, std::string_view password, AccountId& out_user_id) const;
    Result ban_user(const AccountId& user_id, const std::string& reason);   // they can't log in again; OK if already banned
    std::optional<UserInfo> find_user(const AccountId& user_id) const;

    bool is_admin(const AccountId& user_id) const;
};


#endif