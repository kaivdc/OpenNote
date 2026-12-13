#include "AdminServer.h"
#include "AdminAssets.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool waitFor(int fd, short event, Clock::time_point deadline) {
    while (Clock::now() < deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        pollfd socket{fd, event, 0};
        const int result = poll(&socket, 1, static_cast<int>(remaining.count() + 1));
        if (result < 0 && errno == EINTR) continue;
        return result > 0 && (socket.revents & event);
    }
    return false;
}

void reply(int client, const char* status, const char* type, std::string_view content, bool head = false) {
    const std::string headers = std::string("HTTP/1.1 ") + status +
        "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff"
        "\r\nContent-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self';"
        " connect-src 'self'; frame-ancestors 'none'; base-uri 'none'\r\nReferrer-Policy: no-referrer"
        "\r\nContent-Type: " + type + "\r\nContent-Length: " + std::to_string(content.size()) + "\r\n\r\n";
    const auto deadline = Clock::now() + 1500ms;
    for (std::string_view part : {std::string_view(headers), head ? std::string_view{} : content}) {
        while (!part.empty() && waitFor(client, POLLOUT, deadline)) {
            const auto sent = send(client, part.data(), part.size(), MSG_DONTWAIT);
            if (sent < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (sent <= 0) return;
            part.remove_prefix(static_cast<std::size_t>(sent));
        }
        if (!part.empty()) return;
    }
}

std::string readHeader(int client) {
    std::string bytes;
    const auto deadline = Clock::now() + 1500ms;
    while (bytes.size() < 8192 && waitFor(client, POLLIN, deadline)) {
        char buffer[1024];
        const auto count = recv(client, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (count <= 0) return {};
        bytes.append(buffer, static_cast<std::size_t>(count));
        const auto end = bytes.find("\r\n\r\n");
        if (end != std::string::npos && end <= 8192) return bytes.substr(0, end + 2);
    }
    return {};
}

bool allowedAuthority(const std::string& host, const ServerEndpoint& endpoint) {
    const auto matches = [&](const std::string& name) {
        return host == endpointAddress({name, endpoint.port}) || (endpoint.port == 80 && host == name);
    };
    return matches(endpoint.host) || (endpoint.host == "127.0.0.1" && matches("localhost"));
}

void handle(int client, const ServerEndpoint& endpoint, const std::function<nlohmann::json()>& status) {
    constexpr auto text = "text/plain; charset=utf-8";
    std::istringstream lines(readHeader(client));
    std::string line;
    if (!std::getline(lines, line)) return;
    std::istringstream request(line);
    std::string method, path, version, extra;
    if (!(request >> method >> path >> version) || (request >> extra) || version != "HTTP/1.1") {
        reply(client, "400 Bad Request", text, "Invalid request.");
        return;
    }

    std::optional<std::string> host;
    std::optional<std::string> origin;
    bool crossSite = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto split = line.find(':');
        if (split == std::string::npos) return;
        std::string field = line.substr(0, split);
        for (auto& character : field) {
            if ('A' <= character && character <= 'Z') character += 'a' - 'A';
        }
        const auto start = line.find_first_not_of(" \t", split + 1);
        const auto last = line.find_last_not_of(" \t");
        const auto value = start == std::string::npos ? "" : line.substr(start, last - start + 1);
        if (field == "host" || field == "origin") {
            auto& target = field == "host" ? host : origin;
            if (target) {
                reply(client, "400 Bad Request", text, "Duplicate authority header.");
                return;
            }
            target = value;
        } else if (field == "sec-fetch-site" && value == "cross-site") {
            crossSite = true;
        }
    }
    if (!host || !allowedAuthority(*host, endpoint) || (origin && *origin != "http://" + *host) || crossSite) {
        reply(client, "403 Forbidden", text, "Use the local admin address.");
        return;
    }

    const bool head = method == "HEAD";
    if (method != "GET" && !head) return reply(client, "405 Method Not Allowed", text, "Read-only dashboard.");
    if (path == "/") return reply(client, "200 OK", "text/html; charset=utf-8", AdminPage, head);
    if (path == "/admin.js") return reply(client, "200 OK", "text/javascript; charset=utf-8", AdminScript, head);
    if (path == "/admin.css") return reply(client, "200 OK", "text/css; charset=utf-8", AdminStyle, head);
    if (path != "/api/status") return reply(client, "404 Not Found", text, "Unknown route.", head);

    try {
        reply(client, "200 OK", "application/json", status().dump(), head);
    } catch (const std::exception&) {
        reply(client, "503 Service Unavailable", "application/json", R"({"state":"unavailable"})", head);
    }
}
} // namespace

bool AdminServer::start(const ServerEndpoint& endpoint, std::function<nlohmann::json()> status, std::string& error) {
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listener_ < 0) {
        error = std::strerror(errno);
        return false;
    }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(endpoint.port);
    const int reuse = 1;
    const bool bound = inet_pton(AF_INET, endpoint.host.c_str(), &local.sin_addr) == 1 &&
        (ntohl(local.sin_addr.s_addr) >> 24) == 127 &&
        setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0 &&
        fcntl(listener_, F_SETFL, O_NONBLOCK) == 0 &&
        fcntl(listener_, F_SETFD, FD_CLOEXEC) == 0 &&
        bind(listener_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0 && listen(listener_, 8) == 0;
    if (!bound) {
        error = std::strerror(errno);
        stop();
        return false;
    }

    try {
        worker_ = std::jthread([fd = listener_, endpoint, status = std::move(status)](std::stop_token stop) {
            while (!stop.stop_requested()) {
                if (!waitFor(fd, POLLIN, Clock::now() + 200ms)) continue;
                const int client = accept(fd, nullptr, nullptr);
                if (client < 0) continue;
                handle(client, endpoint, status);
                close(client);
            }
        });
        return true;
    } catch (const std::exception& exception) {
        error = exception.what();
        stop();
        return false;
    }
}

void AdminServer::stop() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    if (listener_ >= 0) {
        close(listener_);
        listener_ = -1;
    }
}
