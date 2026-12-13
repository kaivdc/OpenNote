#include "ClientRenderer.h"
#include "imgui_internal.h"
#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include <cstdio>
#include <iostream>
#include "BoardStructs.h"
#include <algorithm>
#include <cmath>
#include <vector>
#include "BoardCommands.h"
#include "BoardInspector.h"
#include "ColorPicker.h"
#include "LocalBoardCommandHandler.h"
#include "PlatformPaths.h"
#include <fstream>
#include <iterator>

using namespace std;

// Card resize tuning (world units for sizes, screen pixels for handle grab zones)
static constexpr float kMinCardSize = 20.0f;
static constexpr float kMaxCardSize = 1000.0f;
static constexpr float kResizeHandleSize = 10.0f;
static constexpr float kResizeSideHandleLength = kResizeHandleSize * 4.0f;
static constexpr float kSelectionDragThreshold = 4.0f;
static constexpr double kBoardListRefreshSeconds = 5.0;

// Reads the highlight color saved for the current client
static Color getSelectionColor(const Settings& settings) {
    return {settings.selectionColor[0], settings.selectionColor[1],
            settings.selectionColor[2], settings.selectionColor[3]};
}

// Checks whether two selections refer to the same board object
static bool sameSelection(const ContextMenuTarget& left, const ContextMenuTarget& right) {
    return left.type == right.type && left.targetID == right.targetID;
}

static bool rectanglesOverlap(ImVec2 aMin, ImVec2 aMax, ImVec2 bMin, ImVec2 bMax) {
    return aMin.x <= bMax.x && aMax.x >= bMin.x &&
           aMin.y <= bMax.y && aMax.y >= bMin.y;
}

static bool segmentIntersectsRectangle(ImVec2 a, ImVec2 b, ImVec2 rectMin, ImVec2 rectMax) {
    float tMin = 0.0f;
    float tMax = 1.0f;
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;

    auto clip = [&](float p, float q) {
        if (fabsf(p) < 1e-6f) {
            return q >= 0.0f;
        }

        float t = q / p;
        if (p < 0.0f) {
            if (t > tMax) return false;
            if (t > tMin) tMin = t;
        } else {
            if (t < tMin) return false;
            if (t < tMax) tMax = t;
        }
        return true;
    };

    return clip(-dx, a.x - rectMin.x) &&
           clip(dx, rectMax.x - a.x) &&
           clip(-dy, a.y - rectMin.y) &&
           clip(dy, rectMax.y - a.y);
}

GLFWwindow* ClientRenderer::initialize(int width, int height, const char* title) {
    if (!glfwInit()) {
        cerr << "[ERROR] : Failed to initialize GLFW\n";
        return nullptr;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);

    window = glfwCreateWindow(width, height, title, NULL, NULL);
    if (!window) {
        cerr << "[ERROR] : Failed to create GLFW window\n";
        glfwTerminate();
        return nullptr;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    glfwSetWindowUserPointer(window, this);
    glfwSetDropCallback(window, &ClientRenderer::onFilesDropped);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    imguiSettingsPath = Settings::directory() / "imgui.ini";
#ifdef _WIN32
    io.IniFilename = nullptr;
    std::ifstream layout(imguiSettingsPath, std::ios::binary);
    if (layout) {
        const std::string state((std::istreambuf_iterator<char>(layout)), {});
        ImGui::LoadIniSettingsFromMemory(state.data(), state.size());
    }
#else
    io.IniFilename = imguiSettingsPath.c_str();
#endif

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    ImGui::StyleColorsDark();

    std::filesystem::path resourceDirectory = "resources";
#ifdef _WIN32
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length > 0 && length < executable.size()) {
        executable.resize(length);
        resourceDirectory = std::filesystem::path(executable).parent_path() / "resources";
    }
#endif
    imageCache.initializeUploadIcon(pathToUtf8(resourceDirectory / "icons" / "upload_icon.png"));

    return window;
}

void ClientRenderer::beginFrame() {
    glfwPollEvents();

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
}

ClientRenderer::ConnectionAction ClientRenderer::renderConnection(ConnectionForm& form,
                                                                   const Settings& settings, bool hasDrafts,
                                                                   const LanBrowser& nearby) {
    beginFrame();
    ImGui::StyleColorsDark();
    const ImVec2 area = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(area.x * 0.5f, area.y * 0.45f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::clamp(area.x - 32.0f, 200.0f, 460.0f), 0.0f));
    ImGui::Begin("Connect to a server", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);

    ConnectionAction action = ConnectionAction::None;
    ImGui::BeginDisabled(form.connecting);
    ImGui::TextUnformatted("Host or IP address");
    ImGui::SetNextItemWidth(-1.0f);
    const bool submitHost = ImGui::InputTextWithHint("##host", "localhost", form.host.data(), form.host.size(),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::TextUnformatted("Port");
    ImGui::SetNextItemWidth(100.0f);
    const bool submitPort = ImGui::InputText("##port", form.port.data(), form.port.size(),
                                             ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::Checkbox("Secure connection", &form.tls);
    bool submitPassword = false;
    if (form.tls) {
        ImGui::SetNextItemWidth(220.0f);
        ImGui::InputText("Account", form.username.data(), form.username.size());
        ImGui::SetNextItemWidth(220.0f);
        submitPassword = ImGui::InputText("Password", form.password.data(), form.password.size(),
                                          ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    }
    if (ImGui::Button(form.tls ? "Sign in and connect" : "Connect") || submitHost || submitPort || submitPassword) {
        action = ConnectionAction::Connect;
    }
    ImGui::EndDisabled();

    if (form.connecting) {
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) action = ConnectionAction::Cancel;
        ImGui::TextUnformatted("Connecting...");
    }
    if (!form.message.empty()) ImGui::TextWrapped("%s", form.message.c_str());
    if (hasDrafts) ImGui::TextWrapped("Unsaved drafts are available when you reopen their original boards.");
    if (!settings.recentServers.empty()) {
        ImGui::Spacing();
        ImGui::TextUnformatted("Recent servers");
        ImGui::BeginDisabled(form.connecting);
        for (const auto& endpoint : settings.recentServers) {
            const auto label = endpointAddress(endpoint) + (endpoint.tls ? " (TLS)" : "");
            if (ImGui::Selectable(label.c_str())) {
                std::snprintf(form.host.data(), form.host.size(), "%s", endpoint.host.c_str());
                std::snprintf(form.port.data(), form.port.size(), "%u", static_cast<unsigned>(endpoint.port));
                form.tls = endpoint.tls;
                form.password.fill(0);
                if (!endpoint.tls) action = ConnectionAction::Connect;
            }
        }
        ImGui::EndDisabled();
    }
    ImGui::BeginDisabled(form.connecting);
    ImGui::Checkbox("Nearby servers", &form.nearby);
    if (form.nearby) {
        if (!nearby.error().empty()) ImGui::TextWrapped("%s", nearby.error().c_str());
        const auto servers = nearby.servers();
        if (nearby.error().empty() && servers.empty()) ImGui::TextUnformatted("Looking for OpenNote servers on this network…");
        for (const auto& item : servers) {
            const auto label = item.name + "  " + endpointAddress(item.endpoint) + (item.endpoint.tls ? " (TLS)" : "");
            if (!ImGui::Selectable(label.c_str())) continue;
            std::snprintf(form.host.data(), form.host.size(), "%s", item.endpoint.host.c_str());
            std::snprintf(form.port.data(), form.port.size(), "%u", static_cast<unsigned>(item.endpoint.port));
            form.tls = item.endpoint.tls;
            form.password.fill(0);
            form.message.clear();
            if (!form.tls) action = ConnectionAction::Connect;
        }
    }
    ImGui::EndDisabled();
    ImGui::End();
    endFrame();
    return action;
}

bool ClientRenderer::updateAndRender(BoardState& board, BoardCommandHandler& commandHandler,
                                     const ServerEndpoint& endpoint) {
    beginFrame();

    // Apply the board theme to the ImGui elements
    inspector.applyTheme(inspector.displayTheme(board));

    // Board window set to display size
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);

    ImGuiWindowFlags window_flags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::Begin("board Root", nullptr, window_flags);

    const bool switchServer = ImGui::Button("Switch server");
    ImGui::SameLine();
    const std::string connection = endpointAddress(endpoint) + (endpoint.tls ? " (TLS)" : "");
    ImGui::TextUnformatted(connection.c_str());
    if (!showingBoardSelection && board.boardID != 0 && endpoint.tls) {
        ImGui::SameLine();
        if (board.role == BoardRole::Owner) {
            if (ImGui::Button("Board access")) ImGui::OpenPopup("Board access options");
            drawBoardAccess(board, commandHandler);
        } else {
            ImGui::TextUnformatted(board.role == BoardRole::Viewer ? "View only" : "Editor");
        }
    }

    if (showingBoardSelection || board.boardID == 0) {
        drawBoardSelectionScreen(commandHandler, board.user_settings, endpoint.tls);
    } else {
    // Info bar
    if (ImGui::BeginChild("Toolbar", ImVec2(0, 45), true)) {
        ImGui::Text("Board ID: %u | Cards: %zu | Connectors: %zu | Zoom: %.2fx",
                    board.boardID, board.cards.size(), board.connectors.size(), camera.zoom);
        ImGui::SameLine();

        if (ImGui::Button("Select Board")) {
            inspector.flushPendingText(board, commandHandler);
            setBoardSelectionVisible(true);
            commandHandler.handle(RefreshBoardListCommand{});
        }
        ImGui::SameLine();

        if (ImGui::Button("Reset View")) {
            camera.x = 0.0f;
            camera.y = 0.0f;
            camera.zoom = 1.0f;
        }
        const float settingsButtonWidth = ImGui::CalcTextSize("Settings").x +
            ImGui::GetStyle().FramePadding.x * 2.0f;
        const float toolbarRightEdge = ImGui::GetWindowContentRegionMax().x;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX(), toolbarRightEdge - settingsButtonWidth));
        if (ImGui::Button("Settings", ImVec2(settingsButtonWidth, 0.0f))) {
            settingsSidebarOpen = !settingsSidebarOpen;
            if (settingsSidebarOpen) selectionSidebarOpen = false;
        }
        ImGui::EndChild();
    }

    ImVec2 board_p0 = ImGui::GetCursorScreenPos();
    ImVec2 board_sz = ImGui::GetContentRegionAvail();
    ImVec2 board_p1 = ImVec2(board_p0.x + board_sz.x, board_p0.y + board_sz.y);
    ImVec2 boardCenter = ImVec2(board_p0.x + board_sz.x * 0.5f, board_p0.y + board_sz.y * 0.5f);

    // Allow the per-card hitboxes submitted later to overlap and take priority over this full-board hitbox
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("board", board_sz,
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    bool isHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);

    // Theme color picker. Drawn before input so a request made this frame opens
    // on the next frame (avoids the click that requested it instantly closing it).
    if (board.role != BoardRole::Viewer) inspector.drawColorPicker(board, commandHandler);

    // Update
    if (board.role == BoardRole::Viewer) {
        handleCameraControls(isHovered);
        droppedPaths.clear();
    } else {
        handleInput(board, commandHandler, boardCenter, isHovered);
        processDroppedFiles(board, commandHandler);
    }
    imageCache.loadForBoard(board);
    if (dropPreviewCardID != 0) {
        auto previewCard = board.cards.find(dropPreviewCardID);
        const ClientImageCache::Image* image = previewCard == board.cards.end()
            ? nullptr
            : imageCache.find(previewCard->second.mediaURL);
        if (!image || (!image->loading && (image->texture != 0 || image->failed))) {
            dropPreviewCardID = 0;
        }
    }

    // Render
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->PushClipRect(board_p0, board_p1, true);

    // Background
    uint32_t bgColIm = ThemeUtils::toImColor(inspector.displayTheme(board).boardBackgroundColor);
    draw_list->AddRectFilled(board_p0, board_p1, bgColIm);

    drawGrid(draw_list, board, board_p0, board_p1, boardCenter);
    drawConnectors(draw_list, board, boardCenter);
    drawConnectionPreview(draw_list, board, boardCenter);
    drawCards(draw_list, board, boardCenter);

    if (isSelectionSelecting && selectionHasMoved) {
        const ImVec2 rectMin(
            (selectionStart.x < selectionEnd.x) ? selectionStart.x : selectionEnd.x,
            (selectionStart.y < selectionEnd.y) ? selectionStart.y : selectionEnd.y);
        const ImVec2 rectMax(
            (selectionStart.x > selectionEnd.x) ? selectionStart.x : selectionEnd.x,
            (selectionStart.y > selectionEnd.y) ? selectionStart.y : selectionEnd.y);
        ImVec4 fillColor = colorToImVec4(inspector.displayTheme(board).accentColor);
        fillColor.w = 0.16f;
        draw_list->AddRectFilled(rectMin, rectMax, ImGui::ColorConvertFloat4ToU32(fillColor));
        draw_list->AddRect(rectMin, rectMax, ThemeUtils::toImColor(inspector.displayTheme(board).accentColor), 0.0f, 0, 1.5f);
    }

    draw_list->PopClipRect();
    }

    syncObjectSelection(board, commandHandler);

    ImGui::End();

    if (settingsSidebarOpen) {
        drawSettingsSidebar(board.user_settings);
    }

    // Selection sidebar hook (per-object editing options)
    if (!showingBoardSelection && board.boardID != 0) {
        inspector.drawSidebar(board, imageCache, commandHandler, selection, selectionSidebarOpen);
    }

    if (!serverErrorMessage.empty()) {
        ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.92f);
        if (ImGui::Begin("Server Message", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::TextWrapped("%s", serverErrorMessage.c_str());
            if (ImGui::Button("Dismiss")) serverErrorMessage.clear();
        }
        ImGui::End();
    }

    endFrame();
    return switchServer;
}

void ClientRenderer::endFrame() {
    ImGui::Render();
    int display_w, display_h;
    glfwGetFramebufferSize(window, &display_w, &display_h);
    glViewport(0, 0, display_w, display_h);
    glClearColor(0.12f, 0.12f, 0.14f, 1.00f);
    glClear(GL_COLOR_BUFFER_BIT);

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    glfwSwapBuffers(window);
}

void ClientRenderer::resetSession() {
    clearSelection();
    clearRemoteSelections();
    reportedSelection.clear();
    availableBoards.clear();
    showingBoardSelection = true;
    nextBoardListRefreshTime = 0.0;
    settingsSidebarOpen = false;
    camera = {};
    openSaveBoardAsPopup = false;
    saveBoardNameError = false;
    saveBoardNameErrorMessage.clear();
    saveBoardAsRequestPending = false;
    closeSaveBoardAsPopup = false;
    openDeleteBoardPopup = false;
    pendingDeleteBoardID = 0;
    pendingDeleteBoardName.clear();
    serverErrorMessage.clear();
    inviteInput.fill(0);
    memberInput.fill(0);
    showInvite(0, 0, {});
    if (!ImGui::GetCurrentContext()->OpenPopupStack.empty()) {
        ImGui::ClosePopupToLevel(0, false);
    }
    ImGui::ClearActiveID();
    imageCache.loadForBoard(BoardState{});
}

void ClientRenderer::showInvite(uint32_t board, int64_t id, std::string code) {
    inviteBoard = board;
    inviteID = id;
    revokeInviteID = id;
    inviteCode = std::move(code);
}

void ClientRenderer::confirmInviteRevoked(uint32_t board, int64_t id) {
    if (board == inviteBoard && id == inviteID) showInvite(board, 0, {});
}

void ClientRenderer::drawBoardAccess(const BoardState& board, BoardCommandHandler& commandHandler) {
    if (inviteBoard != board.boardID) showInvite(board.boardID, 0, {});
    if (!ImGui::BeginPopupModal("Board access options", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ImGui::Combo("Invite role", &inviteRole, "Viewer\0Editor\0\0");
    if (ImGui::Button("Create one-day invitation")) {
        commandHandler.handle(BoardAccessCommand{OpCode::ISSUE_INVITE,
            {{"boardID", board.boardID}, {"role", inviteRole == 0 ? "viewer" : "editor"}}});
    }
    if (!inviteCode.empty()) {
        ImGui::Text("Invitation #%lld", static_cast<long long>(inviteID));
        if (ImGui::Button("Copy invite code")) ImGui::SetClipboardText(inviteCode.c_str());
    }
    ImGui::InputScalar("Invitation number", ImGuiDataType_S64, &revokeInviteID);
    ImGui::BeginDisabled(revokeInviteID <= 0);
    if (ImGui::Button("Revoke invitation")) {
        commandHandler.handle(BoardAccessCommand{OpCode::REVOKE_INVITE,
            {{"boardID", board.boardID}, {"inviteID", revokeInviteID}}});
    }
    ImGui::EndDisabled();

    ImGui::Separator();
    ImGui::InputText("Member account", memberInput.data(), memberInput.size());
    ImGui::Combo("Access", &memberRole, "Remove\0Viewer\0Editor\0\0");
    ImGui::BeginDisabled(memberInput[0] == '\0');
    if (ImGui::Button("Update member")) {
        constexpr const char* roles[] = {"none", "viewer", "editor"};
        commandHandler.handle(BoardAccessCommand{OpCode::SET_BOARD_MEMBER,
            {{"boardID", board.boardID}, {"name", memberInput.data()}, {"role", roles[memberRole]}}});
    }
    ImGui::EndDisabled();
    if (!serverErrorMessage.empty()) ImGui::TextWrapped("%s", serverErrorMessage.c_str());
    if (ImGui::Button("Close")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Replaces the boards shown by the board selection screen
void ClientRenderer::setAvailableBoards(const BoardList& boardList) {
    availableBoards = boardList;
}

// Shows or hides the board selection screen
void ClientRenderer::setBoardSelectionVisible(bool visible) {
    if (visible && !showingBoardSelection) {
        nextBoardListRefreshTime = 0.0;
    }
    showingBoardSelection = visible;
}

// Clears selected objects and selection controls
void ClientRenderer::clearSelection() {
    selection = { MenuContextType::Background, 0 };
    currentMenuTarget = { MenuContextType::Background, 0 };
    selectedObjects.clear();
    selectionSidebarOpen = false;
    isSelectionSelecting = false;
    selectionHasMoved = false;
    draggedCardID = 0;
    resizingCardID = 0;
    geometryPreviewCardID = 0;
    activeResizeHandle = ResizeHandle::None;
    isConnecting = false;
    connectingSourceCardID = 0;
    isRightDragging = false;
    isMiddleDragging = false;
    dropPreviewCardID = 0;
    droppedPaths.clear();
    pendingChangePreviews.clear();
}

// Shows an error from the server in the client window
void ClientRenderer::showServerError(const std::string& message, bool saveBoardAsError) {
    if (saveBoardAsError) {
        saveBoardNameError = true;
        saveBoardNameErrorMessage = message;
        saveBoardAsRequestPending = false;
    } else {
        serverErrorMessage = message;
    }
}

// Stores the latest server text and revision for an editor conflict
void ClientRenderer::markTextConflict(uint32_t cardID, const std::string& serverText, uint64_t textRevision) {
    inspector.markTextConflict(cardID, serverText, textRevision);
}

// Adds or updates an object selected by another client
void ClientRenderer::updateRemoteSelection(int clientSocket, const ContextMenuTarget& target, bool selected,
                                           const std::string& clientName, const Color& selectionColor) {
    auto selectionIt = std::find_if(remoteSelections.begin(), remoteSelections.end(),
        [&](const RemoteSelection& remote) {
            return remote.clientSocket == clientSocket && sameSelection(remote.target, target);
        });

    if (!selected) {
        if (selectionIt != remoteSelections.end()) remoteSelections.erase(selectionIt);
        return;
    }

    if (selectionIt == remoteSelections.end()) {
        remoteSelections.push_back({clientSocket, target, clientName, selectionColor});
    } else {
        selectionIt->clientName = clientName;
        selectionIt->color = selectionColor;
    }
}

// Removes the selections reported by a disconnected client
void ClientRenderer::clearRemoteSelections(int clientSocket) {
    remoteSelections.erase(
        std::remove_if(remoteSelections.begin(), remoteSelections.end(), [clientSocket](const RemoteSelection& remote) {
            return remote.clientSocket == clientSocket;
        }),
        remoteSelections.end());
}

// Removes every remote selection after a board snapshot is loaded
void ClientRenderer::clearRemoteSelections() {
    remoteSelections.clear();
}

// Updates the board name after a successful save response
void ClientRenderer::confirmBoardSave(const std::string& boardName) {
    const bool wasSaveAsRequest = saveBoardAsRequestPending;
    saveBoardAsRequestPending = false;
    if (wasSaveAsRequest && !boardName.empty()) closeSaveBoardAsPopup = true;
    saveBoardNameError = false;
    saveBoardNameErrorMessage.clear();
}

// Adds a local preview for a supported board command
void ClientRenderer::previewChange(const BoardCommand& command) {
    const bool hasPreview = std::holds_alternative<SetCardGeometryCommand>(command) ||
        std::holds_alternative<DeleteCardCommand>(command) ||
        std::holds_alternative<DeleteConnectorCommand>(command) ||
        std::holds_alternative<DeleteObjectsCommand>(command) ||
        std::holds_alternative<CreateConnectorCommand>(command);
    if (!hasPreview) {
        return;
    }

    if (const DeleteCardCommand* deleteCard = std::get_if<DeleteCardCommand>(&command)) {
        if (isPendingDelete(MenuContextType::Card, deleteCard->cardID)) {
            return;
        }
        if (isSelected(MenuContextType::Card, deleteCard->cardID)) {
            setSelection({MenuContextType::Background, 0});
            selectionSidebarOpen = false;
        }
        if (draggedCardID == deleteCard->cardID || resizingCardID == deleteCard->cardID) {
            draggedCardID = 0;
            resizingCardID = 0;
            geometryPreviewCardID = 0;
            activeResizeHandle = ResizeHandle::None;
        }
    }

    if (const DeleteConnectorCommand* deleteConnector = std::get_if<DeleteConnectorCommand>(&command)) {
        if (isPendingDelete(MenuContextType::Connector, deleteConnector->connectorID)) {
            return;
        }
        if (isSelected(MenuContextType::Connector, deleteConnector->connectorID)) {
            setSelection({MenuContextType::Background, 0});
            selectionSidebarOpen = false;
        }
    }

    pendingChangePreviews.push_back(command);
}

// Updates local previews after a server packet changes the board
void ClientRenderer::confirmChange(uint8_t opcode, const BoardState& board) {
    if (opcode == static_cast<uint8_t>(OpCode::ERROR_RESPONSE) ||
        opcode == static_cast<uint8_t>(OpCode::SYNC_BOARD)) {
        pendingChangePreviews.clear();
        return;
    }

    pendingChangePreviews.erase(
        std::remove_if(pendingChangePreviews.begin(), pendingChangePreviews.end(), [&](const BoardCommand& change) {
            if (const DeleteCardCommand* deletion = std::get_if<DeleteCardCommand>(&change)) {
                return board.cards.find(deletion->cardID) == board.cards.end();
            }
            if (const DeleteConnectorCommand* deletion = std::get_if<DeleteConnectorCommand>(&change)) {
                return board.connectors.find(deletion->connectorID) == board.connectors.end();
            }
            if (const DeleteObjectsCommand* deletion = std::get_if<DeleteObjectsCommand>(&change)) {
                for (const BoardObjectRef& object : deletion->objects) {
                    if (object.kind == BoardObjectRef::Kind::Card && board.cards.find(object.id) != board.cards.end()) {
                        return false;
                    }
                    if (object.kind == BoardObjectRef::Kind::Connector && board.connectors.find(object.id) != board.connectors.end()) {
                        return false;
                    }
                }
                return true;
            }
            if (const SetCardGeometryCommand* geometry = std::get_if<SetCardGeometryCommand>(&change)) {
                const auto cardIt = board.cards.find(geometry->cardID);
                if (cardIt == board.cards.end()) {
                    return true;
                }
                const Card& card = cardIt->second;
                return fabsf(geometry->x - card.x) <= 0.0001f &&
                    fabsf(geometry->y - card.y) <= 0.0001f &&
                    fabsf(geometry->width - card.width) <= 0.0001f &&
                    fabsf(geometry->height - card.height) <= 0.0001f;
            }
            if (const CreateConnectorCommand* connector = std::get_if<CreateConnectorCommand>(&change)) {
                return board.cards.find(connector->sourceCardID) == board.cards.end() ||
                    board.cards.find(connector->targetCardID) == board.cards.end() ||
                    board.connectorExistsBetween(connector->sourceCardID, connector->targetCardID);
            }
            return false;
        }),
        pendingChangePreviews.end());
}

// Draws the server boards and lets the client request one
void ClientRenderer::drawBoardSelectionScreen(BoardCommandHandler& commandHandler, Settings& settings, bool authenticated) {
    const double currentTime = ImGui::GetTime();
    if (nextBoardListRefreshTime == 0.0) {
        nextBoardListRefreshTime = currentTime + kBoardListRefreshSeconds;
    } else if (currentTime >= nextBoardListRefreshTime) {
        commandHandler.handle(RefreshBoardListCommand{});
        nextBoardListRefreshTime = currentTime + kBoardListRefreshSeconds;
    }

    auto makeBoardNameLabel = [](const std::string& boardName, float maxWidth) {
        const std::string prefix = "Board: ";
        const std::string ellipsis = "...";
        std::string label = prefix + boardName;
        if (ImGui::CalcTextSize(label.c_str()).x <= maxWidth) {
            return label;
        }

        size_t visibleBytes = boardName.size();
        while (visibleBytes > 0) {
            visibleBytes--;
            while (visibleBytes > 0 &&
                   (static_cast<unsigned char>(boardName[visibleBytes]) & 0xC0) == 0x80) {
                visibleBytes--;
            }
            label = prefix + boardName.substr(0, visibleBytes) + ellipsis;
            if (ImGui::CalcTextSize(label.c_str()).x <= maxWidth) {
                return label;
            }
        }
        return prefix + ellipsis;
    };

    ImGui::Text("Select a board");
    ImGui::SameLine();
    if (ImGui::Button("Refresh Board List")) {
        commandHandler.handle(RefreshBoardListCommand{});
        nextBoardListRefreshTime = ImGui::GetTime() + kBoardListRefreshSeconds;
    }
    ImGui::SameLine();
    if (ImGui::Button("Create Board")) {
        commandHandler.handle(CreateBoardCommand{});
    }
    if (authenticated) {
        ImGui::SetNextItemWidth(300.0f);
        ImGui::InputTextWithHint("##invite", "Board invite code", inviteInput.data(), inviteInput.size());
        ImGui::SameLine();
        if (ImGui::Button("Redeem invite") && inviteInput[0] != '\0') {
            commandHandler.handle(BoardAccessCommand{OpCode::REDEEM_INVITE, {{"code", inviteInput.data()}}});
            inviteInput.fill(0);
        }
    }

    if (!clientNameInputInitialized) {
        std::snprintf(clientNameInput, sizeof(clientNameInput), "%s", settings.clientName.c_str());
        clientNameInputInitialized = true;
    }
    const float nameLabelWidth = ImGui::CalcTextSize("Name:").x;
    const float settingsButtonWidth = ImGui::CalcTextSize("Settings").x +
        ImGui::GetStyle().FramePadding.x * 2.0f;
    const float itemSpacing = ImGui::GetStyle().ItemSpacing.x;
    const float rightEdge = ImGui::GetWindowContentRegionMax().x;
    const float nameInputWidth = std::min(220.0f, std::max(120.0f,
        rightEdge - ImGui::GetCursorPosX() - nameLabelWidth - settingsButtonWidth - itemSpacing * 2.0f));
    const float nameRowWidth = nameLabelWidth + nameInputWidth + settingsButtonWidth + itemSpacing * 2.0f;
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightEdge - nameRowWidth));
    ImGui::TextUnformatted("Name:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(nameInputWidth);
    const bool nameEnterPressed = ImGui::InputText("##ClientName", clientNameInput,
                                                   sizeof(clientNameInput), ImGuiInputTextFlags_EnterReturnsTrue);
    const bool nameChangedAndFinished = ImGui::IsItemDeactivatedAfterEdit();
    if (nameEnterPressed || nameChangedAndFinished) {
        settings.clientName = clientNameInput;
        settings.saveToFile();
    }

    ImGui::SameLine();
    if (ImGui::Button("Settings", ImVec2(settingsButtonWidth, 0.0f))) {
        settingsSidebarOpen = !settingsSidebarOpen;
    }

    ImGui::Separator();
    ImGui::BeginChild("AvailableBoards", ImVec2(0.0f, 0.0f), false);
    if (availableBoards.empty()) {
        ImGui::Text("No boards are available.");
    }

    const float cardSpacing = ImGui::GetStyle().ItemSpacing.x;
    const float minimumCardWidth = 260.0f;
    const float availableWidth = ImGui::GetContentRegionAvail().x;
    const int columnCount = std::max(1, static_cast<int>((availableWidth + cardSpacing) /
                                                          (minimumCardWidth + cardSpacing)));
    if (ImGui::BeginTable("BoardGrid", columnCount,
                          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableNextRow();
        std::vector<const BoardList::value_type*> sortedBoards;
        for (const auto& entry : availableBoards) {
            sortedBoards.push_back(&entry);
        }
        std::sort(sortedBoards.begin(), sortedBoards.end(), [](const BoardList::value_type* left,
                                                               const BoardList::value_type* right) {
            const std::string& leftEditedAt = left->second.lastEditedAt;
            const std::string& rightEditedAt = right->second.lastEditedAt;
            if (leftEditedAt.empty() != rightEditedAt.empty()) {
                return !leftEditedAt.empty();
            }
            if (leftEditedAt != rightEditedAt) {
                return leftEditedAt > rightEditedAt;
            }
            return left->first < right->first;
        });

        for (const BoardList::value_type* entry : sortedBoards) {
            const std::string& boardName = entry->first;
            const BoardInfo& boardInfo = entry->second;
            ImGui::TableNextColumn();
            const Color boardTextColor = ThemeUtils::getTextColor(boardInfo.theme.cardColor);
            const Color buttonTextColor = ThemeUtils::getTextColor(boardInfo.theme.accentColor);
            const Color deleteButtonTextColor = ThemeUtils::getTextColor(boardInfo.theme.connectorColor);
            const std::string editedAtLabel = "Edited At: " +
                (boardInfo.lastEditedAt.empty() ? "Unknown" : boardInfo.lastEditedAt);
            const std::string createdAtLabel = "Created At: " +
                (boardInfo.createdAt.empty() ? "Unknown" : boardInfo.createdAt);
            const ImGuiStyle& style = ImGui::GetStyle();
            const float cardWidth = ImGui::GetContentRegionAvail().x;
            const float textWidth = std::max(1.0f, cardWidth - style.WindowPadding.x * 2.0f -
                                                       style.ChildBorderSize * 2.0f);
            const std::string boardNameLabel = makeBoardNameLabel(boardName, textWidth);
            const float cardHeight = style.WindowPadding.y * 2.0f +
                ImGui::GetTextLineHeight() +
                ImGui::GetTextLineHeight() +
                ImGui::CalcTextSize(editedAtLabel.c_str(), nullptr, false, textWidth).y +
                ImGui::CalcTextSize(createdAtLabel.c_str(), nullptr, false, textWidth).y +
                ImGui::GetFrameHeight() * 2.0f + style.ItemSpacing.y * 6.0f + 3.0f;
            ImGui::PushID(static_cast<int>(boardInfo.boardID));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, colorToImVec4(boardInfo.theme.cardColor));
            ImGui::PushStyleColor(ImGuiCol_Border, colorToImVec4(ThemeUtils::getCardBorder(boardInfo.theme.cardColor)));
            ImGui::PushStyleColor(ImGuiCol_Text, colorToImVec4(boardTextColor));
            ImGui::BeginChild("BoardCard", ImVec2(0.0f, cardHeight), true);
            ImGui::TextUnformatted(boardNameLabel.c_str());
            ImGui::Text("Board ID: %u", boardInfo.boardID);
            ImGui::TextWrapped("%s", editedAtLabel.c_str());
            ImGui::TextWrapped("%s", createdAtLabel.c_str());
            ImGui::PushStyleColor(ImGuiCol_Button, colorToImVec4(boardInfo.theme.accentColor));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colorToImVec4(ThemeUtils::shift(boardInfo.theme.accentColor, 15, 15, 15)));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, colorToImVec4(ThemeUtils::shift(boardInfo.theme.accentColor, -15, -15, -15)));
            ImGui::PushStyleColor(ImGuiCol_Text, colorToImVec4(buttonTextColor));
            if (ImGui::Button("Join Board", ImVec2(-1.0f, 0.0f))) {
                commandHandler.handle(JoinBoardCommand{boardInfo.boardID});
            }
            ImGui::PopStyleColor(4);
            ImGui::PushStyleColor(ImGuiCol_Button, colorToImVec4(boardInfo.theme.connectorColor));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colorToImVec4(ThemeUtils::shift(boardInfo.theme.connectorColor, 15, 15, 15)));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, colorToImVec4(ThemeUtils::shift(boardInfo.theme.connectorColor, -15, -15, -15)));
            ImGui::PushStyleColor(ImGuiCol_Text, colorToImVec4(deleteButtonTextColor));
            ImGui::BeginDisabled(boardInfo.role != BoardRole::Owner);
            if (ImGui::Button("Delete Board", ImVec2(-1.0f, 0.0f))) {
                pendingDeleteBoardID = boardInfo.boardID;
                pendingDeleteBoardName = boardName;
                openDeleteBoardPopup = true;
            }
            ImGui::EndDisabled();
            ImGui::PopStyleColor(4);
            ImGui::EndChild();
            ImGui::PopStyleColor(3);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    if (openDeleteBoardPopup) {
        ImGui::OpenPopup("Delete Board");
        openDeleteBoardPopup = false;
    }

    if (ImGui::BeginPopupModal("Delete Board", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::Text("Delete board \"%s\"?", pendingDeleteBoardName.c_str());
        ImGui::Text("This cannot be undone.");
        ImGui::Text("Boards with connected clients cannot be deleted.");
        ImGui::PopStyleColor();
        if (ImGui::Button("Delete")) {
            commandHandler.handle(DeleteBoardCommand{pendingDeleteBoardID});
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// Draws and saves client settings in a sidebar on the right side of the screen
void ClientRenderer::drawSettingsSidebar(Settings& settings) {
    const float sidebarWidth = 320.0f;
    const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(displaySize.x - sidebarWidth, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(sidebarWidth, displaySize.y), ImGuiCond_Always);

    if (ImGui::Begin("Settings", &settingsSidebarOpen,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
        const Color currentSelectionColor = getSelectionColor(settings);
        if (drawColorSwatchRow("Selection highlight color:", "##SelectionColor", currentSelectionColor)) {
            pendingSelectionColor = colorToImVec4(currentSelectionColor);
            ImGui::OpenPopup("SelectionColorPicker");
        }
        Settings defaultSettings;
        const ColorPickerResult pickerResult = drawColorPickerPopup(
            "SelectionColorPicker", pendingSelectionColor, getSelectionColor(defaultSettings));
        if (pickerResult.confirmed) {
            const Color confirmedColor = colorFromImVec4(pendingSelectionColor);
            settings.selectionColor = {
                confirmedColor.r, confirmedColor.g, confirmedColor.b, confirmedColor.a
            };
            settings.saveToFile();
        }

        ImGui::Separator();
        ImGui::TextUnformatted("Default card width:");
        float cardWidth = settings.defaultCardWidth;
        ImGui::SetNextItemWidth(-1.0f);
        const bool cardWidthChanged = ImGui::InputFloat("##DefaultCardWidth", &cardWidth, 1.0f, 10.0f, "%.1f");
        const bool cardWidthFinished = ImGui::IsItemDeactivatedAfterEdit();
        if (cardWidthChanged) settings.defaultCardWidth = cardWidth;
        if (cardWidthFinished) {
            settings.defaultCardWidth = std::clamp(cardWidth, kMinCardSize, kMaxCardSize);
            settings.saveToFile();
        }

        ImGui::TextUnformatted("Default card height:");
        float cardHeight = settings.defaultCardHeight;
        ImGui::SetNextItemWidth(-1.0f);
        const bool cardHeightChanged = ImGui::InputFloat("##DefaultCardHeight", &cardHeight, 1.0f, 10.0f, "%.1f");
        const bool cardHeightFinished = ImGui::IsItemDeactivatedAfterEdit();
        if (cardHeightChanged) settings.defaultCardHeight = cardHeight;
        if (cardHeightFinished) {
            settings.defaultCardHeight = std::clamp(cardHeight, kMinCardSize, kMaxCardSize);
            settings.saveToFile();
        }

        ImGui::TextUnformatted("Default connector thickness:");
        float connectorThickness = settings.defaultConnectorThickness;
        ImGui::SetNextItemWidth(-1.0f);
        const bool connectorThicknessChanged = ImGui::InputFloat(
            "##DefaultConnectorThickness", &connectorThickness, 0.1f, 1.0f, "%.1f");
        const bool connectorThicknessFinished = ImGui::IsItemDeactivatedAfterEdit();
        if (connectorThicknessChanged) settings.defaultConnectorThickness = connectorThickness;
        if (connectorThicknessFinished) {
            settings.defaultConnectorThickness = std::clamp(connectorThickness, 0.1f, 1000.0f);
            settings.saveToFile();
        }
    }
    ImGui::End();
}

// Adds dropped file paths to the renderer for the next input update
void ClientRenderer::onFilesDropped(GLFWwindow* droppedWindow, int pathCount, const char* paths[]) {
    auto* renderer = static_cast<ClientRenderer*>(glfwGetWindowUserPointer(droppedWindow));
    if (!renderer) {
        return;
    }
    for (int i = 0; i < pathCount; ++i) {
        if (paths[i]) {
            renderer->droppedPaths.emplace_back(paths[i]);
        }
    }
}

void ClientRenderer::processDroppedFiles(const BoardState& board, BoardCommandHandler& commandHandler) {
    if (droppedPaths.empty()) return;

    std::vector<std::string> paths;
    paths.swap(droppedPaths);
    dropPreviewCardID = 0;

    auto cardIt = board.cards.find(hoveredCardID);
    if (hoveredCardID == 0 || cardIt == board.cards.end()) {
        cerr << "[WARNING] Drop an image onto a card to attach it.\n";
        return;
    }

    for (const std::string& droppedPath : paths) {
        std::string error;
        const std::string imageSource = ClientImageCache::sourceFromDrop(droppedPath, error);
        if (imageSource.empty()) {
            cerr << "[WARNING] Could not attach '" << droppedPath << "': " << error << "\n";
            continue;
        }

        commandHandler.handle(SetCardImageCommand{cardIt->second.cardID, imageSource});
        dropPreviewCardID = cardIt->second.cardID;
        return;
    }
}

void ClientRenderer::drawImageTexture(ImDrawList* drawList, GLuint texture, ImVec2 min, ImVec2 max) const {
    if (texture != 0) {
        drawList->AddImage(static_cast<ImTextureID>(texture), min, max);
    }
}

void ClientRenderer::handleInput(const BoardState& board, BoardCommandHandler& commandHandler, ImVec2 boardCenter, bool hovered) {
    // Camera panning + zoom
    handleCameraControls(hovered);

    // Remember if a card was being moved or resized so releasing outside the card keeps the selection
    bool wasMovingOrResizing = draggedCardID != 0 || resizingCardID != 0;

    // Keep the local geometry visible until the server confirms the change
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && geometryPreviewCardID != 0) {
        if (resizingCardID != 0) {
            geometryPreview = applyCardResize(geometryPreview, ImGui::GetIO().MouseDelta);
        } else if (draggedCardID != 0) {
            geometryPreview.x += ImGui::GetIO().MouseDelta.x / camera.zoom;
            geometryPreview.y += ImGui::GetIO().MouseDelta.y / camera.zoom;
        }

        if (board.cards.find(geometryPreviewCardID) != board.cards.end()) {
            const SetCardGeometryCommand command{
                geometryPreviewCardID,
                geometryPreview.x,
                geometryPreview.y,
                geometryPreview.width,
                geometryPreview.height};
            previewChange(command);
            commandHandler.handle(command);
        }
        draggedCardID = 0;
        resizingCardID = 0;
        geometryPreviewCardID = 0;
        activeResizeHandle = ResizeHandle::None;
    }

    uint32_t hoveredCardID = submitCardHitboxes(board, commandHandler, boardCenter);
    this->hoveredCardID = hoveredCardID;

    uint32_t hoveredConnectorID = 0;
    if (hoveredCardID == 0) {
        hoveredConnectorID = hitTestConnector(board, ImGui::GetIO().MousePos, boardCenter);
    }

    // Empty board space is only "background" when no object sits under the cursor
    bool backgroundHovered = hovered && hoveredCardID == 0 && hoveredConnectorID == 0;
    bool canStartBackgroundSelection = backgroundHovered && !wasMovingOrResizing &&
        draggedCardID == 0 && resizingCardID == 0;

    // Update the current selection (panning + zooming never clear it)
    handleObjectSelection(hoveredCardID, hoveredConnectorID, canStartBackgroundSelection);
    updateSelectionSelection(board, boardCenter, canStartBackgroundSelection);

    // Double clicking an object opens its editing sidebar for that object
    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        if (hoveredCardID != 0) {
            setSelection({ MenuContextType::Card, hoveredCardID });
            selectionSidebarOpen = true;
        } else if (hoveredConnectorID != 0) {
            setSelection({ MenuContextType::Connector, hoveredConnectorID });
            selectionSidebarOpen = true;
        }
    }

    // Right click without dragging opens the context menu for whatever is under the cursor
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !isRightDragging && hovered) {
        // Convert screen coordinates to world space
        contextMenuWorldPos = screenToWorld(ImGui::GetIO().MousePos, boardCenter);

        // Set context based on what was hit
        if (hoveredCardID != 0) {
            currentMenuTarget = selectedObjects.size() > 1 && isSelected(MenuContextType::Card, hoveredCardID)
                ? ContextMenuTarget{ MenuContextType::MultipleSelection, 0 }
                : ContextMenuTarget{ MenuContextType::Card, hoveredCardID };
        } else if (hoveredConnectorID != 0) {
            currentMenuTarget = selectedObjects.size() > 1 && isSelected(MenuContextType::Connector, hoveredConnectorID)
                ? ContextMenuTarget{ MenuContextType::MultipleSelection, 0 }
                : ContextMenuTarget{ MenuContextType::Connector, hoveredConnectorID };
        } else {
            currentMenuTarget = { MenuContextType::Background, 0 };
        }

        ImGui::OpenPopup("BoardContextMenu");
    }

    // Reset drag tracking state when the button is released
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
        isRightDragging = false;
    }

    // Process context menu logic
    handleContextMenu(board, commandHandler, currentMenuTarget);

    // Keyboard shortcut handler
    handleKeyboardShortcuts(commandHandler);

    // Clear a selection that points at an object which no longer exists
    syncSelection(board);

    // Connection (link drawing) mode
    handleConnectingMode(board, commandHandler, hoveredCardID);
}

void ClientRenderer::handleCameraControls(bool hovered) {
    // Board Panning (Middle Mouse always, Right Mouse if dragged)
    // dragThreshold represents number of pixels required for movement to be considered a drag when right clicking
    float dragThreshold = 3.0f;
    bool isMiddleDragging = ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f);
    bool isRightDragActive = ImGui::IsMouseDragging(ImGuiMouseButton_Right, dragThreshold);

    if (isRightDragActive) {
        isRightDragging = true;
    }

    if (isMiddleDragging || isRightDragging) {
        ImVec2 delta = ImGui::GetIO().MouseDelta;
        camera.x -= delta.x / camera.zoom;
        camera.y -= delta.y / camera.zoom;
    }

    // Zoom with scroll wheel
    if (hovered) {
        float wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0.0f) {
            camera.zoom += wheel * 0.1f;
            if (camera.zoom < 0.2f) camera.zoom = 0.2f;
            if (camera.zoom > 3.0f) camera.zoom = 3.0f;
        }
    }
}

uint32_t ClientRenderer::submitCardHitboxes(const BoardState& board, BoardCommandHandler& commandHandler, ImVec2 boardCenter) {
    uint32_t hoveredCardID = 0;

    // A click on a resize handle of the selected card starts a resize, even on the part outside the card
    if (!isConnecting && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && selection.type == MenuContextType::Card) {
        auto it = board.cards.find(selection.targetID);
        if (it != board.cards.end()) {
            CardGeometry geometry = geometryForCard(it->second);
            ResizeHandle handle = hitTestResizeHandle(geometry, ImGui::GetIO().MousePos, boardCenter);
            if (handle != ResizeHandle::None) {
                resizingCardID = selection.targetID;
                activeResizeHandle = handle;
                geometryPreviewCardID = resizingCardID;
                geometryPreview = geometry;
                commandHandler.handle(BringCardToFrontCommand{resizingCardID});
            }
        }
    }

    for (uint32_t cardID : board.getCardIDsInZOrder()) {
        if (isPendingDelete(MenuContextType::Card, cardID)) {
            continue;
        }
        auto cardIt = board.cards.find(cardID);
        if (cardIt == board.cards.end()) {
            continue;
        }
        const Card& card = cardIt->second;
        const CardGeometry geometry = geometryForCard(card);
        ImVec2 screenPos = worldToScreen(geometry.x, geometry.y, boardCenter);
        ImVec2 screenSize(geometry.width * camera.zoom, geometry.height * camera.zoom);
        if (screenSize.x <= 0.0f || screenSize.y <= 0.0f) {
            continue;
        }

        ImGui::PushID(static_cast<int>(card.cardID));
        ImGui::SetCursorScreenPos(screenPos);
        ImGui::SetNextItemAllowOverlap();
        ImGui::InvisibleButton("##cardHitbox", screenSize, ImGuiButtonFlags_MouseButtonLeft);

        if (ImGui::IsItemHovered()) {
            hoveredCardID = card.cardID;
        }

        // A left click on a card grabs it for dragging (only one card at a time)
        if (!isConnecting && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (draggedCardID == 0 && resizingCardID == 0) {
                draggedCardID = card.cardID;
                geometryPreviewCardID = draggedCardID;
                geometryPreview = geometry;
                commandHandler.handle(BringCardToFrontCommand{draggedCardID});
            }
            setSelection({ MenuContextType::Card, card.cardID });
        }
        ImGui::PopID();
    }

    // Resize the grabbed card, anchoring the opposite edge
    if (geometryPreviewCardID != 0 && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        if (resizingCardID != 0) {
            geometryPreview = applyCardResize(geometryPreview, ImGui::GetIO().MouseDelta);
        } else if (draggedCardID != 0) {
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            geometryPreview.x += delta.x / camera.zoom;
            geometryPreview.y += delta.y / camera.zoom;
        }
    }

    return hoveredCardID;
}

ClientRenderer::CardGeometry ClientRenderer::geometryForCard(const Card& card) const {
    if (geometryPreviewCardID == card.cardID) {
        return geometryPreview;
    }
    for (auto changeIt = pendingChangePreviews.rbegin(); changeIt != pendingChangePreviews.rend(); ++changeIt) {
        const SetCardGeometryCommand* geometry = std::get_if<SetCardGeometryCommand>(&*changeIt);
        if (geometry != nullptr && geometry->cardID == card.cardID) {
            return {geometry->x, geometry->y, geometry->width, geometry->height};
        }
    }
    return {card.x, card.y, card.width, card.height};
}

// Finds which resize handle (if any) sits under the mouse for a given card (screen scale adjusted)
ResizeHandle ClientRenderer::hitTestResizeHandle(const CardGeometry& geometry, ImVec2 mousePos, ImVec2 boardCenter) const {
    ImVec2 p0 = worldToScreen(geometry.x, geometry.y, boardCenter);
    ImVec2 p1 = worldToScreen(geometry.x + geometry.width, geometry.y + geometry.height, boardCenter);

    float half = kResizeHandleSize * 0.5f;
    float left = p0.x, top = p0.y;
    float right = p1.x, bottom = p1.y;
    float midX = (left + right) * 0.5f;
    float midY = (top + bottom) * 0.5f;

    // Corners take priority over edges when zones overlap
    auto nearCorner = [&](float hx, float hy) {
        return fabsf(mousePos.x - hx) <= half && fabsf(mousePos.y - hy) <= half;
    };

    auto inRect = [&](float rMinX, float rMinY, float rMaxX, float rMaxY) {
        return mousePos.x >= rMinX && mousePos.x <= rMaxX && mousePos.y >= rMinY && mousePos.y <= rMaxY;
    };
    float halfLen = kResizeSideHandleLength * 0.5f;

    if (nearCorner(left, top)) return ResizeHandle::NW;
    if (nearCorner(right, top)) return ResizeHandle::NE;
    if (nearCorner(left, bottom)) return ResizeHandle::SW;
    if (nearCorner(right, bottom)) return ResizeHandle::SE;

    // North/South edges
    if (inRect(midX - halfLen, top - half, midX + halfLen, top + half))    return ResizeHandle::N;
    if (inRect(midX - halfLen, bottom - half, midX + halfLen, bottom + half)) return ResizeHandle::S;
    // West/East edges
    if (inRect(left - half, midY - halfLen, left + half, midY + halfLen))    return ResizeHandle::W;
    if (inRect(right - half, midY - halfLen, right + half, midY + halfLen))  return ResizeHandle::E;

    return ResizeHandle::None;
}

// Resizes a card by the mouse delta, anchoring the edge opposite the grabbed handle.
ClientRenderer::CardGeometry ClientRenderer::applyCardResize(const CardGeometry& geometry, ImVec2 mouseDelta) const {
    float dx = mouseDelta.x / camera.zoom;
    float dy = mouseDelta.y / camera.zoom;

    float left = geometry.x;
    float top = geometry.y;
    float right = geometry.x + geometry.width;
    float bottom = geometry.y + geometry.height;

    switch (activeResizeHandle) {
        case ResizeHandle::NW:
            left += dx;
            top += dy;
            break;
        case ResizeHandle::N:
            top += dy;
            break;
        case ResizeHandle::NE:
            right += dx;
            top += dy;
            break;
        case ResizeHandle::E:
            right += dx;
            break;
        case ResizeHandle::SE:
            right += dx;
            bottom += dy;
            break;
        case ResizeHandle::S:
            bottom += dy;
            break;
        case ResizeHandle::SW:
            left += dx;
            bottom += dy;
            break;
        case ResizeHandle::W:
            left += dx;
            break;
        default:
            return geometry;
    }

    // Clamp the moving edge to keep the card within the valid size range
    if (right - left < kMinCardSize) {
        if (activeResizeHandle == ResizeHandle::W || activeResizeHandle == ResizeHandle::NW || activeResizeHandle == ResizeHandle::SW)
            left = right - kMinCardSize;
        else
            right = left + kMinCardSize;
    } else if (right - left > kMaxCardSize) {
        if (activeResizeHandle == ResizeHandle::W || activeResizeHandle == ResizeHandle::NW || activeResizeHandle == ResizeHandle::SW)
            left = right - kMaxCardSize;
        else
            right = left + kMaxCardSize;
    }

    if (bottom - top < kMinCardSize) {
        if (activeResizeHandle == ResizeHandle::N || activeResizeHandle == ResizeHandle::NW || activeResizeHandle == ResizeHandle::NE)
            top = bottom - kMinCardSize;
        else
            bottom = top + kMinCardSize;
    } else if (bottom - top > kMaxCardSize) {
        if (activeResizeHandle == ResizeHandle::N || activeResizeHandle == ResizeHandle::NW || activeResizeHandle == ResizeHandle::NE)
            top = bottom - kMaxCardSize;
        else
            bottom = top + kMaxCardSize;
    }

    return {left, top, right - left, bottom - top};
}

// Draws the resize handles and sets the matching cursor for a card
void ClientRenderer::drawResizeHandles(ImDrawList* draw_list, const CardGeometry& geometry, const BoardTheme& theme, ImVec2 boardCenter) {
    ImVec2 p0 = worldToScreen(geometry.x, geometry.y, boardCenter);
    ImVec2 p1 = worldToScreen(geometry.x + geometry.width, geometry.y + geometry.height, boardCenter);

    float half = kResizeHandleSize * 0.5f;
    float left = p0.x, top = p0.y;
    float right = p1.x, bottom = p1.y;
    float midX = (left + right) * 0.5f;
    float midY = (top + bottom) * 0.5f;

    // All handles use the theme's importantElements color
    uint32_t handleCol = ThemeUtils::toImColor(theme.importantElements);

    // Corners are square
    struct HandlePoint { float x, y; };
    HandlePoint corners[4] = {
        {left, top}, {right, top}, {left, bottom}, {right, bottom}
    };
    for (const auto& h : corners) {
        draw_list->AddRectFilled(
            ImVec2(h.x - half, h.y - half),
            ImVec2(h.x + half, h.y + half),
            handleCol, 2.0f);
    }

    // Side handles are rectangular and 4x longer than a corner
    float halfLen = kResizeSideHandleLength * 0.5f;

    // North/South resize handles
    draw_list->AddRectFilled(ImVec2(midX - halfLen, top - half), ImVec2(midX + halfLen, top + half), handleCol, 2.0f);
    draw_list->AddRectFilled(ImVec2(midX - halfLen, bottom - half), ImVec2(midX + halfLen, bottom + half), handleCol, 2.0f);
    // West/East resize handles
    draw_list->AddRectFilled(ImVec2(left - half, midY - halfLen), ImVec2(left + half, midY + halfLen), handleCol, 2.0f);
    draw_list->AddRectFilled(ImVec2(right - half, midY - halfLen), ImVec2(right + half, midY + halfLen), handleCol, 2.0f);

    // Cursor parity with resize handles
    ResizeHandle hovered = hitTestResizeHandle(geometry, ImGui::GetIO().MousePos, boardCenter);
    switch (hovered) {
        case ResizeHandle::N:
        case ResizeHandle::S:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            break;
        case ResizeHandle::E:
        case ResizeHandle::W:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            break;
        case ResizeHandle::NE:
        case ResizeHandle::SW:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
            break;
        case ResizeHandle::NW:
        case ResizeHandle::SE:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
            break;
        default:
            break;
    }
}

uint32_t ClientRenderer::hitTestConnector(const BoardState& localBoard, ImVec2 screenPos, ImVec2 boardCenter) const {
    // Keep a small screen-space padding so thin connectors stay clickable, then
    // grow the hit area with the connector's on-screen thickness.
    const float hitPadding = 6.0f;
    uint32_t bestConnectorID = 0;
    float bestDistance = 1e30f;

    for (const auto& [id, conn] : localBoard.connectors) {
        if (isPendingDelete(MenuContextType::Connector, conn.connectorID) ||
            isPendingDelete(MenuContextType::Card, conn.sourceCardID) ||
            isPendingDelete(MenuContextType::Card, conn.targetCardID)) {
            continue;
        }
        auto srcIt = localBoard.cards.find(conn.sourceCardID);
        auto tgtIt = localBoard.cards.find(conn.targetCardID);
        if (srcIt == localBoard.cards.end() || tgtIt == localBoard.cards.end()) {
            continue;
        }

        const Card& src = srcIt->second;
        const Card& tgt = tgtIt->second;
        const CardGeometry srcGeometry = geometryForCard(src);
        const CardGeometry tgtGeometry = geometryForCard(tgt);

        ImVec2 srcCenter = worldToScreen(srcGeometry.x + srcGeometry.width / 2.0f, srcGeometry.y + srcGeometry.height / 2.0f, boardCenter);
        ImVec2 tgtCenter = worldToScreen(tgtGeometry.x + tgtGeometry.width / 2.0f, tgtGeometry.y + tgtGeometry.height / 2.0f, boardCenter);

        float halfWidth = conn.thickness * camera.zoom * 0.5f + hitPadding;
        float distance = distanceToSegment(screenPos, srcCenter, tgtCenter);
        if (distance <= halfWidth && distance < bestDistance) {
            bestDistance = distance;
            bestConnectorID = conn.connectorID;
        }
    }

    return bestConnectorID;
}

float ClientRenderer::distanceToSegment(ImVec2 point, ImVec2 a, ImVec2 b) const {
    ImVec2 segment(b.x - a.x, b.y - a.y);
    ImVec2 toPoint(point.x - a.x, point.y - a.y);

    // Project the point onto the segment, clamped to the [a, b] range
    float lengthSq = segment.x * segment.x + segment.y * segment.y;
    float t = (lengthSq > 0.0f) ? ((toPoint.x * segment.x + toPoint.y * segment.y) / lengthSq) : 0.0f;
    t = (t < 0.0f) ? 0.0f : (t > 1.0f ? 1.0f : t);

    ImVec2 projection(a.x + segment.x * t, a.y + segment.y * t);
    float dx = point.x - projection.x;
    float dy = point.y - projection.y;
    return sqrtf(dx * dx + dy * dy);
}

void ClientRenderer::handleObjectSelection(uint32_t hoveredCardID, uint32_t hoveredConnectorID, bool backgroundHovered) {
    // Selection is committed on release so right/middle panning drags never clear it
    bool leftClick = ImGui::IsMouseReleased(ImGuiMouseButton_Left) && !isConnecting;
    bool rightClick = ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !isRightDragging;
    if (!leftClick && !rightClick) {
        return;
    }

    if (hoveredCardID != 0) {
        if (!(rightClick && selectedObjects.size() > 1 && isSelected(MenuContextType::Card, hoveredCardID))) {
            setSelection({ MenuContextType::Card, hoveredCardID });
        }
    } else if (hoveredConnectorID != 0) {
        if (!(rightClick && selectedObjects.size() > 1 && isSelected(MenuContextType::Connector, hoveredConnectorID))) {
            setSelection({ MenuContextType::Connector, hoveredConnectorID });
        }
    } else if (backgroundHovered) {
        setSelection({ MenuContextType::Background, 0 });
    }
}

void ClientRenderer::setSelection(const ContextMenuTarget& target) {
    selection = target;
    selectedObjects.clear();
    if (target.type == MenuContextType::Card || target.type == MenuContextType::Connector) {
        selectedObjects.push_back(target);
    }
}

void ClientRenderer::setMultipleSelection(const std::vector<ContextMenuTarget>& targets) {
    selectionSidebarOpen = false;
    selectedObjects.clear();
    selectedObjects.reserve(targets.size());

    for (const ContextMenuTarget& target : targets) {
        if (target.type != MenuContextType::Card && target.type != MenuContextType::Connector) {
            continue;
        }

        bool alreadySelected = false;
        for (const ContextMenuTarget& selected : selectedObjects) {
            if (selected.type == target.type && selected.targetID == target.targetID) {
                alreadySelected = true;
                break;
            }
        }
        if (!alreadySelected) {
            selectedObjects.push_back(target);
        }
    }

    if (selectedObjects.empty()) {
        selection = { MenuContextType::Background, 0 };
    } else if (selectedObjects.size() == 1) {
        selection = selectedObjects.front();
    } else {
        selection = { MenuContextType::MultipleSelection, 0 };
    }
}

void ClientRenderer::updateSelectionSelection(const BoardState& board, ImVec2 boardCenter, bool backgroundHovered) {
    const ImVec2 mousePos = ImGui::GetIO().MousePos;

    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && backgroundHovered && !isConnecting) {
        isSelectionSelecting = true;
        selectionHasMoved = false;
        selectionStart = mousePos;
        selectionEnd = mousePos;
    }

    if (!isSelectionSelecting) {
        return;
    }

    if (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        selectionEnd = mousePos;
        const float dx = selectionEnd.x - selectionStart.x;
        const float dy = selectionEnd.y - selectionStart.y;
        if (dx * dx + dy * dy >= kSelectionDragThreshold * kSelectionDragThreshold) {
            selectionHasMoved = true;
        }
    }

    if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        return;
    }

    if (selectionHasMoved) {
        selectObjectsInSelection(board, boardCenter);
    } else {
        setSelection({ MenuContextType::Background, 0 });
    }
    isSelectionSelecting = false;
    selectionHasMoved = false;
}

void ClientRenderer::selectObjectsInSelection(const BoardState& localBoard, ImVec2 boardCenter) {
    const ImVec2 selectionMin(
        (selectionStart.x < selectionEnd.x) ? selectionStart.x : selectionEnd.x,
        (selectionStart.y < selectionEnd.y) ? selectionStart.y : selectionEnd.y);
    const ImVec2 selectionMax(
        (selectionStart.x > selectionEnd.x) ? selectionStart.x : selectionEnd.x,
        (selectionStart.y > selectionEnd.y) ? selectionStart.y : selectionEnd.y);
    std::vector<ContextMenuTarget> targets;

    for (uint32_t id : localBoard.getCardIDsInZOrder()) {
        if (isPendingDelete(MenuContextType::Card, id)) {
            continue;
        }
        const auto cardIt = localBoard.cards.find(id);
        if (cardIt == localBoard.cards.end()) {
            continue;
        }
        const Card& card = cardIt->second;
        const CardGeometry geometry = geometryForCard(card);
        const ImVec2 cardMin = worldToScreen(geometry.x, geometry.y, boardCenter);
        const ImVec2 cardMax = worldToScreen(geometry.x + geometry.width, geometry.y + geometry.height, boardCenter);
        if (rectanglesOverlap(selectionMin, selectionMax, cardMin, cardMax)) {
            targets.push_back({ MenuContextType::Card, id });
        }
    }

    for (const auto& [id, connector] : localBoard.connectors) {
        if (isPendingDelete(MenuContextType::Connector, connector.connectorID) ||
            isPendingDelete(MenuContextType::Card, connector.sourceCardID) ||
            isPendingDelete(MenuContextType::Card, connector.targetCardID)) {
            continue;
        }
        const auto srcIt = localBoard.cards.find(connector.sourceCardID);
        const auto tgtIt = localBoard.cards.find(connector.targetCardID);
        if (srcIt == localBoard.cards.end() || tgtIt == localBoard.cards.end()) {
            continue;
        }

        const Card& source = srcIt->second;
        const Card& target = tgtIt->second;
        const CardGeometry sourceGeometry = geometryForCard(source);
        const CardGeometry targetGeometry = geometryForCard(target);
        const ImVec2 sourceCenter = worldToScreen(
            sourceGeometry.x + sourceGeometry.width / 2.0f,
            sourceGeometry.y + sourceGeometry.height / 2.0f, boardCenter);
        const ImVec2 targetCenter = worldToScreen(
            targetGeometry.x + targetGeometry.width / 2.0f,
            targetGeometry.y + targetGeometry.height / 2.0f, boardCenter);
        const float padding = connector.thickness * camera.zoom * 0.5f;
        const ImVec2 paddedMin(selectionMin.x - padding, selectionMin.y - padding);
        const ImVec2 paddedMax(selectionMax.x + padding, selectionMax.y + padding);
        if (segmentIntersectsRectangle(sourceCenter, targetCenter, paddedMin, paddedMax)) {
            targets.push_back({ MenuContextType::Connector, id });
        }
    }

    setMultipleSelection(targets);
}

void ClientRenderer::deleteSelectedObjects(BoardCommandHandler& commandHandler) {
    std::vector<BoardObjectRef> objects;
    objects.reserve(selectedObjects.size());
    for (const ContextMenuTarget& target : selectedObjects) {
        if (target.type == MenuContextType::Card) {
            objects.push_back({BoardObjectRef::Kind::Card, target.targetID});
        } else if (target.type == MenuContextType::Connector) {
            objects.push_back({BoardObjectRef::Kind::Connector, target.targetID});
        }
    }
    if (!objects.empty()) {
        const DeleteObjectsCommand command{objects};
        previewChange(command);
        commandHandler.handle(command);
    }

    setSelection({ MenuContextType::Background, 0 });
    selectionSidebarOpen = false;
}

void ClientRenderer::handleConnectingMode(const BoardState& board, BoardCommandHandler& commandHandler, uint32_t hoveredCardID) {
    if (!isConnecting) {
        return;
    }

    // Error detection for deleted source card
    if (board.cards.find(connectingSourceCardID) == board.cards.end()) {
        isConnecting = false;
    }
    // Cancel if user hits escape key
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        isConnecting = false;
    }
    // Left click on a card creates the connector and exits connecting mode
    else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hoveredCardID != 0) {
        // Leave on success so user can select another target after invalid
        if (board.cards.find(hoveredCardID) != board.cards.end() &&
            !board.connectorExistsBetween(connectingSourceCardID, hoveredCardID)) {
            const CreateConnectorCommand command{connectingSourceCardID, hoveredCardID,
                                                  board.user_settings.defaultConnectorThickness};
            previewChange(command);
            commandHandler.handle(command);
            isConnecting = false;
        }
    }
}

// Deletes whichever object is currently selected when the Delete key is pressed
void ClientRenderer::handleKeyboardShortcuts(BoardCommandHandler& commandHandler) {
    // Skip shortcuts while a text field has keyboard focus
    if (ImGui::GetIO().WantTextInput) {
        return;
    }

    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) {
        if (!selectedObjects.empty()) {
            deleteSelectedObjects(commandHandler);
        }
    }
}

bool ClientRenderer::isSelected(MenuContextType type, uint32_t id) const {
    for (const ContextMenuTarget& selected : selectedObjects) {
        if (selected.type == type && selected.targetID == id) {
            return true;
        }
    }
    return false;
}

// Checks whether an object is waiting for server confirmation of deletion
bool ClientRenderer::isPendingDelete(MenuContextType type, uint32_t id) const {
    for (const BoardCommand& change : pendingChangePreviews) {
        if (type == MenuContextType::Card) {
            const DeleteCardCommand* card = std::get_if<DeleteCardCommand>(&change);
            if (card != nullptr && card->cardID == id) {
                return true;
            }
        } else if (type == MenuContextType::Connector) {
            const DeleteConnectorCommand* connector = std::get_if<DeleteConnectorCommand>(&change);
            if (connector != nullptr && connector->connectorID == id) {
                return true;
            }
        }

        const DeleteObjectsCommand* objects = std::get_if<DeleteObjectsCommand>(&change);
        if (objects != nullptr) {
            for (const BoardObjectRef& object : objects->objects) {
                const bool isCard = type == MenuContextType::Card && object.kind == BoardObjectRef::Kind::Card;
                const bool isConnector = type == MenuContextType::Connector && object.kind == BoardObjectRef::Kind::Connector;
                if ((isCard || isConnector) && object.id == id) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Checks whether a card has a geometry preview waiting for the server
bool ClientRenderer::hasPendingGeometry(uint32_t cardID) const {
    for (const BoardCommand& change : pendingChangePreviews) {
        const SetCardGeometryCommand* geometry = std::get_if<SetCardGeometryCommand>(&change);
        if (geometry != nullptr && geometry->cardID == cardID) {
            return true;
        }
    }
    return false;
}

void ClientRenderer::syncSelection(const BoardState& localBoard) {
    selectedObjects.erase(
        std::remove_if(selectedObjects.begin(), selectedObjects.end(), [&](const ContextMenuTarget& target) {
            if (target.type == MenuContextType::Card) {
                return localBoard.cards.find(target.targetID) == localBoard.cards.end();
            }
            if (target.type == MenuContextType::Connector) {
                return localBoard.connectors.find(target.targetID) == localBoard.connectors.end();
            }
            return true;
        }),
        selectedObjects.end());

    if (!selectedObjects.empty()) {
        selection = selectedObjects.size() == 1
            ? selectedObjects.front()
            : ContextMenuTarget{ MenuContextType::MultipleSelection, 0 };
    } else if (selection.type == MenuContextType::Card ||
               selection.type == MenuContextType::Connector ||
               selection.type == MenuContextType::MultipleSelection) {
        selection = { MenuContextType::Background, 0 };
    }
}

// Sends packets only when objects enter or leave the local selection
void ClientRenderer::syncObjectSelection(const BoardState& board, BoardCommandHandler& commandHandler) {
    std::vector<ContextMenuTarget> currentSelection;
    if (!showingBoardSelection && board.boardID != 0) {
        currentSelection = selectedObjects;
    }

    const Color selectionColor = getSelectionColor(board.user_settings);
    std::string clientName = board.user_settings.clientName;
    if (clientName.empty()) clientName = "User";

    for (const ContextMenuTarget& previous : reportedSelection) {
        const bool stillSelected = std::any_of(currentSelection.begin(), currentSelection.end(),
            [&](const ContextMenuTarget& current) { return sameSelection(previous, current); });
        if (!stillSelected) {
            const std::string objectType = previous.type == MenuContextType::Card ? "card" : "connector";
            commandHandler.handle(SetObjectSelectionCommand{
                objectType, previous.targetID, false, clientName, selectionColor});
        }
    }

    for (const ContextMenuTarget& current : currentSelection) {
        const bool wasSelected = std::any_of(reportedSelection.begin(), reportedSelection.end(),
            [&](const ContextMenuTarget& previous) { return sameSelection(previous, current); });
        if (!wasSelected) {
            const std::string objectType = current.type == MenuContextType::Card ? "card" : "connector";
            commandHandler.handle(SetObjectSelectionCommand{
                objectType, current.targetID, true, clientName, selectionColor});
        }
    }

    reportedSelection = currentSelection;
}

void ClientRenderer::handleContextMenu(const BoardState& board, BoardCommandHandler& commandHandler, const ContextMenuTarget& context) {
    if (ImGui::BeginPopup("BoardContextMenu")) {

        // Background/general right click menu
        if (context.type == MenuContextType::Background) {
            if (ImGui::MenuItem("Create Card")) {
                float spawnX = contextMenuWorldPos.x;
                float spawnY = contextMenuWorldPos.y;
                commandHandler.handle(CreateCardCommand{spawnX, spawnY, "Enter text...",
                                                       board.user_settings.defaultCardWidth,
                                                       board.user_settings.defaultCardHeight});
            }

            if (ImGui::MenuItem("Edit theme...")) {
                setSelection({ MenuContextType::Theme, 0 });
                selectionSidebarOpen = true;
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Save Board")) {
                commandHandler.handle(SaveBoardCommand{});
            }

            if (ImGui::MenuItem("Save Board As...")) {
                std::snprintf(saveBoardName, sizeof(saveBoardName), "%s", board.boardName.c_str());
                saveBoardNameError = false;
                saveBoardNameErrorMessage.clear();
                saveBoardAsRequestPending = false;
                closeSaveBoardAsPopup = false;
                openSaveBoardAsPopup = true;
            }
        }

        // Card right click menu
        else if (context.type == MenuContextType::Card) {

            // Connection drawing option
            if (ImGui::MenuItem("Connect to...")) {
                isConnecting = true;
                connectingSourceCardID = context.targetID;
            }

            // Delete card option (new options can be expanded under here)
            if (ImGui::MenuItem("Delete Card")) {
                const DeleteCardCommand command{context.targetID};
                previewChange(command);
                commandHandler.handle(command);
            }
        }

        // Connector right click menu
        else if (context.type == MenuContextType::Connector) {

            // Delete connector option (new options can be expanded under here)
            if (ImGui::MenuItem("Delete Connector")) {
                const DeleteConnectorCommand command{context.targetID};
                previewChange(command);
                commandHandler.handle(command);
            }
        }

        // Multi-selection menu. Add future selection-wide actions here.
        else if (context.type == MenuContextType::MultipleSelection) {
            if (ImGui::MenuItem("Delete Selected")) {
                deleteSelectedObjects(commandHandler);
            }
        }

        ImGui::EndPopup();
    }

    if (openSaveBoardAsPopup) {
        ImGui::OpenPopup("Save Board As");
        openSaveBoardAsPopup = false;
    }

    if (ImGui::BeginPopupModal("Save Board As", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (closeSaveBoardAsPopup) {
            closeSaveBoardAsPopup = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::Text("Enter a name for this board:");
        const bool enterPressed = ImGui::InputText("##BoardNameInput", saveBoardName, sizeof(saveBoardName), ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::IsItemEdited()) {
            saveBoardNameError = false;
            saveBoardNameErrorMessage.clear();
        }
        if (saveBoardNameError) {
            ImGui::TextWrapped("%s", saveBoardNameErrorMessage.empty()
                                   ? "Board name cannot be empty."
                                   : saveBoardNameErrorMessage.c_str());
        }

        if (saveBoardAsRequestPending) {
            ImGui::TextUnformatted("Saving board...");
        } else if (ImGui::Button("Save") || enterPressed) {
            const std::string boardName = saveBoardName;
            if (boardName.find_first_not_of(" \t\r\n") == std::string::npos) {
                saveBoardNameError = true;
                saveBoardNameErrorMessage = "Board name cannot be empty.";
            } else {
                saveBoardNameError = false;
                saveBoardNameErrorMessage.clear();
                if (commandHandler.sendSaveBoardAs(boardName)) {
                    saveBoardAsRequestPending = true;
                } else {
                    saveBoardNameError = true;
                    saveBoardNameErrorMessage = "Could not send save request.";
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            saveBoardAsRequestPending = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// Maps a theme color selector to the matching BoardTheme field
ImVec2 ClientRenderer::worldToScreen(float worldX, float worldY, ImVec2 boardCenter) const {
    return ImVec2(
        boardCenter.x + (worldX - camera.x) * camera.zoom,
        boardCenter.y + (worldY - camera.y) * camera.zoom
    );
}

ImVec2 ClientRenderer::screenToWorld(ImVec2 screenPos, ImVec2 boardCenter) const {
    return ImVec2(
        camera.x + (screenPos.x - boardCenter.x) / camera.zoom,
        camera.y + (screenPos.y - boardCenter.y) / camera.zoom
    );
}

void ClientRenderer::drawGrid(ImDrawList* draw_list, const BoardState& board, ImVec2 board_p0, ImVec2 board_p1, ImVec2 boardCenter) {
    Color gridColor = ThemeUtils::getGridLineColor(inspector.displayTheme(board).boardBackgroundColor);
    uint32_t gridColIm = ThemeUtils::toImColor(gridColor);
    float gridSpacingWorld = 50.0f;
    float zoom = camera.zoom;

    float minWorldX = camera.x - (boardCenter.x - board_p0.x) / zoom;
    float maxWorldX = camera.x + (board_p1.x - boardCenter.x) / zoom;
    float minWorldY = camera.y - (boardCenter.y - board_p0.y) / zoom;
    float maxWorldY = camera.y + (board_p1.y - boardCenter.y) / zoom;

    float startWorldX = floorf(minWorldX / gridSpacingWorld) * gridSpacingWorld;
    float startWorldY = floorf(minWorldY / gridSpacingWorld) * gridSpacingWorld;

    for (float wx = startWorldX; wx <= maxWorldX; wx += gridSpacingWorld) {
        float screenX = boardCenter.x + (wx - camera.x) * zoom;
        draw_list->AddLine(ImVec2(screenX, board_p0.y), ImVec2(screenX, board_p1.y), gridColIm, 1.0f);
    }

    for (float wy = startWorldY; wy <= maxWorldY; wy += gridSpacingWorld) {
        float screenY = boardCenter.y + (wy - camera.y) * zoom;
        draw_list->AddLine(ImVec2(board_p0.x, screenY), ImVec2(board_p1.x, screenY), gridColIm, 1.0f);
    }
}

void ClientRenderer::drawConnectors(ImDrawList* draw_list, const BoardState& board, ImVec2 boardCenter) {
    const Color localSelectionColor = getSelectionColor(board.user_settings);
    for (const auto& [id, conn] : board.connectors) {
        if (isPendingDelete(MenuContextType::Connector, conn.connectorID) ||
            isPendingDelete(MenuContextType::Card, conn.sourceCardID) ||
            isPendingDelete(MenuContextType::Card, conn.targetCardID)) {
            continue;
        }
        if (board.cards.find(conn.sourceCardID) == board.cards.end() ||
            board.cards.find(conn.targetCardID) == board.cards.end()) {
            continue;
        }

        const Card& src = board.cards.at(conn.sourceCardID);
        const Card& tgt = board.cards.at(conn.targetCardID);
        const CardGeometry srcGeometry = geometryForCard(src);
        const CardGeometry tgtGeometry = geometryForCard(tgt);

        ImVec2 srcCenter = worldToScreen(srcGeometry.x + srcGeometry.width / 2.0f, srcGeometry.y + srcGeometry.height / 2.0f, boardCenter);
        ImVec2 tgtCenter = worldToScreen(tgtGeometry.x + tgtGeometry.width / 2.0f, tgtGeometry.y + tgtGeometry.height / 2.0f, boardCenter);

        // Draws the current client's highlight color below a selected connector
        if (isSelected(MenuContextType::Connector, conn.connectorID)) {
            uint32_t accentColorIm = ThemeUtils::toImColor(localSelectionColor);
            draw_list->AddLine(srcCenter, tgtCenter, accentColorIm, (conn.thickness + 4.0f) * camera.zoom);
        }

        const float deltaX = tgtCenter.x - srcCenter.x;
        const float deltaY = tgtCenter.y - srcCenter.y;
        const float lineLength = std::sqrt(deltaX * deltaX + deltaY * deltaY);
        if (lineLength > 0.0f) {
            const ImVec2 offsetDirection(-deltaY / lineLength, deltaX / lineLength);
            int remoteIndex = 0;
            for (const RemoteSelection& remote : remoteSelections) {
                if (remote.target.type != MenuContextType::Connector ||
                    remote.target.targetID != conn.connectorID) {
                    continue;
                }
                ++remoteIndex;
                const float outlineThickness = 2.0f;
                const float connectorThickness = conn.thickness * camera.zoom;
                const float outlineOffset = connectorThickness * 0.5f + 5.0f +
                                            outlineThickness * 0.5f + 3.0f * (remoteIndex - 1);
                const ImVec2 remoteSource(srcCenter.x + offsetDirection.x * outlineOffset,
                                          srcCenter.y + offsetDirection.y * outlineOffset);
                const ImVec2 remoteTarget(tgtCenter.x + offsetDirection.x * outlineOffset,
                                          tgtCenter.y + offsetDirection.y * outlineOffset);
                draw_list->AddLine(remoteSource, remoteTarget,
                                   ThemeUtils::toImColor(remote.color), outlineThickness);
                const ImVec2 otherRemoteSource(srcCenter.x - offsetDirection.x * outlineOffset,
                                               srcCenter.y - offsetDirection.y * outlineOffset);
                const ImVec2 otherRemoteTarget(tgtCenter.x - offsetDirection.x * outlineOffset,
                                               tgtCenter.y - offsetDirection.y * outlineOffset);
                draw_list->AddLine(otherRemoteSource, otherRemoteTarget,
                                   ThemeUtils::toImColor(remote.color), outlineThickness);
                const ImVec2 textSize = ImGui::CalcTextSize(remote.clientName.c_str());
                const float textProjection = std::abs(offsetDirection.x) * textSize.x * 0.5f +
                                             std::abs(offsetDirection.y) * textSize.y * 0.5f;
                const float labelOffset = outlineOffset + outlineThickness * 0.5f +
                                          textProjection + 4.0f +
                                          (remoteIndex - 1) * (textSize.y + 4.0f);
                const ImVec2 labelCenter((srcCenter.x + tgtCenter.x) * 0.5f + offsetDirection.x * labelOffset,
                                         (srcCenter.y + tgtCenter.y) * 0.5f + offsetDirection.y * labelOffset);
                const ImVec2 labelPosition(labelCenter.x - textSize.x * 0.5f,
                                           labelCenter.y - textSize.y * 0.5f);
                draw_list->AddText(labelPosition, ThemeUtils::toImColor(remote.color),
                                   remote.clientName.c_str());
            }
        }

        const uint32_t connColorIm = ThemeUtils::toImColor(inspector.displayConnectorColor(conn));
        draw_list->AddLine(srcCenter, tgtCenter, connColorIm, conn.thickness * camera.zoom);
    }
}

void ClientRenderer::drawConnectionPreview(ImDrawList* draw_list, const BoardState& board, ImVec2 boardCenter) {
    const uint32_t previewColor = ThemeUtils::toImColor(inspector.displayTheme(board).connectorColor);
    const float previewThickness = board.user_settings.defaultConnectorThickness * camera.zoom;

    if (isConnecting) {
        auto sourceIt = board.cards.find(connectingSourceCardID);
        if (sourceIt == board.cards.end() || isPendingDelete(MenuContextType::Card, connectingSourceCardID)) {
            isConnecting = false;
        } else {
            const Card& sourceCard = sourceIt->second;
            const CardGeometry geometry = geometryForCard(sourceCard);
            const ImVec2 sourceCenter = worldToScreen(
                geometry.x + geometry.width / 2.0f,
                geometry.y + geometry.height / 2.0f,
                boardCenter);
            draw_list->AddLine(sourceCenter, ImGui::GetIO().MousePos, previewColor, previewThickness);
        }
    }

    for (const BoardCommand& change : pendingChangePreviews) {
        const CreateConnectorCommand* connector = std::get_if<CreateConnectorCommand>(&change);
        if (connector == nullptr) {
            continue;
        }
        auto sourceIt = board.cards.find(connector->sourceCardID);
        auto targetIt = board.cards.find(connector->targetCardID);
        if (sourceIt == board.cards.end() || targetIt == board.cards.end() ||
            isPendingDelete(MenuContextType::Card, connector->sourceCardID) ||
            isPendingDelete(MenuContextType::Card, connector->targetCardID)) {
            continue;
        }

        const CardGeometry sourceGeometry = geometryForCard(sourceIt->second);
        const CardGeometry targetGeometry = geometryForCard(targetIt->second);
        const ImVec2 sourceCenter = worldToScreen(
            sourceGeometry.x + sourceGeometry.width / 2.0f,
            sourceGeometry.y + sourceGeometry.height / 2.0f,
            boardCenter);
        const ImVec2 targetCenter = worldToScreen(
            targetGeometry.x + targetGeometry.width / 2.0f,
            targetGeometry.y + targetGeometry.height / 2.0f,
            boardCenter);
        draw_list->AddLine(sourceCenter, targetCenter, previewColor, previewThickness);
    }
}

void ClientRenderer::drawCards(ImDrawList* draw_list, const BoardState& board, ImVec2 boardCenter) {
    const BoardTheme theme = inspector.displayTheme(board);
    const Color localSelectionColor = getSelectionColor(board.user_settings);
    std::vector<uint32_t> cardIDs = board.getCardIDsInZOrder();
    std::stable_partition(cardIDs.begin(), cardIDs.end(), [this](uint32_t cardID) {
        const bool isBeingMoved = cardID == draggedCardID || cardID == resizingCardID || hasPendingGeometry(cardID);
        return !isBeingMoved;
    });

    for (uint32_t cardID : cardIDs) {
        if (isPendingDelete(MenuContextType::Card, cardID)) {
            continue;
        }
        auto cardIt = board.cards.find(cardID);
        if (cardIt == board.cards.end()) {
            continue;
        }
        const Card& card = cardIt->second;
        const CardGeometry geometry = geometryForCard(card);
        const Color cardColor = inspector.displayCardColor(card);
        ImVec2 cardMin = worldToScreen(geometry.x, geometry.y, boardCenter);
        ImVec2 cardSize(geometry.width * camera.zoom, geometry.height * camera.zoom);
        ImVec2 cardMax(cardMin.x + cardSize.x, cardMin.y + cardSize.y);

        uint32_t bgCol = ThemeUtils::toImColor(cardColor);
        uint32_t textCol = ThemeUtils::toImColor(ThemeUtils::getTextColor(cardColor));

        const bool showingDropPreview = card.cardID == dropPreviewCardID;
        bool selected = isSelected(MenuContextType::Card, card.cardID);
        uint32_t borderCol = (selected || showingDropPreview)
            ? ThemeUtils::toImColor(selected ? localSelectionColor : theme.accentColor)
            : ThemeUtils::toImColor(ThemeUtils::getCardBorder(cardColor));
        float borderThickness = (selected || showingDropPreview) ? 4.0f : 2.0f;

        draw_list->AddRectFilled(cardMin, cardMax, bgCol, 6.0f);

        const ClientImageCache::Image* image = card.mediaURL.empty() ? nullptr : imageCache.find(card.mediaURL);
        const bool hasLoadedImage = image && image->texture != 0;
        if (hasLoadedImage) {
            const float padding = std::min(10.0f * camera.zoom, std::min(cardSize.x, cardSize.y) * 0.05f);
            const float availableWidth = std::max(0.0f, cardSize.x - padding * 2.0f);
            const float availableHeight = std::max(0.0f, cardSize.y - padding * 2.0f);
            const float scale = std::min(availableWidth / image->width, availableHeight / image->height);
            if (scale > 0.0f) {
                const float imageWidth = image->width * scale;
                const float imageHeight = image->height * scale;
                const ImVec2 imageMin(cardMin.x + (cardSize.x - imageWidth) * 0.5f,
                                      cardMin.y + (cardSize.y - imageHeight) * 0.5f);
                const ImVec2 imageMax(imageMin.x + imageWidth, imageMin.y + imageHeight);
                draw_list->PushClipRect(cardMin, cardMax, true);
                drawImageTexture(draw_list, image->texture, imageMin, imageMax);
                draw_list->PopClipRect();
            }
        } else if (!card.mediaURL.empty() &&
                   (!CardImage::isEmbedded(card.mediaURL) || (image && image->failed))) {
            draw_list->PushClipRect(cardMin, cardMax, true);
            const ImVec2 hint(cardMin.x + 8.0f, cardMax.y - ImGui::GetTextLineHeight() - 6.0f);
            draw_list->AddText(hint, IM_COL32(240, 240, 240, 255), "Image unavailable");
            draw_list->PopClipRect();
        }

        // Draws the client highlight color or the active image drop outline
        draw_list->AddRect(cardMin, cardMax, borderCol, 6.0f, 0, borderThickness);

        if (showingDropPreview) {
            const GLuint uploadIconTexture = imageCache.uploadIconTexture();
            const int uploadIconWidth = imageCache.uploadIconWidth();
            const int uploadIconHeight = imageCache.uploadIconHeight();
            if (uploadIconTexture != 0 && uploadIconWidth > 0 && uploadIconHeight > 0) {
                const float iconMaxSize = std::min(cardSize.x, cardSize.y) * 0.3f;
                const float iconScale = std::min(iconMaxSize / uploadIconWidth, iconMaxSize / uploadIconHeight);
                const float iconWidth = uploadIconWidth * iconScale;
                const float iconHeight = uploadIconHeight * iconScale;
                const ImVec2 iconMin(cardMin.x + (cardSize.x - iconWidth) * 0.5f,
                                     cardMin.y + (cardSize.y - iconHeight) * 0.5f);
                drawImageTexture(draw_list, uploadIconTexture, iconMin, ImVec2(iconMin.x + iconWidth, iconMin.y + iconHeight));
            }
        } else if (card.mediaURL.empty()) {
            // Scale font size by camera zoom
            float fontSize = ImGui::GetFontSize() * camera.zoom;
            float textPadding = 10.0f * camera.zoom;

            // Wrap the text to the card's inner width so it never spills horizontally
            float wrapWidth = cardMax.x - (cardMin.x + textPadding) - textPadding;

            draw_list->PushClipRect(cardMin, cardMax, true);
            draw_list->AddText(ImGui::GetFont(), fontSize, ImVec2(cardMin.x + textPadding, cardMin.y + textPadding), textCol, card.text.c_str(), NULL, wrapWidth);
            draw_list->PopClipRect();
        }

        int remoteIndex = 0;
        for (const RemoteSelection& remote : remoteSelections) {
            if (remote.target.type != MenuContextType::Card || remote.target.targetID != card.cardID) {
                continue;
            }
            ++remoteIndex;
            const float outlinePadding = 2.0f + 3.0f * remoteIndex;
            const ImVec2 outlineMin(cardMin.x - outlinePadding, cardMin.y - outlinePadding);
            const ImVec2 outlineMax(cardMax.x + outlinePadding, cardMax.y + outlinePadding);
            draw_list->AddRect(outlineMin, outlineMax, ThemeUtils::toImColor(remote.color),
                               6.0f + outlinePadding, 0, 2.0f);
            const float labelY = cardMin.y - ImGui::GetTextLineHeight() - outlinePadding;
            draw_list->AddText(ImVec2(cardMin.x + outlinePadding, labelY),
                               ThemeUtils::toImColor(remote.color), remote.clientName.c_str());
        }
    }

    // Draw resize handles last so they sit on top of every card
    if (selection.type == MenuContextType::Card) {
        auto it = board.cards.find(selection.targetID);
        if (it != board.cards.end()) {
            drawResizeHandles(draw_list, geometryForCard(it->second), theme, boardCenter);
        }
    }
}

// Opens selection sidebar for object selected on right side of the screen
// Shutdown method (run this on closing renderer/app)
void ClientRenderer::shutdown() {
    imageCache.shutdown();

#ifdef _WIN32
    std::size_t size = 0;
    const char* state = ImGui::SaveIniSettingsToMemory(&size);
    std::string error;
    if (!writeAtomicFile(imguiSettingsPath, std::string_view(state, size), error)) {
        std::cerr << "[WARN] Could not save the window layout: " << error << '\n';
    }
#endif
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    if (window) {
        glfwDestroyWindow(window);
    }
    glfwTerminate();
}
