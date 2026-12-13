#include <cerrno>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <iostream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <memory>
#include <queue>
#include <utility>
#include <system_error>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <vector>
#include <string>
#include <unordered_map>
#include <nlohmann/json.hpp>

#include "AccessStore.h"
#include "AdminServer.h"
#include "AtomicFile.h"
#include "ServerAccess.h"
#include "BoardStructs.h"
#include "LanDiscovery.h"
#include "ServerBackup.h"
#include "ServerConfig.h"
#include "BoardDatabase.h"
#include "ServerBoardCommandProcessor.h"
#include "ServerLogging.h"
#include "PlatformPaths.h"

#ifdef _WIN32
#include "WindowsArguments.h"
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;
using json = nlohmann::json;

constexpr int AUTO_SAVE_INTERVAL_SECONDS = 30;
constexpr size_t MAX_ACTIVE_CLIENTS = 16;
constexpr size_t MAX_OUTBOUND_QUEUE_BYTES = MAX_PACKET_PAYLOAD_BYTES + 5;
constexpr int CLIENT_IDLE_TIMEOUT_SECONDS = 90;
constexpr int PACKET_READ_TIMEOUT_SECONDS = 60;
constexpr int PACKET_WRITE_TIMEOUT_SECONDS = 10;
#define MAX_LINE 256

#ifdef _WIN32
std::atomic_bool serverStopping{false};
#else
volatile sig_atomic_t serverStopping = 0;
#endif

unordered_map<uint32_t, BoardState> activeBoards; // Maps boardID to boardState in memory
unordered_map<int, uint32_t> clientBoardMap; // Maps peer IDs to active boards
unordered_map<int, vector<json>> activeSelections; // Maps each client to the objects they have selected
BoardDatabase boardDatabase;
std::unique_ptr<AccessStore> accessStore;
std::unique_ptr<ServerAccess> serverAccess;
TlsContext serverTls;
std::atomic_bool boardsHealthy{true};
mutex stateMutex;
mutex eventDispatchMutex;
mutex clientSocketsMutex;
struct OutboundPacket {
    uint8_t opcode;
    string payload;
    size_t byteCount;
};

struct ClientOutboundQueue {
    ClientOutboundQueue(Socket connection, string peer)
        : socket(std::move(connection)), transport(socket.get()), address(std::move(peer)) {}
    Socket socket;
    PacketTransport transport;
    const string address;
    std::atomic<std::time_t> expires{0};
    mutex queueMutex;
    condition_variable ready;
    condition_variable empty;
    queue<OutboundPacket> packets;
    size_t queuedBytes = 0;
    size_t packetsInFlight = 0;
    bool stopping = false;
};

unordered_map<int, shared_ptr<ClientOutboundQueue>> activeClients;
bool serverShuttingDown = false;
mutex clientThreadsMutex;
condition_variable clientThreadsFinished;
size_t activeClientThreads = 0;
mutex autoSaveMutex;
condition_variable autoSaveCondition;
bool autoSaveStopping = false;

bool handleSyncBoard(int clientSocket, const std::string& payloadStr);
bool handleSaveBoard(int clientSocket, const std::string& payloadStr);
bool handleListBoards(int clientSocket, const std::string& payloadStr);
bool handleCreateBoard(int clientSocket, const std::string& payloadStr);
bool handleDeleteBoard(int clientSocket, const std::string& payloadStr);
void handleBoardCommand(int clientSocket, OpCode opcode, const std::string& payloadStr);
void handleObjectSelection(int clientSocket, const std::string& payloadStr);

void broadcastToClients(const std::vector<int>& clients, int senderSocket, uint8_t msgType, const std::string& payloadStr, bool includeSender);
void cleanupClientSession(int clientSocket, const string& disconnectReason);
void stopClientConnections();
void waitForClientThreads();
void finishClientThread();
bool saveActiveBoards(const string& saveReason);
void autoSaveBoards(const ServerConfig& config);
void stopAutoSave();
BoardRole permissionFor(int socket, uint32_t board);
void handleAccessCommand(int socket, OpCode operation, const string& payload);
bool sendPacket(int sock, uint8_t msgType, const std::string& payloadStr);
void sendError(int sock, int errCode, const std::string& errorMsg, const string& requestType,
               const json& extraDetails = json::object());
BoardState* getBoardForSocketLocked(int clientSocket);
void sendQueuedPackets(int clientSocket, const shared_ptr<ClientOutboundQueue>& outboundQueue);
void stopOutboundQueue(int clientSocket);
void closeClientSocket(int clientSocket);
void waitForOutboundQueue(const shared_ptr<ClientOutboundQueue>& outboundQueue);

// Returns the name of a packet opcode for server log messages
string opcodeName(uint8_t msgType) {
    switch (static_cast<OpCode>(msgType)) {
        case OpCode::HEARTBEAT: return "HEARTBEAT";
        case OpCode::ERROR_RESPONSE: return "ERROR";
        case OpCode::MOVE_CARD: return "MOVE_CARD";
        case OpCode::EDIT_CARD_CONTENT: return "EDIT_CARD_CONTENT";
        case OpCode::CREATE_CARD: return "CREATE_CARD";
        case OpCode::DELETE_CARD: return "DELETE_CARD";
        case OpCode::CREATE_CONNECTOR: return "CREATE_CONNECTOR";
        case OpCode::EDIT_CONNECTOR: return "EDIT_CONNECTOR";
        case OpCode::DELETE_CONNECTOR: return "DELETE_CONNECTOR";
        case OpCode::SYNC_BOARD: return "SYNC_BOARD";
        case OpCode::DISCONNECT: return "DISCONNECT";
        case OpCode::CLIENT_CONNECTED: return "CLIENT_CONNECTED";
        case OpCode::CLIENT_DISCONNECTED: return "CLIENT_DISCONNECTED";
        case OpCode::EDIT_BOARD_THEME: return "EDIT_BOARD_THEME";
        case OpCode::DELETE_OBJECTS: return "DELETE_OBJECTS";
        case OpCode::BRING_CARD_TO_FRONT: return "BRING_CARD_TO_FRONT";
        case OpCode::SAVE_BOARD: return "SAVE_BOARD";
        case OpCode::BOARD_SAVED: return "BOARD_SAVED";
        case OpCode::LIST_BOARDS: return "LIST_BOARDS";
        case OpCode::BOARD_LIST: return "BOARD_LIST";
        case OpCode::CREATE_BOARD: return "CREATE_BOARD";
        case OpCode::DELETE_BOARD: return "DELETE_BOARD";
        case OpCode::OBJECT_SELECTION: return "OBJECT_SELECTION";
        case OpCode::HELLO: return "HELLO";
        case OpCode::LOGIN: return "LOGIN";
        case OpCode::ISSUE_INVITE: return "ISSUE_INVITE";
        case OpCode::REDEEM_INVITE: return "REDEEM_INVITE";
        case OpCode::REVOKE_INVITE: return "REVOKE_INVITE";
        case OpCode::SET_BOARD_MEMBER: return "SET_BOARD_MEMBER";
    }
    return "UNKNOWN";
}

// Lets the listener loop stop when the process receives a shutdown signal
#ifdef _WIN32
BOOL WINAPI stopServer(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    serverStopping = true;
    return TRUE;
}
#else
void stopServer(int signalNumber) {
    (void)signalNumber;
    serverStopping = 1;
}
#endif

using NetworkClock = PacketTransport::Clock;

NetworkClock::time_point networkDeadline(const ClientOutboundQueue& queue, int seconds) {
    const auto expires = queue.expires.load();
    const auto duration = expires ? std::min<std::time_t>(seconds, std::max<std::time_t>(0, expires - std::time(nullptr)))
                                  : seconds;
    return NetworkClock::now() + chrono::seconds(duration);
}

void dispatchRequest(int socket, OpCode operation, const string& payload) {
    switch (operation) {
        case OpCode::HEARTBEAT:
            logServerMessage("INFO", "clientSocket=" + to_string(socket) + " request=HEARTBEAT outcome=received");
            break;
        case OpCode::ERROR_RESPONSE: {
            const json report = json::parse(payload, nullptr, false);
            const auto unknown = report.is_object() && report.contains("unknownOpcode") &&
                report["unknownOpcode"].is_number_integer() ? report["unknownOpcode"].dump() : "unknown";
            logServerMessage("WARN", "clientSocket=" + to_string(socket) +
                             " request=ERROR outcome=client_reported_unknown_opcode opcode=" + unknown);
            break;
        }
        case OpCode::MOVE_CARD:
        case OpCode::EDIT_CARD_CONTENT:
        case OpCode::CREATE_CARD:
        case OpCode::DELETE_CARD:
        case OpCode::CREATE_CONNECTOR:
        case OpCode::EDIT_CONNECTOR:
        case OpCode::DELETE_CONNECTOR:
        case OpCode::DELETE_OBJECTS:
        case OpCode::EDIT_BOARD_THEME:
        case OpCode::BRING_CARD_TO_FRONT:
            handleBoardCommand(socket, operation, payload);
            break;
        case OpCode::OBJECT_SELECTION: handleObjectSelection(socket, payload); break;
        case OpCode::SYNC_BOARD: handleSyncBoard(socket, payload); break;
        case OpCode::SAVE_BOARD: handleSaveBoard(socket, payload); break;
        case OpCode::LIST_BOARDS: handleListBoards(socket, payload); break;
        case OpCode::CREATE_BOARD: handleCreateBoard(socket, payload); break;
        case OpCode::DELETE_BOARD: handleDeleteBoard(socket, payload); break;
        case OpCode::ISSUE_INVITE:
        case OpCode::REDEEM_INVITE:
        case OpCode::REVOKE_INVITE:
        case OpCode::SET_BOARD_MEMBER:
            handleAccessCommand(socket, operation, payload);
            break;
        default:
            sendError(socket, 400, "Unknown opcode " + to_string(static_cast<uint8_t>(operation)) + ".", "UNKNOWN");
    }
}

void ChildThread(int childSocket) {
    struct Completion {
        ~Completion() { finishClientThread(); }
    } completion;
    shared_ptr<ClientOutboundQueue> queue;
    {
        lock_guard lock(clientSocketsMutex);
        const auto client = activeClients.find(childSocket);
        if (client != activeClients.end()) queue = client->second;
    }
    if (!queue) return;

    if (serverAccess) {
        string error;
        if (!queue->transport.startTls(serverTls, true, {}, NetworkClock::now() + chrono::seconds(8), error) ||
            !serverAccess->authenticate(childSocket, queue->transport, queue->address)) {
            logServerMessage("INFO", "clientSocket=" + to_string(childSocket) + " event=connection_ended reason=secure_setup");
            closeClientSocket(childSocket);
            return;
        }
        queue->expires = serverAccess->session(childSocket).expires;
        if (queue->expires == 0) {
            closeClientSocket(childSocket);
            return;
        }
    }

    thread writer;
    try {
        writer = thread(sendQueuedPackets, childSocket, queue);
    } catch (const system_error& error) {
        logServerMessage("ERROR", string("Could not start the client writer: ") + error.what());
        closeClientSocket(childSocket);
        return;
    }

    string reason = "connection_closed";
    auto window = NetworkClock::now();
    unsigned requests = 0;
    try {
        while (true) {
            uint8_t opcode;
            uint32_t size;
            if (!queue->transport.readHeader(opcode, size, networkDeadline(*queue, CLIENT_IDLE_TIMEOUT_SECONDS))) {
                logServerMessage("INFO", "clientSocket=" + to_string(childSocket) +
                                 " event=connection_ended reason=header_read_failed_or_idle_timeout");
                break;
            }
            if (size > MAX_PACKET_PAYLOAD_BYTES) {
                sendError(childSocket, 413, "Packet payload exceeds 10 MB.", opcodeName(opcode));
                waitForOutboundQueue(queue);
                break;
            }
            if (serverAccess) {
                const auto now = NetworkClock::now();
                if (now - window >= chrono::seconds(1)) {
                    requests = 0;
                    window = now;
                }
                if (++requests > 120) {
                    sendError(childSocket, 429, "Too many requests from this session.", opcodeName(opcode));
                    waitForOutboundQueue(queue);
                    break;
                }
            }
            string body;
            if (!queue->transport.readBody(body, size, networkDeadline(*queue, PACKET_READ_TIMEOUT_SECONDS))) {
                logServerMessage("WARN", "clientSocket=" + to_string(childSocket) + " request=" + opcodeName(opcode) +
                                 " outcome=rejected reason=payload_read_failed_or_timeout");
                break;
            }
            const auto operation = static_cast<OpCode>(opcode);
            if (operation == OpCode::DISCONNECT) {
                logServerMessage("INFO", "clientSocket=" + to_string(childSocket) + " request=DISCONNECT outcome=received");
                reason = "client_request";
                break;
            }
            dispatchRequest(childSocket, operation, body);
        }
    } catch (const std::exception&) {
        sendError(childSocket, 500, "Could not process the board request.", "REQUEST");
        waitForOutboundQueue(queue);
    }

    cleanupClientSession(childSocket, reason);
    stopOutboundQueue(childSocket);
    writer.join();
    closeClientSocket(childSocket);
}

// Adds one packet to a client queue without waiting for the socket
bool sendPacket(int sock, uint8_t opcode, const string& payloadStr) {
    if (payloadStr.size() > MAX_PACKET_PAYLOAD_BYTES) return false;

    shared_ptr<ClientOutboundQueue> outboundQueue;
    {
        lock_guard<mutex> lock(clientSocketsMutex);
        auto client = activeClients.find(sock);
        if (client == activeClients.end()) return false;
        outboundQueue = client->second;
    }

    const size_t packetBytes = payloadStr.size() + 5;
    {
        lock_guard<mutex> lock(outboundQueue->queueMutex);
        if (outboundQueue->stopping || outboundQueue->queuedBytes + packetBytes > MAX_OUTBOUND_QUEUE_BYTES) {
            logServerMessage("WARN", "clientSocket=" + to_string(sock) + " event=outbound_queue_limit_reached");
            outboundQueue->transport.interrupt();
            return false;
        }
        outboundQueue->packets.push({opcode, payloadStr, packetBytes});
        outboundQueue->queuedBytes += packetBytes;
    }
    outboundQueue->ready.notify_one();
    return true;
}

// Sends queued packets for one client in the order they were added
void sendQueuedPackets(int clientSocket, const shared_ptr<ClientOutboundQueue>& outboundQueue) {
    while (true) {
        OutboundPacket packet{};
        {
            unique_lock<mutex> lock(outboundQueue->queueMutex);
            outboundQueue->ready.wait(lock, [&] {
                return outboundQueue->stopping || !outboundQueue->packets.empty();
            });
            if (outboundQueue->packets.empty() && outboundQueue->stopping) return;
            packet = std::move(outboundQueue->packets.front());
            outboundQueue->packets.pop();
            outboundQueue->packetsInFlight++;
        }

        const bool sent = outboundQueue->transport.writeFrame(
            packet.opcode, packet.payload, networkDeadline(*outboundQueue, PACKET_WRITE_TIMEOUT_SECONDS));
        {
            lock_guard<mutex> lock(outboundQueue->queueMutex);
            outboundQueue->packetsInFlight--;
            outboundQueue->queuedBytes -= packet.byteCount;
            if (!sent) {
                outboundQueue->stopping = true;
                while (!outboundQueue->packets.empty()) {
                    outboundQueue->packets.pop();
                }
                outboundQueue->queuedBytes = 0;
            }
            outboundQueue->empty.notify_all();
        }
        if (!sent) {
            logServerMessage("WARN", "clientSocket=" + to_string(clientSocket) + " event=send_failed_or_timed_out");
            outboundQueue->transport.interrupt();
            outboundQueue->ready.notify_all();
            return;
        }
    }
}

// Stops sending to a client and wakes its writer
void stopOutboundQueue(int clientSocket) {
    shared_ptr<ClientOutboundQueue> outboundQueue;
    {
        lock_guard<mutex> lock(clientSocketsMutex);
        auto client = activeClients.find(clientSocket);
        if (client == activeClients.end()) return;
        outboundQueue = client->second;
    }
    {
        lock_guard<mutex> lock(outboundQueue->queueMutex);
        outboundQueue->stopping = true;
        while (!outboundQueue->packets.empty()) {
            outboundQueue->queuedBytes -= outboundQueue->packets.front().byteCount;
            outboundQueue->packets.pop();
        }
    }
    outboundQueue->ready.notify_all();
    outboundQueue->empty.notify_all();
    outboundQueue->transport.interrupt();
}

// Waits briefly for an error reply to finish before closing a client
void waitForOutboundQueue(const shared_ptr<ClientOutboundQueue>& outboundQueue) {
    unique_lock<mutex> lock(outboundQueue->queueMutex);
    outboundQueue->empty.wait_for(lock, chrono::seconds(PACKET_WRITE_TIMEOUT_SECONDS + 1), [&] {
        return (outboundQueue->packets.empty() && outboundQueue->packetsInFlight == 0) || outboundQueue->stopping;
    });
}

// Closes a client socket after its writer has stopped
void closeClientSocket(int clientSocket) {
    if (serverAccess) serverAccess->forget(clientSocket);
    lock_guard<mutex> lock(clientSocketsMutex);
    activeClients.erase(clientSocket);
}

// Sends a JSON error response to one client
void sendError(int sock, int errCode, const string& errorMsg, const string& requestType,
               const json& extraDetails) {
    const string level = errCode >= 500 ? "ERROR" : "WARN";
    logServerMessage(level, "clientSocket=" + to_string(sock) + " request=" + requestType +
                     " outcome=rejected errorCode=" + to_string(errCode) + " message=" + errorMsg);
    json errorPayload = {{"errCode", errCode}, {"errorMsg", errorMsg}, {"requestType", requestType}};
    if (extraDetails.is_object()) {
        for (auto it = extraDetails.begin(); it != extraDetails.end(); ++it) {
            errorPayload[it.key()] = it.value();
        }
    }
    const string jsonPayload = errorPayload.dump();
    if (!sendPacket(sock, static_cast<uint8_t>(OpCode::ERROR_RESPONSE), jsonPayload)) {
        logServerMessage("ERROR", "clientSocket=" + to_string(sock) + " request=" + requestType + " response=send_failed");
    }
}

// Starts the server listener and accepts client connections
class InstanceLock {
public:
#ifdef _WIN32
    explicit InstanceLock(const std::filesystem::path& path)
        : descriptor(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {
        if (descriptor == INVALID_HANDLE_VALUE) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Could not open server instance lock");
        }
        OVERLAPPED range{};
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(descriptor, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !LockFileEx(descriptor, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range)) {
            const DWORD error = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? ERROR_ACCESS_DENIED : GetLastError();
            CloseHandle(descriptor);
            throw std::system_error(static_cast<int>(error), std::system_category(), "Could not lock the board database for this server");
        }
    }
    ~InstanceLock() { CloseHandle(descriptor); }
#else
    explicit InstanceLock(const std::filesystem::path& path)
        : descriptor(open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)) {
        if (descriptor < 0) throw std::runtime_error("Could not open server instance lock: " + string(strerror(errno)));
        if (flock(descriptor, LOCK_EX | LOCK_NB) < 0) {
            const int error = errno;
            close(descriptor);
            throw std::runtime_error("Could not lock the board database for this server: " + string(strerror(error)));
        }
    }
    ~InstanceLock() { close(descriptor); }
#endif
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

private:
#ifdef _WIN32
    HANDLE descriptor;
#else
    int descriptor;
#endif
};

json serverStatus(const ServerConfig& config, string state) {

    size_t clients = 0;
    {
        lock_guard lock(clientSocketsMutex);
        clients = activeClients.size();
    }
    std::optional<size_t> count;
    {
        lock_guard lock(stateMutex);
        count = boardDatabase.savedBoardCount();
    }

    const auto sharing = config.shareEndpoint();
    const auto address = [](const ServerEndpoint& endpoint) {
        json value{{"host", endpoint.host}, {"port", endpoint.port}};
        if (endpoint.tls) value["tls"] = true;
        return value;
    };
    if (!count && state == "ready") state = "degraded";
    return {
        {"state", state},
#ifdef _WIN32
        {"pid", GetCurrentProcessId()},
#else
        {"pid", getpid()},
#endif
        {"board_listener", address(config.listener)},
        {"share_endpoint", sharing ? address(*sharing) : json(nullptr)},
        {"share_scope", config.advertisedEndpoint ? "configured" :
            (isLoopbackAddress(config.listener.host) ? "loopback" : "lan")},
        {"connected_clients", clients},
        {"saved_boards", count ? json(*count) : json(nullptr)},
        {"database_path", pathToUtf8(config.databasePath)},
        {"last_backup", readBackupStatus(config)},
        {"configured_admin_listener", config.adminListener ? address(*config.adminListener) : json(nullptr)},
        {"configured_discovery_name", config.discoveryName.empty() ? json(nullptr) : json(config.discoveryName)}
    };
}

void publishStatus(const ServerConfig& config, const string& state, string& previous) {
    if (config.statusPath.empty()) return;
    string contents = serverStatus(config, state).dump(2) + "\n";
    if (contents == previous) return;

    string error;
    if (writeAtomicFile(config.statusPath, contents, error)) {
        previous = std::move(contents);
    } else {
        logServerMessage("WARN", "Could not publish server status: " + error);
    }
}

void prepareDirectory(const std::filesystem::path& path) {
    if (!path.empty() && path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
}

int runServer(int argc, char* argv[]) {
    std::optional<SocketRuntime> network;
    ServerLaunch launch;
    try {
        network.emplace();
        launch = parseServerLaunch(argc, argv);
    } catch (const std::exception& error) {
        logServerMessage("ERROR", error.what());
        return 1;
    }
    if (launch.help) {
        std::cout << "Usage: OpenNoteServer [--config FILE] [--trusted-lan] [PORT [LISTEN_ADDRESS]]\n"
                     "       OpenNoteServer [--config FILE] --backup FILE\n"
                     "       OpenNoteServer [--config FILE] --add-user NAME\n";
        return 0;
    }

    const ServerConfig& config = launch.config;
#ifndef _WIN32
    umask(0077);
#endif
    if (!launch.backupDestination.empty()) {
        return runServerBackup(config, launch.backupDestination) ? 0 : 1;
    }

    std::optional<InstanceLock> instanceLock;
    try {
        prepareDirectory(config.databasePath);
        instanceLock.emplace(config.instanceLockPath());
        prepareDirectory(config.logPath);
        prepareDirectory(config.statusPath);
    } catch (const std::exception& error) {
        logServerMessage("ERROR", error.what());
        return 1;
    }
    if (!config.logPath.empty() && !openServerLog(config.logPath)) {
        logServerMessage("WARN", "Could not open the configured log file; writing to the console only");
    }

    logServerMessage("INFO", "Server starting port=" + to_string(config.listener.port));
    if (!boardDatabase.open(pathToUtf8(config.databasePath))) return 1;
    try {
        accessStore = std::make_unique<AccessStore>(boardDatabase.accessConnection());
        const bool protectedDatabase = accessStore->activated();
        if (protectedDatabase && !config.listener.tls && launch.addUser.empty()) {
            throw std::runtime_error("This database requires a TLS listener and authenticated sessions.");
        }
        if (!boardDatabase.initialize(!protectedDatabase)) return 1;
        if (!launch.addUser.empty()) {
            auto password = readOperatorPassword();
            accessStore->addAccount(launch.addUser, password);
            logServerMessage("INFO", "Account created.");
            return 0;
        }
        if (config.listener.tls) {
            serverTls = serverTlsContext(pathToUtf8(config.tlsCertificate), pathToUtf8(config.tlsPrivateKey));
            accessStore->activate(config.legacyOwner);
            serverAccess = std::make_unique<ServerAccess>(*accessStore, stateMutex, config.sessionSeconds);
        }
    } catch (const std::exception& error) {
        logServerMessage("ERROR", error.what());
        return 1;
    }
    logServerMessage("INFO", "Board database ready");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.listener.port);
    inet_pton(AF_INET, config.listener.host.c_str(), &address.sin_addr);
    string listenerError;
    auto listener = listenTcp(address, 10, listenerError);
    if (!listener) {
        logServerMessage("ERROR", string("Could not listen on ") + endpointAddress(config.listener) +
                         ": " + listenerError);
        return 1;
    }

#ifdef _WIN32
    if (!SetConsoleCtrlHandler(stopServer, TRUE)) {
        logServerMessage("ERROR", "Could not register the console shutdown handler.");
        return 1;
    }
#else
    signal(SIGINT, stopServer);
    signal(SIGTERM, stopServer);
    signal(SIGPIPE, SIG_IGN);
#endif

    AdminServer admin;
    if (config.adminListener) {
        string error;
        if (!admin.start(*config.adminListener, [&config] {
                return serverStatus(config, boardsHealthy ? "ready" : "degraded");
            }, error)) {
            logServerMessage("ERROR", "Could not open the local admin listener: " + error);
            return 1;
        }
        logServerMessage("INFO", "Admin dashboard at http://" + endpointAddress(*config.adminListener));
    }

    thread autoSaveThread;
    try {
        autoSaveThread = thread(autoSaveBoards, std::cref(config));
    } catch (const system_error& error) {
        logServerMessage("ERROR", string("Could not start the board auto-save thread: ") + error.what());
        return 1;
    }

    logServerMessage("INFO", "Server listening address=" + config.listener.host +
                     " port=" + to_string(config.listener.port));
    if (const auto sharing = config.shareEndpoint()) {
        logServerMessage("INFO", "Client connection address=" + endpointAddress(*sharing));
    }
    DiscoveryProcess advertisement;
    if (!config.discoveryName.empty()) {
        if (isLoopbackAddress(config.listener.host)) {
            logServerMessage("WARN", "LAN discovery requires a board listener on a local-network interface");
        } else if (!announceLan(advertisement, config.discoveryName, config.listener, config.advertisedEndpoint)) {
            logServerMessage("WARN", "LAN discovery could not start the local advertisement");
        }
    }

    int nextPeer = 1;
    while (!serverStopping) {
        if (advertisement.reap()) logServerMessage("WARN", "The OpenNote LAN advertisement stopped");
        const int available = waitSocket(listener.get(), POLLIN, 250);
        if (available == 0 || (available < 0 && socketInterrupted(socketError()))) continue;
        if (available < 0) {
            logServerMessage("ERROR", "The server listener stopped accepting connections");
            break;
        }

        sockaddr_in remoteAddress{};
        SocketLength length = sizeof(remoteAddress);
        Socket connection(accept(listener.get(), reinterpret_cast<sockaddr*>(&remoteAddress), &length));
        if (!connection) {
            const int error = socketError();
            if (socketInterrupted(error) || socketWouldBlock(error)) continue;
            logServerMessage("ERROR", "accept failed: " + socketErrorMessage(error));
            break;
        }
        if (!configureSocket(connection.get())) {
            logServerMessage("WARN", "Could not configure a client connection: " + socketErrorMessage(socketError()));
            continue;
        }

        char remoteHost[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &remoteAddress.sin_addr, remoteHost, sizeof(remoteHost));
        int client;
        {
            lock_guard<mutex> lock(clientSocketsMutex);
            if (activeClients.size() >= MAX_ACTIVE_CLIENTS) {
                logServerMessage("WARN", "event=connection_rejected reason=client_limit");
                continue;
            }
            do {
                client = nextPeer;
                nextPeer = nextPeer == numeric_limits<int>::max() ? 1 : nextPeer + 1;
            } while (activeClients.contains(client));
            activeClients.emplace(client, make_shared<ClientOutboundQueue>(std::move(connection), remoteHost));
        }
        logServerMessage("INFO", "clientSocket=" + to_string(client) + " event=connected address=" + remoteHost);

        {
            lock_guard<mutex> lock(clientThreadsMutex);
            activeClientThreads++;
        }
        try {
            thread(ChildThread, client).detach();
        } catch (const system_error& error) {
            logServerMessage("ERROR", string("Client thread creation failed: ") + error.what());
            cleanupClientSession(client, "thread_creation_failed");
            stopOutboundQueue(client);
            closeClientSocket(client);
            finishClientThread();
        }
    }

    advertisement.stop();
    admin.stop();
    listener.reset();
    logServerMessage("INFO", "Stopping board sessions");
    stopClientConnections();
    waitForClientThreads();
    stopAutoSave();
    autoSaveThread.join();
    const bool saved = saveActiveBoards("server_shutdown");
    string previous;
    publishStatus(config, saved ? "stopped" : "degraded", previous);
    logServerMessage("INFO", "Server shutting down");
    return serverStopping && saved ? 0 : 1;
}

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
    try {
        return runWithUtf8Arguments(argc, argv, runServer);
    } catch (const std::exception& error) {
        logServerMessage("ERROR", error.what());
        return 1;
    }
}
#else
int main(int argc, char* argv[]) { return runServer(argc, argv); }
#endif

// Returns the board assigned to a client while the state lock is held
BoardState* getBoardForSocketLocked(int clientSocket) {
    auto clientIt = clientBoardMap.find(clientSocket);
    if (clientIt == clientBoardMap.end()) {
        return nullptr;
    }
    
    auto boardIt = activeBoards.find(clientIt->second);
    if (boardIt == activeBoards.end()) {
        return nullptr;
    }
    
    return &(boardIt->second);
}

BoardRole permissionFor(int socket, uint32_t board) {
    if (!serverAccess) return BoardRole::Owner;
    const auto account = serverAccess->session(socket).account;
    return account ? accessStore->role(board, account.id) : BoardRole::None;
}

void handleAccessCommand(int socket, OpCode operation, const string& payload) {
    const auto name = opcodeName(static_cast<uint8_t>(operation));
    if (!serverAccess) return sendError(socket, 403, "This request requires authenticated mode.", name);
    try {
        const auto input = json::parse(payload);
        if (!input.is_object()) throw AccessError(400, "Expected an access request object.");
        lock_guard eventLock(eventDispatchMutex);
        lock_guard lock(stateMutex);
        const auto account = serverAccess->session(socket).account;
        if (!account) throw AccessError(401, "The session has expired.");

        json output;
        if (operation == OpCode::REDEEM_INVITE) {
            output = {{"boardID", accessStore->redeemInvite(account.id, input.at("code").get<string>())}};
        } else {
            const auto board = input.value("boardID", 0u);
            if (permissionFor(socket, board) != BoardRole::Owner) {
                throw AccessError(403, "Only a board owner can manage access.");
            }
            if (operation == OpCode::ISSUE_INVITE) {
                const auto seconds = input.value("lifetime", 86400u);
                const auto invite = accessStore->issueInvite(board, boardRole(input.at("role").get<string>()), seconds);
                output = {{"boardID", board}, {"inviteID", invite.id}, {"code", invite.code}, {"expires_at", invite.expires}};
            } else if (operation == OpCode::REVOKE_INVITE) {
                const auto id = input.at("inviteID").get<int64_t>();
                accessStore->revokeInvite(board, id);
                output = {{"boardID", board}, {"inviteID", id}, {"revoked", true}};
            } else {
                const auto target = accessStore->findAccount(input.at("name").get<string>());
                if (!target) throw AccessError(404, "Account unavailable.");
                const auto name = input.at("role").get<string>();
                const auto role = boardRole(name);
                if (role == BoardRole::None && name != "none") throw AccessError(400, "Unknown board role.");
                const auto previous = accessStore->role(board, target.id);
                accessStore->setMember(board, target.id, role);
                if (previous != role) {
                    const auto active = activeBoards.find(board);
                    if (active != activeBoards.end()) {
                        for (int peer : active->second.connectedClients) {
                            if (serverAccess->session(peer).account.id == target.id) stopOutboundQueue(peer);
                        }
                    }
                }
                output = {{"boardID", board}, {"name", target.name}, {"role", roleName(role)}};
            }
        }
        sendPacket(socket, static_cast<uint8_t>(operation), output.dump());
    } catch (const AccessError& error) {
        sendError(socket, error.status, error.what(), name);
    } catch (const json::exception&) {
        sendError(socket, 400, "Invalid access request.", name);
    }
}

// Sends a packet to selected clients, optionally including the sender
void broadcastToClients(const vector<int>& clients, int senderSocket, uint8_t msgType, const string& payloadStr, bool includeSender) {
    for (int clientSocket : clients) {
        if (!includeSender && clientSocket == senderSocket) {
            continue;
        }
        if (!sendPacket(clientSocket, msgType, payloadStr)) {
            logServerMessage("ERROR", "clientSocket=" + to_string(clientSocket) + " event=broadcast_failed");
        }
    }

}

// Applies one board command, returns errors to its sender, and broadcasts successful updates
void handleBoardCommand(int clientSocket, OpCode opcode, const string& payloadStr) {
    ServerBoardCommandResult result{false, 403, "Client is not synced to an active board.", string{}, string{}};
    vector<int> clients;
    uint32_t boardID = 0;

    {
        lock_guard<mutex> eventLock(eventDispatchMutex);
        {
            lock_guard<mutex> lock(stateMutex);
            BoardState* board = getBoardForSocketLocked(clientSocket);
            if (board) {
                boardID = board->boardID;
                if (permissionFor(clientSocket, boardID) < BoardRole::Editor) {
                    sendError(clientSocket, 403, "This board requires editor access.", opcodeName(static_cast<uint8_t>(opcode)));
                    return;
                }
                BoardState previousBoard = *board;
                result = ServerBoardCommandProcessor::process(*board, opcode, payloadStr, clientSocket);
                if (result.success) {
                    board->revision++;
                    json eventPayload = json::parse(result.updatePayload);
                    eventPayload["boardID"] = board->boardID;
                    eventPayload["revision"] = board->revision;
                    result.updatePayload = eventPayload.dump();

                    std::size_t mediaBytes = 0;
                    if (serverAccess) {
                        for (const auto& [id, card] : board->cards) mediaBytes += card.mediaURL.size();
                    }
                    const string snapshot = ServerBoardCommandProcessor::boardSnapshotToJSON(*board).dump();
                    if (mediaBytes > 9 * 1024 * 1024) {
                        *board = std::move(previousBoard);
                        result = {false, 413, "Board attachments exceed the 9 MiB encoded media limit.", string{}, string{}};
                    } else if (snapshot.size() > MAX_PACKET_PAYLOAD_BYTES ||
                        result.updatePayload.size() > MAX_PACKET_PAYLOAD_BYTES) {
                        *board = std::move(previousBoard);
                        result = {false, 413, "Board exceeds the 10 MiB snapshot limit.", string{}, string{}};
                    } else if (boardDatabase.saveBoard(*board)) {
                        clients = board->connectedClients;
                    } else {
                        *board = std::move(previousBoard);
                        result = {false, 500, "Could not save board changes.", string{}, string{}};
                    }
                }
            }
        }

        if (result.success) {
            logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" + to_string(boardID) +
                             " request=" + opcodeName(static_cast<uint8_t>(opcode)) + " outcome=success");
            broadcastToClients(clients, clientSocket, static_cast<uint8_t>(opcode), result.updatePayload, true);
        }
    }

    if (!result.success) {
        const json errorDetails = result.errorDetails.empty()
            ? json::object()
            : json::parse(result.errorDetails);
        sendError(clientSocket, result.errorCode, result.errorMessage,
                  opcodeName(static_cast<uint8_t>(opcode)), errorDetails);
        return;
    }
}

// Stores a temporary object selection and shares it with the other board clients
void handleObjectSelection(int clientSocket, const string& payloadStr) {
    const json request = json::parse(payloadStr, nullptr, false);
    if (request.is_discarded() || !request.is_object() ||
        !request.contains("objectType") || !request["objectType"].is_string() ||
        !request.contains("objectID") ||
        (!request["objectID"].is_number_integer() && !request["objectID"].is_number_unsigned()) ||
        !request.contains("selected") || !request["selected"].is_boolean() ||
        !request.contains("clientName") || !request["clientName"].is_string() ||
        !request.contains("selectionColor") || !request["selectionColor"].is_object()) {
        sendError(clientSocket, 400, "Invalid OBJECT_SELECTION payload.", "OBJECT_SELECTION");
        return;
    }

    const string objectType = request["objectType"].get<string>();
    if (objectType != "card" && objectType != "connector") {
        sendError(clientSocket, 400, "OBJECT_SELECTION objectType must be card or connector.", "OBJECT_SELECTION");
        return;
    }

    uint64_t objectIDValue = 0;
    try {
        objectIDValue = request["objectID"].get<uint64_t>();
    } catch (const exception&) {
        sendError(clientSocket, 400, "OBJECT_SELECTION objectID is invalid.", "OBJECT_SELECTION");
        return;
    }
    if (objectIDValue == 0 || objectIDValue > numeric_limits<uint32_t>::max()) {
        sendError(clientSocket, 400, "OBJECT_SELECTION objectID must be positive.", "OBJECT_SELECTION");
        return;
    }
    const uint32_t objectID = static_cast<uint32_t>(objectIDValue);
    const bool selected = request["selected"].get<bool>();
    const string clientName = request["clientName"].get<string>();
    if (clientName.empty() || clientName.size() > MAX_CLIENT_NAME_LENGTH) {
        sendError(clientSocket, 400, "Client name must contain between 1 and 32 bytes.", "OBJECT_SELECTION");
        return;
    }

    const json& colorJSON = request["selectionColor"];
    auto readColorChannel = [&](const char* field, uint8_t& channel) {
        if (!colorJSON.contains(field)) return false;
        if (colorJSON[field].is_number_unsigned()) {
            const uint64_t channelValue = colorJSON[field].get<uint64_t>();
            if (channelValue > 255) return false;
            channel = static_cast<uint8_t>(channelValue);
            return true;
        }
        if (!colorJSON[field].is_number_integer()) return false;
        const int64_t channelValue = colorJSON[field].get<int64_t>();
        if (channelValue < 0 || channelValue > 255) return false;
        channel = static_cast<uint8_t>(channelValue);
        return true;
    };
    Color selectionColor{};
    if (!readColorChannel("r", selectionColor.r) ||
        !readColorChannel("g", selectionColor.g) ||
        !readColorChannel("b", selectionColor.b) ||
        !readColorChannel("a", selectionColor.a)) {
        sendError(clientSocket, 400, "OBJECT_SELECTION has an invalid highlight color.", "OBJECT_SELECTION");
        return;
    }

    vector<int> clients;
    json event;
    uint32_t boardID = 0;
    int errorCode = 403;
    string errorMessage;
    {
        lock_guard<mutex> eventLock(eventDispatchMutex);
        {
            lock_guard<mutex> lock(stateMutex);
            BoardState* board = getBoardForSocketLocked(clientSocket);
            if (board == nullptr || permissionFor(clientSocket, board->boardID) < BoardRole::Viewer) {
                errorMessage = "This selection requires access to the active board.";
            } else {
                boardID = board->boardID;
                const bool objectExists = objectType == "card"
                    ? board->cards.find(objectID) != board->cards.end()
                    : board->connectors.find(objectID) != board->connectors.end();
                if (selected && !objectExists) {
                    errorCode = 404;
                    errorMessage = "Selected object does not exist on this board.";
                } else {
                    event = {
                        {"objectType", objectType},
                        {"objectID", objectID},
                        {"selected", selected},
                        {"clientName", serverAccess ? serverAccess->session(clientSocket).account.name : clientName},
                        {"selectionColor", selectionColor},
                        {"clientSocket", clientSocket},
                        {"boardID", boardID}
                    };

                    if (selected) {
                        vector<json>& clientSelections = activeSelections[clientSocket];
                        auto existingSelection = find_if(clientSelections.begin(), clientSelections.end(),
                            [&](const json& current) {
                                return current.value("objectType", string{}) == objectType &&
                                       current.value("objectID", 0u) == objectID;
                            });
                        if (existingSelection == clientSelections.end()) {
                            clientSelections.push_back(event);
                        } else {
                            *existingSelection = event;
                        }
                    } else {
                        auto clientSelectionIt = activeSelections.find(clientSocket);
                        if (clientSelectionIt != activeSelections.end()) {
                            vector<json>& clientSelections = clientSelectionIt->second;
                            clientSelections.erase(
                                remove_if(clientSelections.begin(), clientSelections.end(),
                                    [&](const json& current) {
                                        return current.value("objectType", string{}) == objectType &&
                                               current.value("objectID", 0u) == objectID;
                                    }),
                                clientSelections.end());
                            if (clientSelections.empty()) activeSelections.erase(clientSelectionIt);
                        }
                    }
                    clients = board->connectedClients;
                }
            }
        }

        if (errorMessage.empty()) {
            broadcastToClients(clients, clientSocket,
                               static_cast<uint8_t>(OpCode::OBJECT_SELECTION), event.dump(), false);
            logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" + to_string(boardID) +
                             " request=OBJECT_SELECTION objectType=" + objectType +
                             " objectID=" + to_string(objectID) +
                             " selected=" + (selected ? "true" : "false"));
        }
    }

    if (!errorMessage.empty()) {
        sendError(clientSocket, errorCode, errorMessage, "OBJECT_SELECTION");
    }
}

// Removes a client from its board and notifies the other clients
void cleanupClientSession(int clientSocket, const string& disconnectReason) {
    lock_guard<mutex> eventLock(eventDispatchMutex);
    vector<int> clients;
    uint32_t boardID = 0;
    bool notifyOtherClients = true;

    {
        lock_guard<mutex> lock(stateMutex);

        activeSelections.erase(clientSocket);

        auto boardIt = clientBoardMap.find(clientSocket);
        if (boardIt != clientBoardMap.end()) {
            boardID = boardIt->second;

            auto activeBoardIt = activeBoards.find(boardID);
            if (activeBoardIt != activeBoards.end()) {
                BoardState& board = activeBoardIt->second;

                auto& connectedClients = board.connectedClients;
                connectedClients.erase(remove(connectedClients.begin(), connectedClients.end(), clientSocket), connectedClients.end());
                clients = connectedClients;
                if (connectedClients.empty()) {
                    if (boardDatabase.saveBoard(board, false)) {
                        logServerMessage("INFO", "boardID=" + to_string(boardID) + " event=board_saved reason=last_client_disconnected");
                    } else {
                        logServerMessage("ERROR", "boardID=" + to_string(boardID) + " event=last_client_save_failed");
                    }
                }

            }

            clientBoardMap.erase(boardIt);
        }
    }

    {
        lock_guard<mutex> lock(clientSocketsMutex);
        notifyOtherClients = !serverShuttingDown;
    }

    logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " event=disconnected reason=" +
                     disconnectReason + " boardID=" + to_string(boardID));

    if (boardID != 0 && notifyOtherClients) {
        nlohmann::json leavePayload = {
            {"clientSocket", clientSocket},
            {"boardID", boardID}
        };
        broadcastToClients(clients, -1, static_cast<uint8_t>(OpCode::CLIENT_DISCONNECTED), leavePayload.dump(), false);
    }
}

// Shuts down active client sockets so their threads can finish
void stopClientConnections() {
    lock_guard<mutex> lock(clientSocketsMutex);
    serverShuttingDown = true;
    for (const auto& [peer, client] : activeClients) {
        const int error = client->transport.interrupt();
        if (error && !socketNotConnected(error)) {
            logServerMessage("WARN", "clientSocket=" + to_string(peer) +
                             " shutdown failed: " + socketErrorMessage(error));
        }
    }
}

// Waits until all client threads have cleaned up their sessions
void waitForClientThreads() {
    unique_lock<mutex> lock(clientThreadsMutex);
    clientThreadsFinished.wait(lock, [] { return activeClientThreads == 0; });
}

// Marks one client thread as finished and wakes the server when none remain
void finishClientThread() {
    lock_guard<mutex> lock(clientThreadsMutex);
    if (activeClientThreads > 0) {
        activeClientThreads--;
    }
    if (activeClientThreads == 0) {
        clientThreadsFinished.notify_all();
    }
}

// Saves loaded boards without changing their edit dates.
bool saveActiveBoards(const string& saveReason) {
    bool saved = true;
    lock_guard<mutex> lock(stateMutex);
    for (auto& [boardID, board] : activeBoards) {
        if (boardDatabase.saveBoard(board, false)) {
            logServerMessage("INFO", "boardID=" + to_string(boardID) + " event=board_saved reason=" + saveReason);
        } else {
            logServerMessage("ERROR", "boardID=" + to_string(boardID) + " event=board_save_failed reason=" + saveReason);
            saved = false;
        }
    }
    return saved;
}

void autoSaveBoards(const ServerConfig& config) {
    using Clock = chrono::steady_clock;
    const auto interval = chrono::seconds(AUTO_SAVE_INTERVAL_SECONDS);
    auto nextSave = Clock::now() + interval;
    string previous;
    unique_lock<mutex> lock(autoSaveMutex);
    while (!autoSaveStopping) {
        lock.unlock();
        if (Clock::now() >= nextSave) {
            boardsHealthy = saveActiveBoards("periodic_autosave");
            nextSave = Clock::now() + interval;
        }
        try {
            publishStatus(config, boardsHealthy ? "ready" : "degraded", previous);
        } catch (const std::exception& error) {
            logServerMessage("WARN", string("Could not assemble server status: ") + error.what());
        }
        const auto nextWake = config.statusPath.empty() ? nextSave : std::min(nextSave, Clock::now() + chrono::seconds(1));
        lock.lock();
        autoSaveCondition.wait_until(lock, nextWake, [] { return autoSaveStopping; });
    }
}

// Wakes the auto-save thread so it can stop before the server exits
void stopAutoSave() {
    {
        lock_guard<mutex> lock(autoSaveMutex);
        autoSaveStopping = true;
    }
    autoSaveCondition.notify_all();
}

// Joins a client to a board and sends the current board snapshot
bool handleSyncBoard(int clientSocket, const string& payloadStr) {
    try {
        auto jsonParsed = json::parse(payloadStr);
        if (!jsonParsed.is_object()) {
            sendError(clientSocket, 400, "SYNC_BOARD payload must be a JSON object.", "SYNC_BOARD");
            return false;
        }
        uint32_t boardID = jsonParsed.value("boardID", 0);

        if (boardID == 0) {
            sendError(clientSocket, 400, "Invalid board ID.", "SYNC_BOARD");
            return false;
        }

        lock_guard<mutex> eventLock(eventDispatchMutex);
        vector<int> previousClients;
        vector<int> currentClients;
        vector<json> currentSelections;
        uint32_t previousBoardID = 0;
        bool switchedBoards = false;

        {
            lock_guard<mutex> lock(stateMutex);
            const auto role = permissionFor(clientSocket, boardID);
            if (role == BoardRole::None) {
                sendError(clientSocket, 403, "This board is unavailable to your account.", "SYNC_BOARD");
                return false;
            }

            auto activeBoard = activeBoards.find(boardID);
            if (activeBoard == activeBoards.end()) {
                BoardState loadedBoard;
                bool boardFound = false;
                if (!boardDatabase.loadBoard(boardID, loadedBoard, boardFound)) {
                    sendError(clientSocket, 500, "Could not load board from the database.", "SYNC_BOARD");
                    return false;
                }
                if (!boardFound) {
                    sendError(clientSocket, 404, "Board does not exist.", "SYNC_BOARD");
                    return false;
                }
                const string loadedSnapshot = ServerBoardCommandProcessor::boardSnapshotToJSON(loadedBoard).dump();
                if (loadedSnapshot.size() > MAX_PACKET_PAYLOAD_BYTES) {
                    sendError(clientSocket, 413, "Board exceeds the 10 MiB snapshot limit.", "SYNC_BOARD");
                    return false;
                }
                activeBoard = activeBoards.emplace(boardID, loadedBoard).first;
            }

            auto snapshotData = ServerBoardCommandProcessor::boardSnapshotToJSON(activeBoard->second);
            if (serverAccess) snapshotData["role"] = roleName(role);
            const string snapshot = snapshotData.dump();
            if (snapshot.size() > MAX_PACKET_PAYLOAD_BYTES) {
                sendError(clientSocket, 413, "Board exceeds the 10 MiB snapshot limit.", "SYNC_BOARD");
                return false;
            }
            if (!sendPacket(clientSocket, static_cast<uint8_t>(OpCode::SYNC_BOARD), snapshot)) {
                sendError(clientSocket, 500, "Failed to send board snapshot.", "SYNC_BOARD");
                return false;
            }

            const auto previousBoard = clientBoardMap.find(clientSocket);
            if (previousBoard != clientBoardMap.end() && previousBoard->second != boardID) {
                previousBoardID = previousBoard->second;
                auto previous = activeBoards.find(previousBoardID);
                if (previous != activeBoards.end()) {
                    auto& connectedClients = previous->second.connectedClients;
                    connectedClients.erase(remove(connectedClients.begin(), connectedClients.end(), clientSocket), connectedClients.end());
                    previousClients = connectedClients;
                    switchedBoards = true;
                    activeSelections.erase(clientSocket);
                    if (connectedClients.empty()) {
                        if (boardDatabase.saveBoard(previous->second, false)) {
                            logServerMessage("INFO", "boardID=" + to_string(previousBoardID) +
                                             " event=board_saved reason=last_client_left_board");
                        } else {
                            logServerMessage("ERROR", "boardID=" + to_string(previousBoardID) +
                                             " event=last_client_save_failed");
                        }
                    }
                }
            }

            clientBoardMap[clientSocket] = boardID;

            auto& connectedClients = activeBoard->second.connectedClients;
            if (std::find(connectedClients.begin(), connectedClients.end(), clientSocket) == connectedClients.end()) {
                connectedClients.push_back(clientSocket);
                currentClients = connectedClients;
            }

            for (int connectedClient : connectedClients) {
                if (connectedClient == clientSocket) continue;
                auto selectionIt = activeSelections.find(connectedClient);
                if (selectionIt == activeSelections.end()) continue;
                for (const json& selection : selectionIt->second) {
                    if (selection.value("boardID", 0u) == boardID) {
                        currentSelections.push_back(selection);
                    }
                }
            }
        }

        if (switchedBoards) {
            nlohmann::json leavePayload = {
                {"clientSocket", clientSocket},
                {"boardID", previousBoardID}
            };
            broadcastToClients(previousClients, -1, static_cast<uint8_t>(OpCode::CLIENT_DISCONNECTED), leavePayload.dump(), false);
        }

        for (const json& selection : currentSelections) {
            if (!sendPacket(clientSocket, static_cast<uint8_t>(OpCode::OBJECT_SELECTION), selection.dump())) {
                logServerMessage("ERROR", "clientSocket=" + to_string(clientSocket) +
                                 " boardID=" + to_string(boardID) + " event=selection_sync_failed");
                break;
            }
        }

        if (!currentClients.empty()) {
            nlohmann::json joinPayload = {{"childSocket", clientSocket}, {"boardID", boardID}};
            broadcastToClients(currentClients, clientSocket, static_cast<uint8_t>(OpCode::CLIENT_CONNECTED), joinPayload.dump(), false);
        }

        logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" + to_string(boardID) +
                         " request=SYNC_BOARD outcome=success");

    } catch (const exception&) {
        sendError(clientSocket, 400, "Malformed JSON in SYNC_BOARD.", "SYNC_BOARD");
        return false;
    }
    return true;
}

// Saves the board assigned to the requesting client and confirms the saved name
bool handleSaveBoard(int clientSocket, const string& payloadStr) {
    try {
        const json request = json::parse(payloadStr);
        if (!request.is_object()) {
            sendError(clientSocket, 400, "SAVE_BOARD payload must be a JSON object.", "SAVE_BOARD");
            return false;
        }

        const bool isSaveAs = request.contains("boardName");
        const string requestType = isSaveAs ? "SAVE_BOARD_AS" : "SAVE_BOARD";
        string requestedBoardName;
        if (isSaveAs) {
            if (!request["boardName"].is_string()) {
                sendError(clientSocket, 400, "Board name must be text.", requestType);
                return false;
            }
            requestedBoardName = request["boardName"].get<string>();
            if (requestedBoardName.size() > MAX_BOARD_NAME_LENGTH ||
                requestedBoardName.find_first_not_of(" \t\r\n") == string::npos) {
                sendError(clientSocket, 400, "Board name must contain between 1 and 64 characters.", requestType);
                return false;
            }
        }

        json response;
        bool clientHasBoard = false;
        bool boardSaved = false;
        bool boardNameAlreadyExists = false;
        bool boardNameLookupFailed = false;
        bool boardTooLarge = false;
        vector<int> clients;
        uint32_t boardID = 0;
        {
            lock_guard<mutex> eventLock(eventDispatchMutex);
            {
                lock_guard<mutex> lock(stateMutex);
                BoardState* board = getBoardForSocketLocked(clientSocket);
                if (board != nullptr) {
                    const auto required = isSaveAs ? BoardRole::Owner : BoardRole::Editor;
                    if (permissionFor(clientSocket, board->boardID) < required) {
                        sendError(clientSocket, 403, "You do not have permission to save or rename this board.", requestType);
                        return false;
                    }
                    clientHasBoard = true;
                    boardID = board->boardID;
                    if (isSaveAs && !serverAccess) {
                        BoardList boardList;
                        if (boardDatabase.listBoards(boardList)) {
                            auto existingBoard = boardList.find(requestedBoardName);
                            boardNameAlreadyExists = existingBoard != boardList.end() &&
                                                     existingBoard->second.boardID != boardID;
                        } else {
                            boardNameLookupFailed = true;
                        }
                    }

                    if (!boardNameAlreadyExists && !boardNameLookupFailed) {
                        const string previousBoardName = board->boardName;
                        const uint64_t previousRevision = board->revision;
                        if (isSaveAs) {
                            board->boardName = requestedBoardName;
                            board->revision++;
                        }

                        const string snapshot = ServerBoardCommandProcessor::boardSnapshotToJSON(*board).dump();
                        if (snapshot.size() > MAX_PACKET_PAYLOAD_BYTES) {
                            boardTooLarge = true;
                        } else {
                            boardSaved = boardDatabase.saveBoard(*board, false);
                        }
                        if (!boardSaved) {
                            board->boardName = previousBoardName;
                            board->revision = previousRevision;
                        }
                    }
                    if (boardSaved) {
                        response = {{"boardID", board->boardID}, {"boardName", board->boardName}};
                        if (isSaveAs) {
                            response["revision"] = board->revision;
                            clients = board->connectedClients;
                        }
                    }
                }
            }

            if (boardSaved && isSaveAs) {
                json boardUpdate = response;
                boardUpdate["notification"] = true;
                broadcastToClients(clients, clientSocket, static_cast<uint8_t>(OpCode::BOARD_SAVED),
                                   boardUpdate.dump(), false);
            }
            if (boardSaved && !sendPacket(clientSocket, static_cast<uint8_t>(OpCode::BOARD_SAVED), response.dump())) {
                logServerMessage("ERROR", "clientSocket=" + to_string(clientSocket) +
                                 " request=" + requestType + " outcome=confirmation_failed");
                return false;
            }
            if (boardSaved) {
                logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" +
                                 to_string(boardID) + " request=" + requestType + " outcome=success");
            }
        }

        if (!clientHasBoard) {
            sendError(clientSocket, 403, "Client is not synced to an active board.", requestType);
            return false;
        }
        if (boardNameAlreadyExists) {
            sendError(clientSocket, 409, "A board with this name already exists.", requestType);
            return false;
        }
        if (boardNameLookupFailed) {
            sendError(clientSocket, 500, "Could not check the board name.", requestType);
            return false;
        }
        if (boardTooLarge) {
            sendError(clientSocket, 413, "Board exceeds the 10 MiB snapshot limit.", requestType);
            return false;
        }
        if (!boardSaved) {
            sendError(clientSocket, 500, "Could not save board.", requestType);
            return false;
        }
        return true;
    } catch (const exception&) {
        sendError(clientSocket, 400, "Malformed JSON in SAVE_BOARD.", "SAVE_BOARD");
        return false;
    }
}

// Sends the saved and active board names, IDs, and dates to one client
bool handleListBoards(int clientSocket, const string& payloadStr) {
    try {
        const json request = json::parse(payloadStr);
        if (!request.is_object()) {
            sendError(clientSocket, 400, "LIST_BOARDS payload must be a JSON object.", "LIST_BOARDS");
            return false;
        }

        BoardList boardList;
        bool boardListLoaded = false;
        {
            lock_guard<mutex> lock(stateMutex);
            boardListLoaded = boardDatabase.listBoards(boardList);
            if (boardListLoaded) {
                for (const auto& entry : activeBoards) {
                    const BoardState& board = entry.second;
                    if (board.boardName.empty()) continue;

                    BoardInfo boardInfo;
                    const auto matches = boardList.equal_range(board.boardName);
                    const auto savedBoard = std::find_if(matches.first, matches.second, [&](const auto& entry) {
                        return entry.second.boardID == board.boardID;
                    });
                    if (savedBoard != matches.second) {
                        boardInfo = savedBoard->second;
                        boardList.erase(savedBoard);
                    }
                    boardInfo.boardID = board.boardID;
                    if (!board.createdAt.empty()) {
                        boardInfo.createdAt = board.createdAt;
                    }
                    if (!board.lastEditedAt.empty()) {
                        boardInfo.lastEditedAt = board.lastEditedAt;
                    }
                    boardInfo.theme = board.theme;
                    boardList.emplace(board.boardName, boardInfo);
                }
                if (serverAccess) {
                    for (auto entry = boardList.begin(); entry != boardList.end();) {
                        entry->second.role = permissionFor(clientSocket, entry->second.boardID);
                        if (entry->second.role == BoardRole::None) entry = boardList.erase(entry);
                        else ++entry;
                    }
                }
            }
        }

        if (!boardListLoaded) {
            sendError(clientSocket, 500, "Could not list boards.", "LIST_BOARDS");
            return false;
        }
        json boardItems = json::array();
        for (const auto& entry : boardList) {
            json item{
                {"boardName", entry.first},
                {"boardID", entry.second.boardID},
                {"createdAt", entry.second.createdAt},
                {"lastEditedAt", entry.second.lastEditedAt},
                {"theme", entry.second.theme}
            };
            if (serverAccess) item["role"] = roleName(entry.second.role);
            boardItems.push_back(std::move(item));
        }
        const string response = json{{"boards", boardItems}}.dump();
        if (response.size() > MAX_PACKET_PAYLOAD_BYTES) {
            sendError(clientSocket, 413, "Board list exceeds the 10 MiB packet limit.", "LIST_BOARDS");
            return false;
        }
        if (!sendPacket(clientSocket, static_cast<uint8_t>(OpCode::BOARD_LIST), response)) {
            logServerMessage("ERROR", "clientSocket=" + to_string(clientSocket) + " request=LIST_BOARDS response=send_failed");
            return false;
        }
        logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " request=LIST_BOARDS outcome=success");
        return true;
    } catch (const exception&) {
        sendError(clientSocket, 400, "Malformed JSON in LIST_BOARDS.", "LIST_BOARDS");
        return false;
    }
}

// Creates a new board with a server-assigned ID and joins the requesting client
bool handleCreateBoard(int clientSocket, const string& payloadStr) {
    try {
        const json request = json::parse(payloadStr);
        if (!request.is_object()) {
            sendError(clientSocket, 400, "CREATE_BOARD payload must be a JSON object.", "CREATE_BOARD");
            return false;
        }

        BoardState newBoard;
        bool boardCreated = false;
        {
            lock_guard<mutex> lock(stateMutex);
            int64_t owner = 0;
            if (serverAccess) {
                owner = serverAccess->session(clientSocket).account.id;
                if (!owner || !accessStore->mayCreateBoard(owner)) {
                    sendError(clientSocket, 403, "This account cannot create another board.", "CREATE_BOARD");
                    return false;
                }
                newBoard.boardName = "Untitled board";
            }
            boardCreated = boardDatabase.getNextBoardID(newBoard.boardID);
            if (boardCreated) {
                boardCreated = boardDatabase.saveBoard(newBoard, false, owner);
            }
        }

        if (!boardCreated) {
            sendError(clientSocket, 500, "Could not create board.", "CREATE_BOARD");
            return false;
        }

        logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" +
                         to_string(newBoard.boardID) + " request=CREATE_BOARD outcome=success");
        return handleSyncBoard(clientSocket, json{{"boardID", newBoard.boardID}}.dump());
    } catch (const exception&) {
        sendError(clientSocket, 400, "Malformed JSON in CREATE_BOARD.", "CREATE_BOARD");
        return false;
    }
}

// Deletes a saved board when no clients are connected to it
bool handleDeleteBoard(int clientSocket, const string& payloadStr) {
    try {
        const json request = json::parse(payloadStr);
        if (!request.is_object()) {
            sendError(clientSocket, 400, "DELETE_BOARD payload must be a JSON object.", "DELETE_BOARD");
            return false;
        }

        const uint32_t boardID = request.value("boardID", 0u);
        if (boardID == 0) {
            sendError(clientSocket, 400, "Invalid board ID.", "DELETE_BOARD");
            return false;
        }

        bool boardExists = false;
        bool boardHasClients = false;
        bool boardListLoaded = false;
        bool boardDeleted = false;
        {
            lock_guard<mutex> lock(stateMutex);
            if (permissionFor(clientSocket, boardID) != BoardRole::Owner) {
                sendError(clientSocket, 403, "Only a board owner may delete it.", "DELETE_BOARD");
                return false;
            }
            auto activeBoard = activeBoards.find(boardID);
            boardHasClients = activeBoard != activeBoards.end() && !activeBoard->second.connectedClients.empty();

            if (!boardHasClients) {
                BoardList boardList;
                boardListLoaded = boardDatabase.listBoards(boardList);
                if (boardListLoaded) {
                    for (const auto& entry : boardList) {
                        if (entry.second.boardID == boardID) {
                            boardExists = true;
                            break;
                        }
                    }
                    if (boardExists) {
                        boardDeleted = boardDatabase.deleteBoard(boardID);
                        if (boardDeleted) {
                            activeBoards.erase(boardID);
                        }
                    }
                }
            }
        }

        if (boardHasClients) {
            sendError(clientSocket, 409, "Cannot delete a board while clients are connected.", "DELETE_BOARD");
            return false;
        }
        if (!boardListLoaded) {
            sendError(clientSocket, 500, "Could not check the board list.", "DELETE_BOARD");
            return false;
        }
        if (!boardExists) {
            sendError(clientSocket, 404, "Board does not exist.", "DELETE_BOARD");
            return false;
        }
        if (!boardDeleted) {
            sendError(clientSocket, 500, "Could not delete board.", "DELETE_BOARD");
            return false;
        }

        logServerMessage("INFO", "clientSocket=" + to_string(clientSocket) + " boardID=" +
                         to_string(boardID) + " request=DELETE_BOARD outcome=success");
        return handleListBoards(clientSocket, json::object().dump());
    } catch (const exception&) {
        sendError(clientSocket, 400, "Malformed JSON in DELETE_BOARD.", "DELETE_BOARD");
        return false;
    }
}
