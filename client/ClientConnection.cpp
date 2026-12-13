#include "ClientConnection.h"

#include "AccessProtocol.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto ConnectTimeout = 8s;
constexpr std::size_t MaxPendingBytes = 2 * MAX_PACKET_PAYLOAD_BYTES;
constexpr std::size_t MaxPendingFrames = 4096;
constexpr unsigned MaxConnectWorkers = 3;
std::atomic_uint connectWorkers{0};

void requireReply(PacketTransport& transport, OpCode operation, const nlohmann::json& input,
                  Clock::time_point deadline, const std::atomic_bool& cancelled) {
    std::uint8_t opcode = 0;
    std::uint32_t size = 0;
    std::string body;
    if (!transport.writeFrame(static_cast<std::uint8_t>(operation), input.dump(), deadline, &cancelled) ||
        !transport.readHeader(opcode, size, deadline, &cancelled) || size > 4096 ||
        !transport.readBody(body, size, deadline, &cancelled)) {
        throw std::runtime_error("Secure negotiation did not complete.");
    }
    const auto reply = nlohmann::json::parse(body, nullptr, false);
    if (opcode == static_cast<std::uint8_t>(OpCode::ERROR) && reply.is_object() &&
        reply.contains("errorMsg") && reply["errorMsg"].is_string()) {
        throw std::runtime_error(reply["errorMsg"].get<std::string>());
    }
    if (opcode != static_cast<std::uint8_t>(operation) || !reply.is_object() ||
        (operation == OpCode::HELLO && (!reply.contains("version") || reply["version"] != AccessProtocolVersion))) {
        throw std::runtime_error("Incompatible OpenNote access protocol.");
    }
    if (operation == OpCode::LOGIN && (!reply.contains("name") || reply["name"] != input.at("name"))) {
        throw std::runtime_error("The server did not confirm your account.");
    }
}

ConnectResult connectTo(const ServerEndpoint& endpoint, const ClientLogin& login, Clock::time_point deadline,
                        const std::atomic_bool& cancelled) {
    const std::string port = std::to_string(endpoint.port);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* result = nullptr;
    const int lookup = getaddrinfo(endpoint.host.c_str(), port.c_str(), &hints, &result);
    if (lookup != 0) return {ConnectedSocket{}, "Could not resolve the server name."};
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(result, freeaddrinfo);

    int lastError = 0;
    for (const addrinfo* address = addresses.get(); address; address = address->ai_next) {
        if (cancelled || Clock::now() >= deadline) break;

        ConnectedSocket socket(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        if (!socket) {
            lastError = errno;
            continue;
        }
        const int flags = fcntl(socket.get(), F_GETFL);
        if (flags < 0 || fcntl(socket.get(), F_SETFL, flags | O_NONBLOCK) < 0 ||
            fcntl(socket.get(), F_SETFD, FD_CLOEXEC) < 0) {
            lastError = errno;
            continue;
        }

        int error = 0;
        if (connect(socket.get(), address->ai_addr, address->ai_addrlen) < 0) {
            error = errno;
            if (error == EINPROGRESS || error == EINTR) {
                while (!cancelled && Clock::now() < deadline) {
                    pollfd ready{socket.get(), POLLOUT, 0};
                    const int count = poll(&ready, 1, 100);
                    if (count < 0 && errno == EINTR) continue;
                    if (count == 0) continue;
                    if (count < 0) {
                        error = errno;
                    } else {
                        socklen_t length = sizeof(error);
                        if (getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &error, &length) < 0) {
                            error = errno;
                        }
                    }
                    break;
                }
            }
        }
        if (cancelled || Clock::now() >= deadline) break;
        if (error != 0) {
            lastError = error;
            continue;
        }

        const timeval sendTimeout{2, 0};
        if (fcntl(socket.get(), F_SETFL, flags) < 0 ||
            setsockopt(socket.get(), SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout)) < 0) {
            lastError = errno;
            continue;
        }
#ifdef SO_NOSIGPIPE
        const int noSignal = 1;
        if (setsockopt(socket.get(), SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal)) < 0) {
            lastError = errno;
            continue;
        }
#endif
        auto transport = std::make_unique<PacketTransport>(socket.get());
        if (endpoint.tls) {
            std::string message;
            if (!transport->startTls(clientTlsContext(login.caFile), false, endpoint.host, deadline, message, &cancelled)) {
                throw std::runtime_error(message);
            }
            requireReply(*transport, OpCode::HELLO, {{"version", AccessProtocolVersion}}, deadline, cancelled);
            requireReply(*transport, OpCode::LOGIN, {{"name", login.name}, {"password", login.password}}, deadline, cancelled);
        }
        return {std::move(socket), {}, std::move(transport)};
    }

    if (Clock::now() >= deadline || lastError == ETIMEDOUT) {
        return {ConnectedSocket{}, "Connection timed out. Check the address and port."};
    }
    if (lastError == ECONNREFUSED) {
        return {ConnectedSocket{}, "Connection refused. Check that OpenNote is running on this port."};
    }
    return {ConnectedSocket{}, lastError == 0 ? "Could not connect to this server."
                                            : "Could not connect: " + std::string(std::strerror(lastError))};
}

} // namespace

struct ClientConnector::Attempt {
    explicit Attempt(Clock::time_point expires) : deadline(expires) {}
    const Clock::time_point deadline;
    std::atomic_bool cancelled{false};
    std::mutex mutex;
    std::optional<ConnectResult> result;
};

ConnectedSocket::ConnectedSocket(ConnectedSocket&& other) noexcept
    : descriptor_(std::exchange(other.descriptor_, -1)) {}

ConnectedSocket& ConnectedSocket::operator=(ConnectedSocket&& other) noexcept {
    if (this != &other) {
        if (descriptor_ >= 0) close(descriptor_);
        descriptor_ = std::exchange(other.descriptor_, -1);
    }
    return *this;
}

ConnectedSocket::~ConnectedSocket() {
    if (descriptor_ >= 0) close(descriptor_);
}

bool ClientConnector::start(const ServerEndpoint& endpoint, ClientLogin login, std::string& error) {
    cancel();
    if (connectWorkers.fetch_add(1) >= MaxConnectWorkers) {
        connectWorkers.fetch_sub(1);
        error = "Name lookups are still finishing. Wait a moment and retry.";
        return false;
    }

    try {
        auto state = std::make_shared<Attempt>(Clock::now() + ConnectTimeout);
        // A cancelled system DNS lookup can finish independently. It owns only this attempt.
        std::thread([state, endpoint, login = std::move(login)]() mutable {
            try {
                auto result = connectTo(endpoint, login, state->deadline, state->cancelled);
                std::lock_guard lock(state->mutex);
                if (!state->cancelled) state->result = std::move(result);
            } catch (const std::exception& exception) {
                std::lock_guard lock(state->mutex);
                if (!state->cancelled) {
                    state->result = ConnectResult{ConnectedSocket{}, exception.what()};
                }
            }
            if (!login.password.empty()) OPENSSL_cleanse(login.password.data(), login.password.size());
            connectWorkers.fetch_sub(1);
        }).detach();
        state_ = std::move(state);
        return true;
    } catch (const std::exception&) {
        connectWorkers.fetch_sub(1);
        error = "Could not start a connection worker.";
        return false;
    }
}

std::optional<ConnectResult> ClientConnector::takeResult() {
    if (!state_) return std::nullopt;

    std::optional<ConnectResult> result;
    {
        std::lock_guard lock(state_->mutex);
        if (state_->result) result = std::move(state_->result);
        else if (Clock::now() >= state_->deadline) {
            result = ConnectResult{ConnectedSocket{}, "Connection timed out. Check the address and port."};
        }
    }
    if (result) cancel();
    return result;
}

void ClientConnector::cancel() {
    if (!state_) return;
    state_->cancelled = true;
    state_.reset();
}

ClientSession::ClientSession(ConnectResult result)
    : socket_(std::move(result.socket)), transport_(std::move(result.transport)), commands_(*transport_),
      reader_(&ClientSession::receive, this) {
    commands_.setBoardReady(false);
}

ClientSession::~ClientSession() {
    shutdown(socket_.get(), SHUT_RDWR);
    commands_.stopSending(true);
    if (reader_.joinable()) reader_.join();
}

void ClientSession::beginClose() {
    commands_.sendDisconnect();
    commands_.finishSending();
}

std::queue<ReceivedPacket> ClientSession::takePackets() {
    std::lock_guard lock(packetsMutex_);
    std::queue<ReceivedPacket> pending;
    pending.swap(packets_);
    queuedBytes_ = 0;
    return pending;
}

std::string ClientSession::endReason() const {
    std::lock_guard lock(packetsMutex_);
    return endReason_;
}

void ClientSession::receive() {
    std::string reason = "Connection closed by the server.";
    try {
        std::uint8_t opcode;
        std::uint32_t size;
        while (transport_->readHeader(opcode, size, Clock::time_point::max())) {
            if (size > MAX_PACKET_PAYLOAD_BYTES) {
                reason = "The server sent an invalid OpenNote packet.";
                break;
            }

            std::string payload;
            if (!transport_->readBody(payload, size, Clock::now() + 60s)) break;
            if (opcode == static_cast<std::uint8_t>(OpCode::HEARTBEAT)) continue;
            if (opcode == static_cast<std::uint8_t>(OpCode::DISCONNECT)) break;

            std::lock_guard lock(packetsMutex_);
            if (packets_.size() >= MaxPendingFrames || size > MaxPendingBytes - queuedBytes_) {
                reason = "The connection received more updates than OpenNote could process.";
                break;
            }
            queuedBytes_ += size;
            packets_.push({opcode, std::move(payload)});
        }
    } catch (const std::exception&) {
        reason = "The connection stopped while reading a server update.";
    }
    {
        std::lock_guard lock(packetsMutex_);
        endReason_ = std::move(reason);
    }
    ended_ = true;
}
