#include "ClientConnection.h"
#include "LanDiscovery.h"
#ifdef _WIN32
#include "WindowsArguments.h"
#endif

#include <string_view>
#include <cstdlib>
#include <csignal>
#include <iostream>
#include <thread>

namespace {
using Clock = PacketTransport::Clock;
using namespace std::chrono_literals;

std::optional<ServerEndpoint> findServer(LanBrowser& browse, std::string_view name) {
    browse.update();
    for (const auto& server : browse.servers()) {
        if (server.name == name) return server.endpoint;
    }
    return std::nullopt;
}
}

int run(int argc, char** argv) {
    if (argc < 2 || argc > 4 || (argc == 4 && std::string_view(argv[3]) != "--withdrawal")) {
        std::cerr << "Usage: opennote-lan-connect-smoke DISPLAY_NAME [CA_FILE] [--withdrawal]\n";
        return 1;
    }
    const std::string_view label(argv[1]);
    const std::string ca = argc >= 3 && std::string_view(argv[2]) != "--withdrawal" ? argv[2] : "";
    const bool waitForRemoval = std::string_view(argv[argc-1]) == "--withdrawal";
    SocketRuntime network;
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    LanBrowser browse;
    browse.show(true);
    std::optional<ServerEndpoint> endpoint;
    for (const auto until = Clock::now() + 16s; Clock::now() < until;) {
        endpoint = findServer(browse, label);
        if (endpoint || !browse.error().empty()) break;
        std::this_thread::sleep_for(50ms);
    }
    if (!endpoint) {
        std::cerr << "Expected service was unavailable. " << browse.error() << '\n';
        for (const auto& server : browse.servers()) std::cerr << server.name << '\t' << endpointAddress(server.endpoint) << '\n';
        return 2;
    }
    std::cout << "DISCOVERED\t" << endpoint->host << '\t' << endpoint->port << '\t' << (endpoint->tls ? "tls" : "tcp") << std::endl;
    ClientLogin login{"", "", ca};
    if (endpoint->tls) {
        const auto* name = std::getenv("OPENNOTE_SMOKE_ACCOUNT");
        const auto* password = std::getenv("OPENNOTE_SMOKE_PASSWORD");
        if (!name || !password) {
            std::cerr << "Set OPENNOTE_SMOKE_ACCOUNT and OPENNOTE_SMOKE_PASSWORD for the test account.\n";
            return 3;
        }
        login.name = name;
        login.password = password;
    }
    ClientConnector connector;
    std::string error;
    if (!connector.start(*endpoint, std::move(login), error)) {
        std::cerr << error << '\n';
        return 3;
    }
    std::optional<ConnectResult> connection;
    while (connector.active() && !connection) {
        connection = connector.takeResult();
        if (!connection) std::this_thread::sleep_for(30ms);
    }
    if (!connection || !connection->socket) {
        if (connection) std::cerr << connection->error << '\n';
        return 4;
    }
    auto& transport = *connection->transport;
    const auto limit = Clock::now() + 5s;
    std::uint8_t opcode{};
    std::uint32_t size{};
    std::string body;
    if (!transport.writeFrame(static_cast<std::uint8_t>(OpCode::LIST_BOARDS), "{}", limit) ||
        !transport.readHeader(opcode, size, limit) || opcode != static_cast<std::uint8_t>(OpCode::BOARD_LIST) ||
        !transport.readBody(body, size, limit) || !nlohmann::json::parse(body, nullptr, false).contains("boards")) {
        std::cerr << "The discovered endpoint did not return a board list.\n";
        return 5;
    }
    transport.writeFrame(static_cast<std::uint8_t>(OpCode::DISCONNECT), "{}", limit);
    connection.reset();
    std::cout << "PASS native OpenNote connection and board list" << std::endl;

    if (waitForRemoval) {
        for (const auto until = Clock::now() + 20s; Clock::now() < until;) {
            if (!findServer(browse, label)) {
                std::cout << "PASS announcement withdrawn" << std::endl;
                return 0;
            }
            std::this_thread::sleep_for(50ms);
        }
        std::cerr << "The server announcement did not disappear.\n";
        return 6;
    }
    return 0;
}
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return runWithUtf8Arguments(argc, argv, run); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
