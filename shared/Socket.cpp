#include "Socket.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <iphlpapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

SocketRuntime::SocketRuntime() {
#ifdef _WIN32
    WSADATA data{};
    const int result = WSAStartup(MAKEWORD(2, 2), &data);
    if (result != 0) throw std::system_error(result, std::system_category(), "Could not start Winsock");
    if (data.wVersion != MAKEWORD(2, 2)) {
        WSACleanup();
        throw std::runtime_error("Winsock 2.2 is unavailable.");
    }
#endif
}

SocketRuntime::~SocketRuntime() {
#ifdef _WIN32
    WSACleanup();
#endif
}

#ifdef _WIN32
std::vector<LocalIpv4Address> localIpv4Addresses() {
    ULONG capacity = 15 * 1024;
    std::vector<unsigned char> buffer(capacity);
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    PIP_ADAPTER_ADDRESSES interfaces = nullptr;
    for (int attempts = 0; attempts < 3; ++attempts) {
        interfaces = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        const auto result = GetAdaptersAddresses(AF_INET, flags, nullptr, interfaces, &capacity);
        if (result == NO_ERROR) break;
        if (result != ERROR_BUFFER_OVERFLOW || attempts == 2) return {};
        buffer.resize(capacity);
    }

    std::vector<LocalIpv4Address> addresses;
    for (const auto* adapter = interfaces; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (const auto* ip = adapter->FirstUnicastAddress; ip; ip = ip->Next) {
            const auto* address = ip->Address.lpSockaddr;
            if (!address || address->sa_family != AF_INET) continue;
            const auto ipv4 = reinterpret_cast<const sockaddr_in*>(address)->sin_addr;
            if (ipv4.s_addr == 0 || (ntohl(ipv4.s_addr) >> 24) == 127) continue;
            addresses.push_back({adapter->IfIndex, ipv4, (adapter->Flags & IP_ADAPTER_NO_MULTICAST) == 0});
        }
    }
    return addresses;
}
#endif

Socket::~Socket() { reset(); }

Socket::Socket(Socket&& other) noexcept : handle_(std::exchange(other.handle_, InvalidSocket)) {}

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        reset();
        handle_ = std::exchange(other.handle_, InvalidSocket);
    }
    return *this;
}

void Socket::reset() {
    if (!*this) return;
#ifdef _WIN32
    closesocket(handle_);
#else
    close(handle_);
#endif
    handle_ = InvalidSocket;
}

int socketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

std::string socketErrorMessage(int error) {
    return std::system_category().message(error);
}

bool socketInterrupted(int error) {
#ifdef _WIN32
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

bool socketWouldBlock(int error) {
#ifdef _WIN32
    return error == WSAEWOULDBLOCK;
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

bool socketConnectPending(int error) {
#ifdef _WIN32
    return error == WSAEINPROGRESS || error == WSAEALREADY || socketWouldBlock(error) || socketInterrupted(error);
#else
    return error == EINPROGRESS || socketInterrupted(error);
#endif
}

bool socketTimedOut(int error) {
#ifdef _WIN32
    return error == WSAETIMEDOUT;
#else
    return error == ETIMEDOUT;
#endif
}

bool socketRefused(int error) {
#ifdef _WIN32
    return error == WSAECONNREFUSED;
#else
    return error == ECONNREFUSED;
#endif
}

bool socketNotConnected(int error) {
#ifdef _WIN32
    return error == WSAENOTCONN;
#else
    return error == ENOTCONN;
#endif
}

bool configureSocket(SocketHandle socket) {
#ifdef _WIN32
    u_long nonblocking = 1;
    if (!SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0)) {
        WSASetLastError(static_cast<int>(GetLastError()));
        return false;
    }
    return ioctlsocket(socket, FIONBIO, &nonblocking) == 0;
#else
    const int flags = fcntl(socket, F_GETFL);
    if (flags < 0 || fcntl(socket, F_SETFL, flags | O_NONBLOCK) < 0 || fcntl(socket, F_SETFD, FD_CLOEXEC) < 0) {
        return false;
    }
#ifdef SO_NOSIGPIPE
    const int noSignal = 1;
    return setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal)) == 0;
#else
    return true;
#endif
#endif
}

int socketConnectError(SocketHandle socket) {
    int error = 0;
    SocketLength length = sizeof(error);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0) {
        return socketError();
    }
    return error;
}

int waitSocket(SocketHandle socket, short events, int milliseconds) {
#ifdef _WIN32
    WSAPOLLFD descriptor{socket, events, 0};
    const int ready = WSAPoll(&descriptor, 1, milliseconds);
#else
    pollfd descriptor{socket, events, 0};
    const int ready = poll(&descriptor, 1, milliseconds);
#endif
    if (ready > 0 && (descriptor.revents & POLLNVAL)) {
#ifdef _WIN32
        WSASetLastError(WSAENOTSOCK);
#else
        errno = EBADF;
#endif
        return -1;
    }
    return ready;
}

std::ptrdiff_t readSocket(SocketHandle socket, char* buffer, std::size_t size) {
#ifdef _WIN32
    return recv(socket, buffer, static_cast<int>(std::min<std::size_t>(size, INT_MAX)), 0);
#else
    return recv(socket, buffer, size, 0);
#endif
}

std::ptrdiff_t writeSocket(SocketHandle socket, const char* buffer, std::size_t size) {
#ifdef _WIN32
    return send(socket, buffer, static_cast<int>(std::min<std::size_t>(size, INT_MAX)), 0);
#elif defined(MSG_NOSIGNAL)
    return send(socket, buffer, size, MSG_NOSIGNAL);
#else
    return send(socket, buffer, size, 0);
#endif
}

Socket listenTcp(const sockaddr_in& address, int backlog, std::string& error) {
    Socket socket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    const int enabled = 1;
#ifdef _WIN32
    constexpr int reuseOption = SO_EXCLUSIVEADDRUSE;
#else
    constexpr int reuseOption = SO_REUSEADDR;
#endif
    if (!socket || !configureSocket(socket.get()) ||
        setsockopt(socket.get(), SOL_SOCKET, reuseOption, reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0 ||
        ::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(socket.get(), backlog) != 0) {
        error = socketErrorMessage(socketError());
        return {};
    }
    return socket;
}
