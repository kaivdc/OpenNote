#pragma once

#include "LocalBoardCommandHandler.h"
#include "PacketTransport.h"
#include "ServerEndpoint.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>

class ConnectedSocket {
public:
    explicit ConnectedSocket(int descriptor = -1) : descriptor_(descriptor) {}
    ConnectedSocket(const ConnectedSocket&) = delete;
    ConnectedSocket& operator=(const ConnectedSocket&) = delete;
    ConnectedSocket(ConnectedSocket&& other) noexcept;
    ConnectedSocket& operator=(ConnectedSocket&& other) noexcept;
    ~ConnectedSocket();

    int get() const { return descriptor_; }
    explicit operator bool() const { return descriptor_ >= 0; }

private:
    int descriptor_;
};

struct ConnectResult {
    ConnectedSocket socket;
    std::string error;
    std::unique_ptr<PacketTransport> transport{};
};

struct ClientLogin {
    std::string name;
    std::string password;
    std::string caFile;
};

class ClientConnector {
public:
    ~ClientConnector() { cancel(); }
    bool start(const ServerEndpoint& endpoint, ClientLogin login, std::string& error);
    std::optional<ConnectResult> takeResult();
    void cancel();
    bool active() const { return state_ != nullptr; }

private:
    struct Attempt;
    std::shared_ptr<Attempt> state_;
};

struct ReceivedPacket {
    std::uint8_t opcode;
    std::string payload;
};

class ClientSession {
public:
    explicit ClientSession(ConnectResult result);
    ~ClientSession();
    LocalBoardCommandHandler& commands() { return commands_; }
    std::queue<ReceivedPacket> takePackets();
    bool ended() const { return ended_.load(); }
    std::string endReason() const;
    void beginClose();

private:
    void receive();

    ConnectedSocket socket_;
    std::unique_ptr<PacketTransport> transport_;
    LocalBoardCommandHandler commands_;
    mutable std::mutex packetsMutex_;
    std::queue<ReceivedPacket> packets_;
    std::size_t queuedBytes_ = 0;
    std::string endReason_;
    std::atomic_bool ended_{false};
    std::thread reader_;
};
