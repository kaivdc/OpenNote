#include "ClientConnection.h"
#include "ClientRenderer.h"
#ifdef _WIN32
#include "WindowsArguments.h"
#include <shellapi.h>
#endif

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <thread>
#include <tuple>
#include <utility>

using namespace std;
using json = nlohmann::json;

using DraftKey = std::tuple<std::string, std::uint16_t, bool, std::string, std::uint32_t, std::string>;
using DraftsByBoard = std::map<DraftKey, BoardInspector::TextDrafts>;

DraftKey draftKey(const ServerEndpoint& endpoint, const std::string& account, const BoardState& board) {
    return {endpoint.host, endpoint.port, endpoint.tls, account, board.boardID, board.createdAt};
}

void retainDrafts(DraftsByBoard& drafts, ClientRenderer& renderer, const ServerEndpoint& endpoint,
                  const std::string& account, const BoardState& board) {
    auto active = renderer.releaseDrafts(board);
    if (!active.empty() && board.boardID != 0) drafts[draftKey(endpoint, account, board)] = std::move(active);
}

// Identifies packet types that carry a board revision
bool isBoardMutationPacket(uint8_t opcode) {
    switch (static_cast<OpCode>(opcode)) {
        case OpCode::MOVE_CARD:
        case OpCode::EDIT_CARD_CONTENT:
        case OpCode::CREATE_CARD:
        case OpCode::DELETE_CARD:
        case OpCode::CREATE_CONNECTOR:
        case OpCode::EDIT_CONNECTOR:
        case OpCode::DELETE_CONNECTOR:
        case OpCode::EDIT_BOARD_THEME:
        case OpCode::DELETE_OBJECTS:
        case OpCode::BRING_CARD_TO_FRONT:
            return true;
        default:
            return false;
    }
}

// Reads a card from a full card packet
Card cardFromJSON(const json& cardJSON) {
    Card card{};
    card.cardID = cardJSON.at("cardID").get<uint32_t>();
    card.x = cardJSON.at("x").get<float>();
    card.y = cardJSON.at("y").get<float>();
    card.width = cardJSON.at("width").get<float>();
    card.height = cardJSON.at("height").get<float>();
    card.zIndex = cardJSON.at("zIndex").get<uint32_t>();
    card.text = cardJSON.at("text").get<string>();
    card.textRevision = cardJSON.value("textRevision", uint64_t{0});
    card.mediaURL = cardJSON.value("mediaURL", string{});
    card.color = cardJSON.at("color").get<Color>();
    return card;
}

// Reads a connector from a full connector packet
Connector connectorFromJSON(const json& connectorJSON) {
    Connector connector{};
    connector.connectorID = connectorJSON.at("connectorID").get<uint32_t>();
    connector.sourceCardID = connectorJSON.at("sourceCardID").get<uint32_t>();
    connector.targetCardID = connectorJSON.at("targetCardID").get<uint32_t>();
    connector.thickness = connectorJSON.at("thickness").get<float>();
    connector.color = connectorJSON.at("color").get<Color>();
    return connector;
}

// Replaces the local board with a server snapshot
bool replaceBoardFromSnapshot(BoardState& board, const json& snapshot) {
    if (!snapshot.is_object() || !snapshot.contains("cards") || !snapshot["cards"].is_array() ||
        !snapshot.contains("connectors") || !snapshot["connectors"].is_array()) {
        return false;
    }

    BoardState updatedBoard;
    updatedBoard.boardID = snapshot.at("boardID").get<uint32_t>();
    updatedBoard.revision = snapshot.value("revision", uint64_t{0});
    updatedBoard.role = boardRole(snapshot.value("role", std::string("owner")));
    updatedBoard.boardName = snapshot.value("boardName", string{});
    updatedBoard.createdAt = snapshot.value("createdAt", string{});
    updatedBoard.lastEditedAt = snapshot.value("lastEditedAt", string{});
    updatedBoard.user_settings = board.user_settings;
    updatedBoard.theme = snapshot.at("theme").get<BoardTheme>();

    for (const json& cardJSON : snapshot.at("cards")) {
        Card card = cardFromJSON(cardJSON);
        updatedBoard.cards[card.cardID] = card;
    }
    for (const json& connectorJSON : snapshot.at("connectors")) {
        Connector connector = connectorFromJSON(connectorJSON);
        updatedBoard.connectors[connector.connectorID] = connector;
    }

    updatedBoard.updateCountersAfterSync();
    if (snapshot.contains("nextCardID")) {
        updatedBoard.nextCardID = snapshot.at("nextCardID").get<uint32_t>();
    }
    if (snapshot.contains("nextConnectorID")) {
        updatedBoard.nextConnectorID = snapshot.at("nextConnectorID").get<uint32_t>();
    }

    board = std::move(updatedBoard);
    return true;
}

BoardList parseBoardList(const std::string& body) {
    const json payload = json::parse(body);
    const auto& boards = payload.at("boards");
    if (!boards.is_array()) throw std::runtime_error("Invalid OpenNote board list.");

    BoardList result;
    for (const auto& item : boards) {
        const auto name = item.at("boardName").get<std::string>();
        BoardInfo info;
        info.boardID = item.at("boardID").get<std::uint32_t>();
        if (name.empty() || info.boardID == 0) throw std::runtime_error("Invalid OpenNote board entry.");
        info.createdAt = item.value("createdAt", std::string{});
        info.lastEditedAt = item.value("lastEditedAt", std::string{});
        if (item.contains("theme")) info.theme = item.at("theme").get<BoardTheme>();
        info.role = boardRole(item.value("role", std::string("owner")));
        result.emplace(name, std::move(info));
    }
    return result;
}

// Applies a board snapshot and server status packets to the local board
void applyReceivedPacket(BoardState& board, LocalBoardCommandHandler& commandHandler,
                         ClientRenderer& renderer, const ReceivedPacket& packet,
                         const ServerEndpoint& endpoint, const std::string& account, DraftsByBoard& drafts) {
    try {
        const bool hasBoardRevision = isBoardMutationPacket(packet.opcode) ||
            packet.opcode == static_cast<uint8_t>(OpCode::BOARD_SAVED);
        uint64_t receivedRevision = 0;
        bool shouldApplyRevision = false;
        if (hasBoardRevision) {
            const json event = json::parse(packet.payload);
            if (!event.is_object()) {
                cerr << "[ERROR] : Board update was not a JSON object.\n";
                return;
            }
            if (isBoardMutationPacket(packet.opcode) && !event.contains("boardID")) {
                cerr << "[WARN] : Board update did not include a board ID. Requesting a fresh board snapshot.\n";
                commandHandler.handle(JoinBoardCommand{board.boardID});
                return;
            }
            if (event.contains("boardID") && event.at("boardID").get<uint32_t>() != board.boardID) {
                return;
            }
            if (isBoardMutationPacket(packet.opcode) && !event.contains("revision")) {
                cerr << "[WARN] : Board update did not include a revision. Requesting a fresh board snapshot.\n";
                commandHandler.handle(JoinBoardCommand{board.boardID});
                return;
            }
            if (event.contains("revision")) {
                receivedRevision = event.at("revision").get<uint64_t>();
                if (receivedRevision <= board.revision) return;
                if (receivedRevision != board.revision + 1) {
                    cerr << "[WARN] : Board update revision was missed. Requesting a fresh board snapshot.\n";
                    commandHandler.handle(JoinBoardCommand{board.boardID});
                    return;
                }
                shouldApplyRevision = true;
            }
        }

        switch (packet.opcode) {
            case static_cast<uint8_t>(OpCode::SYNC_BOARD): {
                json snapshot = json::parse(packet.payload);
                BoardState synced;
                synced.user_settings = board.user_settings;
                if (replaceBoardFromSnapshot(synced, snapshot)) {
                    const bool changedBoard = draftKey(endpoint, account, board) != draftKey(endpoint, account, synced);
                    if (changedBoard) retainDrafts(drafts, renderer, endpoint, account, board);
                    board = std::move(synced);
                    if (changedBoard) {
                        auto saved = drafts.extract(draftKey(endpoint, account, board));
                        if (!saved.empty()) renderer.restoreDrafts(board, std::move(saved.mapped()));
                    }
                    commandHandler.setBoardReady(true);
                    renderer.clearSelection();
                    renderer.clearRemoteSelections();
                    renderer.setBoardSelectionVisible(false);
                    cout << "[CLIENT] : Board snapshot loaded for Board ID " << board.boardID << "\n";
                } else {
                    cerr << "[ERROR] : Invalid board snapshot.\n";
                }
                break;
            }
            case static_cast<uint8_t>(OpCode::BOARD_SAVED): {
                json payload = json::parse(packet.payload);
                board.boardName = payload.value("boardName", board.boardName);
                if (!payload.value("notification", false)) {
                    renderer.confirmBoardSave(board.boardName);
                }
                cout << "[CLIENT] : Board saved as " << board.boardName << ".\n";
                break;
            }
            case static_cast<uint8_t>(OpCode::BOARD_LIST):
                renderer.setAvailableBoards(parseBoardList(packet.payload));
                break;
            case static_cast<uint8_t>(OpCode::ISSUE_INVITE): {
                const auto reply = json::parse(packet.payload);
                renderer.showInvite(reply.at("boardID").get<uint32_t>(), reply.at("inviteID").get<int64_t>(),
                                    reply.at("code").get<string>());
                break;
            }
            case static_cast<uint8_t>(OpCode::REVOKE_INVITE): {
                const auto reply = json::parse(packet.payload);
                renderer.confirmInviteRevoked(reply.at("boardID").get<uint32_t>(), reply.at("inviteID").get<int64_t>());
                break;
            }
            case static_cast<uint8_t>(OpCode::REDEEM_INVITE): {
                const auto reply = json::parse(packet.payload);
                commandHandler.handle(JoinBoardCommand{reply.at("boardID").get<uint32_t>()});
                break;
            }
            case static_cast<uint8_t>(OpCode::SET_BOARD_MEMBER):
                break;
            case static_cast<uint8_t>(OpCode::CREATE_CARD): {
                Card card = cardFromJSON(json::parse(packet.payload));
                board.cards[card.cardID] = card;
                break;
            }
            case static_cast<uint8_t>(OpCode::CREATE_CONNECTOR): {
                Connector connector = connectorFromJSON(json::parse(packet.payload));
                board.connectors[connector.connectorID] = connector;
                break;
            }
            case static_cast<uint8_t>(OpCode::CLIENT_CONNECTED):  {
                if (json::parse(packet.payload).value("boardID", 0u) != board.boardID) break;
                cout << "[CLIENT] : Another client connected to the board.\n";
                break;
            }
            case static_cast<uint8_t>(OpCode::CLIENT_DISCONNECTED): {
                const json payload = json::parse(packet.payload);
                if (payload.value("boardID", 0u) != board.boardID) break;
                if (payload.contains("clientSocket") && payload["clientSocket"].is_number_integer()) {
                    renderer.clearRemoteSelections(payload["clientSocket"].get<int>());
                }
                cout << "[CLIENT] : Another client disconnected from the board.\n";
                break;
            }
            case static_cast<uint8_t>(OpCode::OBJECT_SELECTION): {
                const json payload = json::parse(packet.payload);
                if (payload.value("boardID", 0u) != board.boardID) break;
                const int clientSocket = payload.at("clientSocket").get<int>();
                const string objectType = payload.at("objectType").get<string>();
                const uint32_t objectID = payload.at("objectID").get<uint32_t>();
                const bool selected = payload.at("selected").get<bool>();
                const string clientName = payload.value("clientName", string("User"));
                const Color selectionColor = payload.at("selectionColor").get<Color>();
                MenuContextType selectionType;
                if (objectType == "card") {
                    selectionType = MenuContextType::Card;
                } else if (objectType == "connector") {
                    selectionType = MenuContextType::Connector;
                } else {
                    break;
                }
                renderer.updateRemoteSelection(clientSocket,
                    ContextMenuTarget{selectionType, objectID}, selected, clientName, selectionColor);
                break;
            }
            case static_cast<uint8_t>(OpCode::ERROR_RESPONSE): {
                json payload = json::parse(packet.payload);
                const string errorMessage = payload.value("errorMsg", string("Unknown server error."));
                const string requestType = payload.value("requestType", string{});
                const bool saveBoardError = requestType == "SAVE_BOARD_AS";
                if (requestType == "EDIT_CARD_CONTENT" && payload.value("errCode", 0) == 409 &&
                    payload.contains("cardID") && payload.contains("currentText") &&
                    payload.contains("textRevision") && payload["currentText"].is_string()) {
                    const uint32_t cardID = payload.at("cardID").get<uint32_t>();
                    const string currentText = payload.at("currentText").get<string>();
                    const uint64_t textRevision = payload.at("textRevision").get<uint64_t>();
                    auto cardIt = board.cards.find(cardID);
                    if (cardIt != board.cards.end()) {
                        cardIt->second.text = currentText;
                        cardIt->second.textRevision = textRevision;
                        renderer.markTextConflict(cardID, currentText, textRevision);
                    }
                }
                cerr << "[ERROR] : Server rejected a command: " << errorMessage << "\n";
                renderer.showServerError(errorMessage, saveBoardError);
                if (requestType == "SYNC_BOARD" || requestType == "CREATE_BOARD") {
                    commandHandler.clearPendingBoardRequest();
                }
                break;
            }
            case static_cast<uint8_t>(OpCode::MOVE_CARD):
            {
                json payload = json::parse(packet.payload);
                uint32_t cardID = payload.at("cardID").get<uint32_t>();
                float newX = payload.at("x").get<float>();
                float newY = payload.at("y").get<float>();
                float newWidth = payload.at("width").get<float>();
                float newHeight = payload.at("height").get<float>();
                uint32_t newZ = payload.at("zIndex").get<uint32_t>();
                if (board.cards.find(cardID) != board.cards.end()) 
                {
                    board.cards[cardID].x = newX;
                    board.cards[cardID].y = newY;
                    board.cards[cardID].width = newWidth;
                    board.cards[cardID].height = newHeight;
                    board.cards[cardID].zIndex = newZ;
                }
                if (payload.contains("connectors") && payload["connectors"].is_array()) {
                    for (const json& connectorUpdate : payload["connectors"]) {
                        const uint32_t connectorID = connectorUpdate.at("connectorID").get<uint32_t>();
                        auto connectorIt = board.connectors.find(connectorID);
                        if (connectorIt != board.connectors.end()) {
                            connectorIt->second.thickness = connectorUpdate.at("thickness").get<float>();
                        }
                    }
                }
                break;
            }
            case static_cast<uint8_t>(OpCode::EDIT_CARD_CONTENT):
            {
              json payload = json::parse(packet.payload);
              uint32_t cardID = payload.at("cardID").get<uint32_t>();

              auto it = board.cards.find(cardID);
              if (it == board.cards.end()) 
              {
                cerr << "[ERROR] : EDIT_CARD_CONTENT for unknown card ID " << cardID << "\n";
                break;
              }

              Card& card = it->second;

              if (payload.contains("text"))
                card.text = payload.at("text").get<string>();
              if (payload.contains("textRevision"))
                card.textRevision = payload.at("textRevision").get<uint64_t>();
              if (payload.contains("mediaURL"))
                card.mediaURL = payload.at("mediaURL").get<string>();
              if (payload.contains("color"))
                card.color = payload.at("color").get<Color>();
              if (payload.contains("x"))
                card.x = payload.at("x").get<float>();
              if (payload.contains("y"))
                card.y = payload.at("y").get<float>();
              if (payload.contains("width"))
                card.width = payload.at("width").get<float>();
              if (payload.contains("height"))
                card.height = payload.at("height").get<float>();
              if (payload.contains("zIndex"))
                card.zIndex = payload.at("zIndex").get<uint32_t>();
              break;
            }
            case static_cast<uint8_t>(OpCode::DELETE_CARD):
            {
              json payload = json::parse(packet.payload);
              uint32_t cardID = payload.at("cardID").get<uint32_t>();
              if (!board.deleteCard(cardID))
              {
                cerr << "[ERROR] : DELETE_CARD for unknown card ID " << cardID << "\n";
              }
              break;
            }
            case static_cast<uint8_t>(OpCode::EDIT_CONNECTOR):
            {
              const json payload = json::parse(packet.payload);
              const uint32_t connectorID = payload.at("connectorID").get<uint32_t>();

              auto it = board.connectors.find(connectorID);
              if (it == board.connectors.end()) {
                cerr << "[ERROR] : EDIT_CONNECTOR for unknown connector ID "
                  << connectorID << "\n";
                break;
              }
              if (payload.contains("thickness")) {
                it->second.thickness = payload.at("thickness").get<float>();
              }
              if (payload.contains("color")) {
                const json& colorJSON = payload.at("color");
                Color updated = it->second.color;

                auto updateChannel = [&colorJSON](const char* name, uint8_t& channel) {
                  if (!colorJSON.contains(name)) return;

                  const int value = colorJSON.at(name).get<int>();
                  if (value < 0 || value > 255) {
                    throw runtime_error(string("Invalid color channel: ") + name);
                  }
                    channel = static_cast<uint8_t>(value);
                };

                updateChannel("r", updated.r);
                updateChannel("g", updated.g);
                updateChannel("b", updated.b);
                updateChannel("a", updated.a);

                it->second.color = updated;
              }
              break;
            }
            case static_cast<uint8_t>(OpCode::DELETE_CONNECTOR):
            {
              const json payload = json::parse(packet.payload);
              const uint32_t connectorID = payload.at("connectorID").get<uint32_t>();

              if (!board.deleteConnector(connectorID)) {
                cerr << "[ERROR] : DELETE_CONNECTOR for unknown connector ID " << connectorID << "\n";
              }
              break;
            }
            case static_cast<uint8_t>(OpCode::DELETE_OBJECTS):
            {
              const json payload = json::parse(packet.payload);
              const auto& objects = payload.at("objects");

              if (!objects.is_array()) {
                throw std::runtime_error("DELETE_OBJECTS objects must be an array");
              }
              for (const auto& object : objects) {
                if (object.at("type").get<string>() == "connector") {
                  const uint32_t id = object.at("id").get<uint32_t>();
                  if (!board.deleteConnector(id)) {
                    cerr << "[ERROR] : DELETE_OBJECTS referenced unknown connector ID " << id << "\n";
                  }
                }
              }
              for (const auto& object : objects) {
                if (object.at("type").get<string>() == "card") {
                  const uint32_t id = object.at("id").get<uint32_t>();
                  if (!board.deleteCard(id)) {
                    cerr << "[ERROR] : DELETE_OBJECTS referenced unknown card ID " << id << "\n";
                  }
                }
              }
              break;
            }
            case static_cast<uint8_t>(OpCode::EDIT_BOARD_THEME):
            {
              const json payload = json::parse(packet.payload);
              const string field = payload.at("field").get<string>();

              Color* target = nullptr;
              if (field == "boardBackgroundColor") target = &board.theme.boardBackgroundColor;
              else if (field == "cardColor") target = &board.theme.cardColor;
              else if (field == "connectorColor") target = &board.theme.connectorColor;
              else if (field == "accentColor") target = &board.theme.accentColor;
              else if (field == "importantElements") target = &board.theme.importantElements;

              if (!target) {
                throw runtime_error("Unknown board theme field: " + field);
              }

              const json& color = payload.at("color");
              auto updateChannel = [&color](const char* name, uint8_t& channel) {
                if (!color.contains(name)) return;

                const int value = color.at(name).get<int>();
                if (value < 0 || value > 255) {
                  throw runtime_error(string("Invalid color channel: ") + name);
                }
                channel = static_cast<uint8_t>(value);
              };

              updateChannel("r", target->r);
              updateChannel("g", target->g);
              updateChannel("b", target->b);
              updateChannel("a", target->a);
              break;
            }
            case static_cast<uint8_t>(OpCode::BRING_CARD_TO_FRONT):
            {
              const json payload = json::parse(packet.payload);
              const uint32_t cardID = payload.at("cardID").get<uint32_t>();

              if (board.cards.find(cardID) == board.cards.end()) {
                cerr << "[ERROR] : BRING_CARD_TO_FRONT for unknown card ID " << cardID << "\n";
                break;
              }

              board.bringCardToFront(cardID);
              break;
            }
            default:
                commandHandler.reportUnknownOpcode(packet.opcode);
                break;
        }
        if (shouldApplyRevision) board.revision = receivedRevision;
        renderer.confirmChange(packet.opcode, board);
    } catch (const exception& error) {
        cerr << "[ERROR] : Could not apply server packet: " << error.what() << "\n";
    }
}

int runClient(int argc, char* argv[]) {
    const auto usage = [&] { std::cout << "Usage: " << argv[0] << " [--tls] [--ca FILE] [HOST [PORT]]\n"; };
    bool useTls = false;
    std::string caFile;
#ifdef _WIN32
    if (const auto* configured = _wgetenv(L"OPENNOTE_CA_FILE")) caFile = pathToUtf8(configured);
#else
    if (const char* configured = std::getenv("OPENNOTE_CA_FILE")) caFile = configured;
#endif
    std::vector<const char*> arguments;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--help") { usage(); return 0; }
        if (option == "--tls") {
            useTls = true;
        } else if (option == "--ca" && i + 1 < argc) {
            caFile = argv[++i];
            useTls = true;
        } else if (option.starts_with('-')) {
            usage();
            return 1;
        } else {
            arguments.push_back(argv[i]);
        }
    }
    if (arguments.size() > 2) {
        usage();
        return 1;
    }
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    SocketRuntime network;

    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    BoardState board;
    board.user_settings.loadFromFile();
    ClientRenderer renderer;
    if (!renderer.initialize(1280, 720, "OpenNote")) return 1;

    ClientRenderer::ConnectionForm form;
    form.tls = useTls;
    ClientConnector connector;
    LanBrowser nearby;
    ServerEndpoint endpoint;
    std::string account;
    std::unique_ptr<ClientSession> session;
    std::unique_ptr<ClientSession> closingSession;
    DraftsByBoard drafts;
    bool verifiedServer = false;
    Clock::time_point handshakeDeadline;
    Clock::time_point closeDeadline;
    Clock::time_point nextHeartbeat;

    const auto connect = [&](std::string_view host, std::string_view portText) {
        form.message.clear();
        const auto port = parseServerPort(portText);
        if (!port) {
            form.message = "Enter a port from 1 to 65535.";
            return;
        }
        if (!validServerHost(host)) {
            form.message = "Enter a hostname or IPv4 address.";
            return;
        }
        if (form.tls && (form.username[0] == '\0' || form.password[0] == '\0')) {
            form.message = "Enter your account and password.";
            return;
        }
        endpoint = {std::string(host), *port, form.tls};
        account = endpoint.tls ? std::string(form.username.data()) : "";
        ClientLogin login{account, endpoint.tls ? std::string(form.password.data()) : "", caFile};
        form.password.fill(0);
        connector.start(endpoint, std::move(login), form.message);
    };

    const auto disconnect = [&](bool graceful) {
        retainDrafts(drafts, renderer, endpoint, account, board);
        auto settings = std::move(board.user_settings);
        board = BoardState{};
        board.user_settings = std::move(settings);
        verifiedServer = false;
        renderer.resetSession();
        if (graceful && !session->ended()) {
            session->beginClose();
            closingSession = std::move(session);
            closeDeadline = Clock::now() + 750ms;
        } else {
            session.reset();
        }
    };

    if (!arguments.empty()) {
        const char* portText = arguments.size() == 2 ? arguments[1] : "5432";
        std::snprintf(form.host.data(), form.host.size(), "%s", arguments[0]);
        std::snprintf(form.port.data(), form.port.size(), "%s", portText);
        if (!form.tls) connect(arguments[0], portText);
    }

    while (!renderer.shouldClose()) {
        if (closingSession && (closingSession->ended() || Clock::now() >= closeDeadline)) {
            closingSession.reset();
        }
        if (auto result = connector.takeResult()) {
            if (!result->socket) {
                form.message = std::move(result->error);
            } else {
                try {
                    session = std::make_unique<ClientSession>(std::move(*result));
                    handshakeDeadline = Clock::now() + 5s;
                    session->commands().handle(RefreshBoardListCommand{});
                } catch (const std::exception& error) {
                    session.reset();
                    form.message = std::string("Could not start the connection: ") + error.what();
                }
            }
        }

        if (session) {
            auto packets = session->takePackets();
            while (session && !packets.empty()) {
                const auto& packet = packets.front();
                if (verifiedServer) {
                    applyReceivedPacket(board, session->commands(), renderer, packet, endpoint, account, drafts);
                } else {
                    try {
                        if (packet.opcode != static_cast<std::uint8_t>(OpCode::BOARD_LIST)) {
                            throw std::runtime_error("Expected a board list.");
                        }
                        renderer.setAvailableBoards(parseBoardList(packet.payload));
                        board.user_settings.rememberServer(endpoint);
                        board.user_settings.saveToFile();
                        nextHeartbeat = Clock::now() + 30s;
                        verifiedServer = true;
                        std::cout << "[CLIENT] Connected to " << endpointAddress(endpoint) << std::endl;
                    } catch (const std::exception&) {
                        form.message = "This server did not provide a valid OpenNote board list.";
                        disconnect(false);
                    }
                }
                packets.pop();
            }
        }
        if (session && session->ended()) {
            form.message = verifiedServer
                ? session->endReason()
                : "The connection closed before an OpenNote board list arrived.";
            std::cout << "[CLIENT] " << form.message << std::endl;
            disconnect(false);
        } else if (session && !verifiedServer && Clock::now() >= handshakeDeadline) {
            form.message = "The server did not respond with an OpenNote board list in time.";
            disconnect(false);
        }

        if (session && verifiedServer) {
            nearby.show(false);
            if (session->commands().takeSaveAsSendFailure()) {
                renderer.showServerError("Could not send the save request.", true);
            }
            if (Clock::now() >= nextHeartbeat) {
                session->commands().sendHeartbeat();
                nextHeartbeat = Clock::now() + 30s;
            }
            if (renderer.updateAndRender(board, session->commands(), endpoint)) {
                form.message.clear();
                disconnect(true);
            }
        } else {
            form.connecting = connector.active() || session != nullptr;
            nearby.update();
            const auto action = renderer.renderConnection(form, board.user_settings, !drafts.empty(), nearby);
            nearby.show(form.nearby && !form.connecting);
            if (action == ClientRenderer::ConnectionAction::Connect) {
                connect(form.host.data(), form.port.data());
            } else if (action == ClientRenderer::ConnectionAction::Cancel) {
                connector.cancel();
                if (session) disconnect(false);
                form.message.clear();
            }
        }
    }

    connector.cancel();
    if (session) disconnect(verifiedServer);
    while (closingSession && !closingSession->ended() && Clock::now() < closeDeadline) {
        std::this_thread::sleep_for(10ms);
    }
    closingSession.reset();
    renderer.shutdown();
    return 0;
}

#ifdef _WIN32
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        int argc = 0;
        LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!args) throw std::runtime_error("Could not read application arguments.");
        const std::unique_ptr<LPWSTR, decltype(&LocalFree)> owned(args, LocalFree);
        const int result = runWithUtf8Arguments(argc, args, runClient);
        if (result != 0) {
            MessageBoxW(nullptr, L"OpenNote could not start. Check the launch arguments and OpenGL driver.",
                        L"OpenNote", MB_OK | MB_ICONERROR);
        }
        return result;
    } catch (const std::exception&) {
        MessageBoxW(nullptr, L"OpenNote could not start.", L"OpenNote", MB_OK | MB_ICONERROR);
        return 1;
    }
}
#else
int main(int argc, char* argv[]) { return runClient(argc, argv); }
#endif
