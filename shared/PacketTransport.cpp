#include "PacketTransport.h"
#include "BoardStructs.h"

#include <algorithm>
#include <cstring>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <stdexcept>

namespace {
using Clock = PacketTransport::Clock;
using namespace std::chrono_literals;

std::runtime_error diagnostic(const char* message) {
    const auto error = ERR_get_error();
    char details[256]{};
    if (error != 0) ERR_error_string_n(error, details, sizeof(details));
    return std::runtime_error(std::string(message) + (error ? std::string(": ") + details : ""));
}

TlsContext makeContext(const SSL_METHOD* method) {
    TlsContext context(SSL_CTX_new(method), SSL_CTX_free);
    if (!context || SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) {
        throw diagnostic("Could not configure TLS");
    }
    SSL_CTX_set_options(context.get(), SSL_OP_NO_RENEGOTIATION);
    return context;
}

bool expired(Clock::time_point deadline, const std::atomic_bool& interrupted, const std::atomic_bool* cancelled) {
    return interrupted.load() || (cancelled && cancelled->load()) || Clock::now() >= deadline;
}

bool waitFor(SocketHandle socket, short events, Clock::time_point deadline, const std::atomic_bool& interrupted,
             const std::atomic_bool* cancelled) {
    while (!expired(deadline, interrupted, cancelled)) {
        const auto interval = cancelled ? 100ms : 1000ms;
        const auto next = deadline == Clock::time_point::max() ? interval
            : std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::clamp(deadline - Clock::now(), Clock::duration::zero(), Clock::duration(interval)));
        const int ready = waitSocket(socket, events, static_cast<int>(next.count() + 1));
        if (ready < 0 && socketInterrupted(socketError())) continue;
        if (ready < 0) return false;
        if (ready > 0) return true;
    }
    return false;
}

short retryEvent(int sslError) {
    if (sslError == SSL_ERROR_WANT_READ) return POLLIN;
    if (sslError == SSL_ERROR_WANT_WRITE) return POLLOUT;
    return 0;
}

#ifdef _WIN32
int readBioSocket(BIO* bio, char* buffer, int size) {
    BIO_clear_retry_flags(bio);
    const auto socket = *static_cast<const SocketHandle*>(BIO_get_data(bio));
    const auto moved = readSocket(socket, buffer, size);
    if (moved < 0) {
        const int error = socketError();
        if (socketWouldBlock(error) || socketInterrupted(error)) BIO_set_retry_read(bio);
    }
    return static_cast<int>(moved);
}

int writeBioSocket(BIO* bio, const char* buffer, int size) {
    BIO_clear_retry_flags(bio);
    const auto socket = *static_cast<const SocketHandle*>(BIO_get_data(bio));
    const auto moved = writeSocket(socket, buffer, size);
    if (moved < 0) {
        const int error = socketError();
        if (socketWouldBlock(error) || socketInterrupted(error)) BIO_set_retry_write(bio);
    }
    return static_cast<int>(moved);
}

bool attachTlsSocket(SSL* tls, SocketHandle& socket) {
    // Keep the full-width Winsock handle. The connection owns it for the lifetime of the BIO.
    static const auto method = [] {
        std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> value(
            BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "OpenNote Winsock"), BIO_meth_free);
        if (value && (BIO_meth_set_read(value.get(), readBioSocket) != 1 ||
                      BIO_meth_set_write(value.get(), writeBioSocket) != 1 ||
                      BIO_meth_set_ctrl(value.get(), [](BIO*, int command, long, void*) -> long {
                          return command == BIO_CTRL_FLUSH ? 1 : 0;
                      }) != 1)) {
            value.reset();
        }
        return value;
    }();
    if (!method) return false;
    BIO* bio = BIO_new(method.get());
    if (!bio) return false;
    BIO_set_data(bio, &socket);
    BIO_set_init(bio, 1);
    SSL_set_bio(tls, bio, bio);
    return true;
}
#else
bool attachTlsSocket(SSL* tls, SocketHandle socket) {
    return SSL_set_fd(tls, socket) == 1;
}
#endif
} // namespace

TlsContext serverTlsContext(const std::string& certificate, const std::string& privateKey) {
    auto context = makeContext(TLS_server_method());
    if (SSL_CTX_use_certificate_chain_file(context.get(), certificate.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(context.get(), privateKey.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(context.get()) != 1) {
        throw diagnostic("Could not load the server certificate and private key");
    }
    return context;
}

TlsContext clientTlsContext(const std::string& caFile) {
    auto context = makeContext(TLS_client_method());
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
    const int configured = !caFile.empty() ? SSL_CTX_load_verify_locations(context.get(), caFile.c_str(), nullptr)
#ifdef _WIN32
        : SSL_CTX_load_verify_store(context.get(), "org.openssl.winstore:");
#else
        : SSL_CTX_set_default_verify_paths(context.get());
#endif
    if (configured != 1) throw diagnostic("Could not load trusted certificate authorities");
    return context;
}

bool PacketTransport::startTls(const TlsContext& context, bool server, const std::string& host,
                               Clock::time_point deadline, std::string& error,
                               const std::atomic_bool* cancelled) {
    tls_.reset(SSL_new(context.get()));
    if (!tls_ || !attachTlsSocket(tls_.get(), socket_)) {
        error = "Could not initialize the TLS connection.";
        return false;
    }
    if (server) {
        SSL_set_accept_state(tls_.get());
    } else {
        SSL_set_connect_state(tls_.get());
        SSL_set_hostflags(tls_.get(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        in_addr ip{};
        const bool ipv4 = inet_pton(AF_INET, host.c_str(), &ip) == 1;
        X509_VERIFY_PARAM* identity = SSL_get0_param(tls_.get());
        const bool configured = ipv4
            ? X509_VERIFY_PARAM_set1_ip_asc(identity, host.c_str()) == 1
            : SSL_set_tlsext_host_name(tls_.get(), host.c_str()) == 1
                && X509_VERIFY_PARAM_set1_host(identity, host.c_str(), host.size()) == 1;
        if (!configured) {
            error = "Could not configure server identity verification.";
            return false;
        }
    }

    while (!expired(deadline, interrupted_, cancelled)) {
        ERR_clear_error();
        const int result = SSL_do_handshake(tls_.get());
        if (result == 1) return true;
        const int outcome = SSL_get_error(tls_.get(), result);
        const long verification = SSL_get_verify_result(tls_.get());
        if (!server && verification != X509_V_OK) {
            error = std::string("Server certificate rejected: ") + X509_verify_cert_error_string(verification);
            return false;
        }
        const short events = retryEvent(outcome);
        if (!events) {
            error = "Could not establish TLS with this endpoint.";
            return false;
        }
        if (!waitFor(socket_, events, deadline, interrupted_, cancelled)) break;
    }
    error = "The TLS handshake timed out.";
    return false;
}

bool PacketTransport::transfer(char* read, const char* write, std::size_t size, Clock::time_point deadline,
                               const std::atomic_bool* cancelled) {
    for (std::size_t done = 0; done < size;) {
        if (expired(deadline, interrupted_, cancelled)) return false;
        std::size_t moved = 0;
        short events = 0;
        if (tls_) {
            {
                std::lock_guard lock(tlsMutex_);
                ERR_clear_error();
                const int result = read ? SSL_read_ex(tls_.get(), read + done, size - done, &moved)
                                        : SSL_write_ex(tls_.get(), write + done, size - done, &moved);
                if (result != 1) events = retryEvent(SSL_get_error(tls_.get(), result));
            }
        } else {
            const auto count = read ? readSocket(socket_, read + done, size - done)
                                    : writeSocket(socket_, write + done, size - done);
            if (count > 0) moved = static_cast<std::size_t>(count);
            if (count < 0) {
                const int code = socketError();
                if (socketInterrupted(code)) continue;
                if (socketWouldBlock(code)) events = read ? POLLIN : POLLOUT;
            }
        }
        if (moved) {
            done += moved;
            continue;
        }
        if (!events || !waitFor(socket_, events, deadline, interrupted_, cancelled)) return false;
    }
    return true;
}

int PacketTransport::interrupt() {
    interrupted_ = true;
    return shutdown(socket_, ShutdownBoth) == 0 ? 0 : socketError();
}

bool PacketTransport::readHeader(std::uint8_t& opcode, std::uint32_t& size, Clock::time_point deadline,
                                 const std::atomic_bool* cancelled) {
    char header[5];
    if (!transfer(header, nullptr, sizeof(header), deadline, cancelled)) return false;
    opcode = static_cast<std::uint8_t>(header[0]);
    std::uint32_t length;
    std::memcpy(&length, header + 1, sizeof(length));
    size = ntohl(length);
    return true;
}

bool PacketTransport::readBody(std::string& body, std::uint32_t size, Clock::time_point deadline,
                               const std::atomic_bool* cancelled) {
    if (size > MAX_PACKET_PAYLOAD_BYTES) return false;
    body.resize(size);
    return transfer(body.data(), nullptr, size, deadline, cancelled);
}

bool PacketTransport::writeFrame(std::uint8_t opcode, std::string_view payload, Clock::time_point deadline,
                                 const std::atomic_bool* cancelled) {
    if (payload.size() > MAX_PACKET_PAYLOAD_BYTES) return false;
    std::lock_guard lock(writes_);
    char header[5]{static_cast<char>(opcode)};
    const std::uint32_t length = htonl(static_cast<std::uint32_t>(payload.size()));
    std::memcpy(header + 1, &length, sizeof(length));
    return transfer(nullptr, header, sizeof(header), deadline, cancelled) &&
           transfer(nullptr, payload.data(), payload.size(), deadline, cancelled);
}
