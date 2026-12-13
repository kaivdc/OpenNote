#ifndef BOARD_INSPECTOR_H
#define BOARD_INSPECTOR_H

#include "BoardCommands.h"
#include "BoardUIState.h"
#include "ClientImageCache.h"
#include "imgui.h"
#include <string>
#include <unordered_map>

class BoardInspector {
public:
    struct TextDraft {
        std::string text;
        uint64_t baseRevision;
    };
    using TextDrafts = std::unordered_map<uint32_t, TextDraft>;

    void drawColorPicker(const BoardState& board, BoardCommandHandler& commandHandler);
    void drawSidebar(const BoardState& board, const ClientImageCache& imageCache, BoardCommandHandler& commandHandler,
                     const ContextMenuTarget& selection, bool& sidebarOpen);
    // Sends a pending text edit before leaving the selected card
    void flushPendingText(const BoardState& board, BoardCommandHandler& commandHandler);
    // Keeps a rejected text draft and displays the latest server version
    void markTextConflict(uint32_t cardID, const std::string& serverText, uint64_t textRevision);
    TextDrafts releaseDrafts(const BoardState& board);
    void restoreDrafts(const BoardState& board, TextDrafts drafts);
    void applyTheme(const BoardTheme& theme);

    BoardTheme displayTheme(const BoardState& board) const;
    Color displayCardColor(const Card& card) const;
    Color displayConnectorColor(const Connector& connector) const;

private:
    struct TextEditState {
        std::string text;
        std::string sentText;
        std::string conflictText;
        uint64_t baseRevision = 0;
        uint64_t conflictRevision = 0;
        double changedAt = 0.0;
        int widgetRevision = 0;
        bool initialized = false;
        bool pending = false;
        bool awaitingServerUpdate = false;
        bool conflict = false;
    };

    ThemeColor editingThemeColor = ThemeColor::BoardBackground;
    ObjectColorType editingObjectColorType = ObjectColorType::None;
    uint32_t editingObjectID = 0;
    uint32_t currentSelectionID = 0;
    ImVec4 pendingColor = ImVec4(0.0f, 0.0f, 0.0f, 1.0f);
    bool colorPickerRequested = false;
    bool colorPopupWasOpen = false;
    uint32_t textEditCardID = 0;
    std::unordered_map<uint32_t, TextEditState> textEdits;

    void openColorPicker(ThemeColor field, const Color& current);
    void openObjectColorPicker(ObjectColorType type, uint32_t objectID, const Color& current);
    void drawCardOptions(const BoardState& board, const ClientImageCache& imageCache, BoardCommandHandler& commandHandler);
    void drawConnectorOptions(const BoardState& board, BoardCommandHandler& commandHandler);
    void drawThemeOptions(const BoardState& board);
    const char* getSelectionTitle(MenuContextType type) const;
};

#endif
