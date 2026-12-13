#pragma once

#include <cstddef>
#include <string>

#ifdef _WIN32
#include <vector>
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
using SocketLength = int;
inline constexpr SocketHandle InvalidSocket = INVALID_SOCKET;
inline constexpr int ShutdownBoth = SD_BOTH;
inline constexpr int ShutdownWrite = SD_SEND;

struct LocalIpv4Address {
    unsigned interfaceIndex;
    in_addr address;
    bool multicast;
};
std::vector<LocalIpv4Address> localIpv4Addresses();
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
using SocketHandle = int;
using SocketLength = socklen_t;
inline constexpr SocketHandle InvalidSocket = -1;
inline constexpr int ShutdownBoth = SHUT_RDWR;
inline constexpr int ShutdownWrite = SHUT_WR;
#endif

class SocketRuntime {
public:
    SocketRuntime();
    ~SocketRuntime();
    SocketRuntime(const SocketRuntime&) = delete;
    SocketRuntime& operator=(const SocketRuntime&) = delete;
};

class Socket {
public:
    Socket() = default;
    explicit Socket(SocketHandle handle) : handle_(handle) {}
    ~Socket();
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    SocketHandle get() const { return handle_; }
    explicit operator bool() const { return handle_ != InvalidSocket; }
    void reset();

private:
    SocketHandle handle_ = InvalidSocket;
};

int socketError();
std::string socketErrorMessage(int error);
bool socketInterrupted(int error);
bool socketWouldBlock(int error);
bool socketConnectPending(int error);
bool socketTimedOut(int error);
bool socketRefused(int error);
bool socketNotConnected(int error);
bool configureSocket(SocketHandle socket);
int socketConnectError(SocketHandle socket);
int waitSocket(SocketHandle socket, short events, int milliseconds);
std::ptrdiff_t readSocket(SocketHandle socket, char* buffer, std::size_t size);
std::ptrdiff_t writeSocket(SocketHandle socket, const char* buffer, std::size_t size);
Socket listenTcp(const sockaddr_in& address, int backlog, std::string& error);
