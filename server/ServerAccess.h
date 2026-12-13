#pragma once

#include "AccessStore.h"
#include "PacketTransport.h"

#include <mutex>
#include <unordered_map>

struct LoginSession {
    Account account;
    std::time_t expires = 0;
};

class ServerAccess {
public:
    ServerAccess(AccessStore& store, std::mutex& state, unsigned sessionSeconds)
        : store_(store), state_(state), lifetime_(sessionSeconds) {}

    bool authenticate(int peer, PacketTransport& transport, const std::string& address);
    LoginSession session(int socket);
    void forget(int socket);

private:
    AccessStore& store_;
    std::mutex& state_;
    const unsigned lifetime_;
    std::mutex mutex_;
    std::unordered_map<int, LoginSession> connected_;
    std::unordered_map<std::string, LoginSession> tokens_;

    struct Attempts { std::time_t reset = 0; unsigned used = 0; };
    std::unordered_map<std::string, Attempts> attempts_;
    bool allowPassword(const std::string& address);
};

std::string readOperatorPassword();
