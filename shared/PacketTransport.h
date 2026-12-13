#pragma once

#include "Socket.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <openssl/ssl.h>
#include <string>
#include <string_view>

using TlsContext = std::shared_ptr<SSL_CTX>;

TlsContext serverTlsContext(const std::string& certificate, const std::string& privateKey);
TlsContext clientTlsContext(const std::string& caFile);

class PacketTransport {
public:
    using Clock = std::chrono::steady_clock;
    explicit PacketTransport(SocketHandle socket) : socket_(socket) {}

    bool startTls(const TlsContext& context, bool server, const std::string& host, Clock::time_point deadline,
                  std::string& error, const std::atomic_bool* cancelled = nullptr);
    bool readHeader(std::uint8_t& opcode, std::uint32_t& size, Clock::time_point deadline,
                    const std::atomic_bool* cancelled = nullptr);
    bool readBody(std::string& body, std::uint32_t size, Clock::time_point deadline,
                  const std::atomic_bool* cancelled = nullptr);
    bool writeFrame(std::uint8_t opcode, std::string_view payload, Clock::time_point deadline,
                    const std::atomic_bool* cancelled = nullptr);
    int interrupt();
    SocketHandle socket() const { return socket_; }
    bool encrypted() const { return tls_ != nullptr; }

private:
    bool transfer(char* read, const char* write, std::size_t size, Clock::time_point deadline,
                  const std::atomic_bool* cancelled);

    SocketHandle socket_;
    std::atomic_bool interrupted_{false};
    std::unique_ptr<SSL, decltype(&SSL_free)> tls_{nullptr, SSL_free};
    std::mutex tlsMutex_;
    std::mutex writes_;
};
