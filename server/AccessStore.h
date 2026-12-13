#pragma once

#include "AccessProtocol.h"

#include <cstdint>
#include <ctime>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

struct Account {
    std::int64_t id = 0;
    std::string name;
    explicit operator bool() const { return id != 0; }
};

struct Credentials {
    Account account;
    std::string salt;
    std::string hash;
};

struct BoardInvite {
    std::int64_t id;
    std::uint32_t board;
    std::string code;
    std::time_t expires;
};

class AccessError : public std::runtime_error {
public:
    AccessError(int status, const char* message) : std::runtime_error(message), status(status) {}
    const int status;
};

// Shares BoardDatabase's connection. The server serializes calls with the board state lock.
class AccessStore {
public:
    explicit AccessStore(sqlite3* database) : database_(database) {}
    bool activated();
    void addAccount(const std::string& name, const std::string& password);
    void activate(const std::string& legacyOwner);
    Credentials credentials(const std::string& name);
    Account findAccount(const std::string& name);
    BoardRole role(std::uint32_t board, std::int64_t account);
    bool mayCreateBoard(std::int64_t owner);
    BoardInvite issueInvite(std::uint32_t board, BoardRole role, unsigned lifetime);
    std::uint32_t redeemInvite(std::int64_t account, const std::string& code);
    void revokeInvite(std::uint32_t board, std::int64_t invite);
    void setMember(std::uint32_t board, std::int64_t account, BoardRole role);

    static bool verify(const Credentials& credentials, const std::string& password);
    static bool validName(std::string_view name);
    static std::string randomCode();
    static std::string digest(std::string_view code);

private:
    void createSchema();
    sqlite3* database_;
};
