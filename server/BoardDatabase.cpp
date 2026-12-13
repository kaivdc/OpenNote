#include "BoardDatabase.h"
#include "BoardStructs.h"
#include "ServerLogging.h"

#include <cmath>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {

// Prepares one SQL statement and reports any database error
bool prepareStatement(sqlite3* database, const char* sql, sqlite3_stmt** statement) {
    if (sqlite3_prepare_v2(database, sql, -1, statement, nullptr) != SQLITE_OK) {
        logServerMessage("ERROR", std::string("Database query failed: ") + sqlite3_errmsg(database));
        return false;
    }
    return true;
}

// Binds the four color components to a prepared statement
bool bindColorValues(sqlite3_stmt* statement, int firstIndex, const Color& color) {
    return sqlite3_bind_int(statement, firstIndex, color.r) == SQLITE_OK &&
           sqlite3_bind_int(statement, firstIndex + 1, color.g) == SQLITE_OK &&
           sqlite3_bind_int(statement, firstIndex + 2, color.b) == SQLITE_OK &&
           sqlite3_bind_int(statement, firstIndex + 3, color.a) == SQLITE_OK;
}

// Reads four color components from a prepared statement
Color readColorValues(sqlite3_stmt* statement, int firstColumn) {
    return {
        static_cast<uint8_t>(sqlite3_column_int(statement, firstColumn)),
        static_cast<uint8_t>(sqlite3_column_int(statement, firstColumn + 1)),
        static_cast<uint8_t>(sqlite3_column_int(statement, firstColumn + 2)),
        static_cast<uint8_t>(sqlite3_column_int(statement, firstColumn + 3))
    };
}

// Reads a text value from a prepared statement without losing its byte length
std::string readTextValue(sqlite3_stmt* statement, int columnIndex) {
    const unsigned char* value = sqlite3_column_text(statement, columnIndex);
    const int byteCount = sqlite3_column_bytes(statement, columnIndex);
    if (value == nullptr || byteCount <= 0) {
        return std::string{};
    }
    return std::string(reinterpret_cast<const char*>(value), static_cast<size_t>(byteCount));
}

// Reads a positive 32-bit value from a prepared statement
bool readUint32Value(sqlite3_stmt* statement, int columnIndex, uint32_t& value) {
    const sqlite3_int64 storedValue = sqlite3_column_int64(statement, columnIndex);
    if (storedValue <= 0 || storedValue > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    value = static_cast<uint32_t>(storedValue);
    return true;
}

// Runs one prepared statement and clears it for the next row
bool runStatement(sqlite3* database, sqlite3_stmt* statement, const char* action) {
    if (sqlite3_step(statement) != SQLITE_DONE) {
        logServerMessage("ERROR", std::string(action) + ": " + sqlite3_errmsg(database));
        return false;
    }
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    return true;
}

} // namespace

// Creates a database object without opening a file
BoardDatabase::BoardDatabase() = default;

// Closes the database connection when the object is destroyed
BoardDatabase::~BoardDatabase() {
    if (database != nullptr) {
        sqlite3_close(database);
    }
}

// Opens the database file at the given path
bool BoardDatabase::open(const std::string& databasePath) {
    if (database != nullptr) {
        logServerMessage("ERROR", "Database is already open.");
        return false;
    }

    if (sqlite3_open(databasePath.c_str(), &database) != SQLITE_OK) {
        logServerMessage("ERROR", std::string("Could not open database: ") +
                         (database != nullptr ? sqlite3_errmsg(database) : "Unknown error"));
        if (database != nullptr) {
            sqlite3_close(database);
            database = nullptr;
        }
        return false;
    }
    sqlite3_busy_timeout(database, 1000);
    return true;
}

// Creates or updates the tables used to store boards, cards, and connectors
bool BoardDatabase::initialize(bool uniqueNames) {
    if (database == nullptr) {
        logServerMessage("ERROR", "Database must be open before creating tables.");
        return false;
    }

    if (!executeSQL("PRAGMA foreign_keys = ON;")) {
        return false;
    }

    if (!executeSQL(R"sql(
        CREATE TABLE IF NOT EXISTS boards (
            board_id INTEGER PRIMARY KEY CHECK (board_id > 0),
            board_name TEXT NOT NULL DEFAULT '',
            created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
            last_edited_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
            next_card_id INTEGER NOT NULL DEFAULT 1 CHECK (next_card_id > 0),
            next_connector_id INTEGER NOT NULL DEFAULT 1 CHECK (next_connector_id > 0),
            board_background_red INTEGER NOT NULL DEFAULT 30 CHECK (board_background_red BETWEEN 0 AND 255),
            board_background_green INTEGER NOT NULL DEFAULT 30 CHECK (board_background_green BETWEEN 0 AND 255),
            board_background_blue INTEGER NOT NULL DEFAULT 35 CHECK (board_background_blue BETWEEN 0 AND 255),
            board_background_alpha INTEGER NOT NULL DEFAULT 255 CHECK (board_background_alpha BETWEEN 0 AND 255),
            card_red INTEGER NOT NULL DEFAULT 86 CHECK (card_red BETWEEN 0 AND 255),
            card_green INTEGER NOT NULL DEFAULT 66 CHECK (card_green BETWEEN 0 AND 255),
            card_blue INTEGER NOT NULL DEFAULT 86 CHECK (card_blue BETWEEN 0 AND 255),
            card_alpha INTEGER NOT NULL DEFAULT 255 CHECK (card_alpha BETWEEN 0 AND 255),
            connector_red INTEGER NOT NULL DEFAULT 150 CHECK (connector_red BETWEEN 0 AND 255),
            connector_green INTEGER NOT NULL DEFAULT 150 CHECK (connector_green BETWEEN 0 AND 255),
            connector_blue INTEGER NOT NULL DEFAULT 170 CHECK (connector_blue BETWEEN 0 AND 255),
            connector_alpha INTEGER NOT NULL DEFAULT 255 CHECK (connector_alpha BETWEEN 0 AND 255),
            accent_red INTEGER NOT NULL DEFAULT 252 CHECK (accent_red BETWEEN 0 AND 255),
            accent_green INTEGER NOT NULL DEFAULT 129 CHECK (accent_green BETWEEN 0 AND 255),
            accent_blue INTEGER NOT NULL DEFAULT 74 CHECK (accent_blue BETWEEN 0 AND 255),
            accent_alpha INTEGER NOT NULL DEFAULT 255 CHECK (accent_alpha BETWEEN 0 AND 255),
            important_elements_red INTEGER NOT NULL DEFAULT 255 CHECK (important_elements_red BETWEEN 0 AND 255),
            important_elements_green INTEGER NOT NULL DEFAULT 255 CHECK (important_elements_green BETWEEN 0 AND 255),
            important_elements_blue INTEGER NOT NULL DEFAULT 255 CHECK (important_elements_blue BETWEEN 0 AND 255),
            important_elements_alpha INTEGER NOT NULL DEFAULT 255 CHECK (important_elements_alpha BETWEEN 0 AND 255)
        );

        CREATE TABLE IF NOT EXISTS cards (
            board_id INTEGER NOT NULL,
            card_id INTEGER NOT NULL CHECK (card_id > 0),
            x REAL NOT NULL,
            y REAL NOT NULL,
            width REAL NOT NULL CHECK (width BETWEEN 20 AND 1000),
            height REAL NOT NULL CHECK (height BETWEEN 20 AND 1000),
            z_index INTEGER NOT NULL CHECK (z_index > 0),
            text TEXT NOT NULL CHECK (length(CAST(text AS BLOB)) <= 4096),
            media_url TEXT NOT NULL DEFAULT '',
            color_red INTEGER NOT NULL CHECK (color_red BETWEEN 0 AND 255),
            color_green INTEGER NOT NULL CHECK (color_green BETWEEN 0 AND 255),
            color_blue INTEGER NOT NULL CHECK (color_blue BETWEEN 0 AND 255),
            color_alpha INTEGER NOT NULL CHECK (color_alpha BETWEEN 0 AND 255),
            PRIMARY KEY (board_id, card_id),
            FOREIGN KEY (board_id) REFERENCES boards(board_id) ON DELETE CASCADE
        );

        CREATE TABLE IF NOT EXISTS connectors (
            board_id INTEGER NOT NULL,
            connector_id INTEGER NOT NULL CHECK (connector_id > 0),
            source_card_id INTEGER NOT NULL,
            target_card_id INTEGER NOT NULL,
            thickness REAL NOT NULL CHECK (thickness BETWEEN 0.1 AND 1000),
            color_red INTEGER NOT NULL CHECK (color_red BETWEEN 0 AND 255),
            color_green INTEGER NOT NULL CHECK (color_green BETWEEN 0 AND 255),
            color_blue INTEGER NOT NULL CHECK (color_blue BETWEEN 0 AND 255),
            color_alpha INTEGER NOT NULL CHECK (color_alpha BETWEEN 0 AND 255),
            PRIMARY KEY (board_id, connector_id),
            FOREIGN KEY (board_id) REFERENCES boards(board_id) ON DELETE CASCADE,
            FOREIGN KEY (board_id, source_card_id) REFERENCES cards(board_id, card_id) ON DELETE CASCADE,
            FOREIGN KEY (board_id, target_card_id) REFERENCES cards(board_id, card_id) ON DELETE CASCADE
        );

        CREATE UNIQUE INDEX IF NOT EXISTS unique_connector_pair
        ON connectors (board_id, min(source_card_id, target_card_id), max(source_card_id, target_card_id));
    )sql")) {
        return false;
    }

    if (!executeSQL(R"sql(
        CREATE TABLE IF NOT EXISTS board_id_sequence (
            sequence_id INTEGER PRIMARY KEY CHECK (sequence_id = 1),
            next_board_id INTEGER NOT NULL CHECK (next_board_id > 0)
        );
        INSERT OR IGNORE INTO board_id_sequence (sequence_id, next_board_id)
        SELECT 1, COALESCE(MAX(board_id), 0) + 1 FROM boards;
        UPDATE board_id_sequence
        SET next_board_id = MAX(next_board_id, (SELECT COALESCE(MAX(board_id), 0) + 1 FROM boards))
        WHERE sequence_id = 1;
    )sql")) {
        return false;
    }

    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database, "PRAGMA table_info(boards);", &statement)) {
        return false;
    }
    bool boardNameColumnFound = false;
    bool createdAtColumnFound = false;
    bool lastEditedAtColumnFound = false;
    int result = SQLITE_ROW;
    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
        const unsigned char* columnName = sqlite3_column_text(statement, 1);
        if (columnName != nullptr) {
            const std::string columnNameText(reinterpret_cast<const char*>(columnName));
            if (columnNameText == "board_name") boardNameColumnFound = true;
            if (columnNameText == "created_at") createdAtColumnFound = true;
            if (columnNameText == "last_edited_at") lastEditedAtColumnFound = true;
        }
    }
    sqlite3_finalize(statement);
    if (result != SQLITE_DONE) {
        logServerMessage("ERROR", std::string("Could not check board table columns: ") + sqlite3_errmsg(database));
        return false;
    }
    if (!boardNameColumnFound && !executeSQL("ALTER TABLE boards ADD COLUMN board_name TEXT NOT NULL DEFAULT '';")) {
        return false;
    }
    if (!createdAtColumnFound && !executeSQL("ALTER TABLE boards ADD COLUMN created_at TEXT NOT NULL DEFAULT '';")) {
        return false;
    }
    if (!lastEditedAtColumnFound && !executeSQL("ALTER TABLE boards ADD COLUMN last_edited_at TEXT NOT NULL DEFAULT '';")) {
        return false;
    }
    if (!executeSQL("UPDATE boards SET created_at = CURRENT_TIMESTAMP WHERE created_at = '';")) {
        return false;
    }
    if (!executeSQL("UPDATE boards SET last_edited_at = created_at WHERE last_edited_at = '';")) {
        return false;
    }

    if (!assignDefaultBoardNames()) {
        return false;
    }
    return !uniqueNames ||
        executeSQL("CREATE UNIQUE INDEX IF NOT EXISTS unique_board_name ON boards(board_name) WHERE board_name <> ''; ");
}

// Reserves the next board ID without reusing deleted IDs
bool BoardDatabase::getNextBoardID(uint32_t& boardID) {
    if (database == nullptr) {
        logServerMessage("ERROR", "Database must be open before reserving a board ID.");
        return false;
    }
    if (!executeSQL("BEGIN TRANSACTION;")) {
        return false;
    }

    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database,
            "SELECT next_board_id FROM board_id_sequence WHERE sequence_id = 1;", &statement)) {
        rollbackTransaction();
        return false;
    }

    const int result = sqlite3_step(statement);
    if (result != SQLITE_ROW) {
        logServerMessage("ERROR", "Could not read the next board ID.");
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }

    const sqlite3_int64 nextBoardID = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    if (nextBoardID <= 0 || nextBoardID > std::numeric_limits<uint32_t>::max()) {
        logServerMessage("ERROR", "No board IDs are available.");
        rollbackTransaction();
        return false;
    }

    if (!prepareStatement(database,
            "UPDATE board_id_sequence SET next_board_id = ? WHERE sequence_id = 1;", &statement)) {
        rollbackTransaction();
        return false;
    }
    const bool nextIDBound = sqlite3_bind_int64(statement, 1, nextBoardID + 1) == SQLITE_OK;
    if (!nextIDBound || !runStatement(database, statement, "Could not reserve the next board ID")) {
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    if (!executeSQL("COMMIT;")) {
        rollbackTransaction();
        return false;
    }

    boardID = static_cast<uint32_t>(nextBoardID);
    return true;
}

std::optional<std::size_t> BoardDatabase::savedBoardCount() {
    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database, "SELECT COUNT(*) FROM boards WHERE board_name <> '';", &statement)) {
        return std::nullopt;
    }
    std::optional<std::size_t> count;
    if (sqlite3_step(statement) == SQLITE_ROW) {
        count = static_cast<std::size_t>(sqlite3_column_int64(statement, 0));
    }
    sqlite3_finalize(statement);
    return count;
}

// Loads saved board names, IDs, and dates into an ordered map
bool BoardDatabase::listBoards(BoardList& boardList) {
    boardList.clear();
    if (database == nullptr) {
        logServerMessage("ERROR", "Database must be open before listing boards.");
        return false;
    }

    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database,
            "SELECT board_name, board_id, created_at, last_edited_at, "
            "board_background_red, board_background_green, board_background_blue, board_background_alpha, "
            "card_red, card_green, card_blue, card_alpha, "
            "connector_red, connector_green, connector_blue, connector_alpha, "
            "accent_red, accent_green, accent_blue, accent_alpha, "
            "important_elements_red, important_elements_green, important_elements_blue, important_elements_alpha "
            "FROM boards WHERE board_name <> '' ORDER BY board_name;",
            &statement)) {
        return false;
    }

    int result = SQLITE_ROW;
    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
        const std::string boardName = readTextValue(statement, 0);
        BoardInfo boardInfo;
        if (boardName.empty() || !readUint32Value(statement, 1, boardInfo.boardID)) {
            logServerMessage("ERROR", "Board database contains an invalid board name or ID.");
            sqlite3_finalize(statement);
            return false;
        }
        boardInfo.createdAt = readTextValue(statement, 2);
        boardInfo.lastEditedAt = readTextValue(statement, 3);
        boardInfo.theme.boardBackgroundColor = readColorValues(statement, 4);
        boardInfo.theme.cardColor = readColorValues(statement, 8);
        boardInfo.theme.connectorColor = readColorValues(statement, 12);
        boardInfo.theme.accentColor = readColorValues(statement, 16);
        boardInfo.theme.importantElements = readColorValues(statement, 20);
        boardList.emplace(boardName, boardInfo);
    }

    if (result != SQLITE_DONE) {
        logServerMessage("ERROR", std::string("Could not list boards: ") + sqlite3_errmsg(database));
        sqlite3_finalize(statement);
        return false;
    }
    sqlite3_finalize(statement);
    return true;
}

// Deletes one saved board and its cards and connectors
bool BoardDatabase::deleteBoard(uint32_t boardID) {
    if (database == nullptr || boardID == 0) {
        logServerMessage("ERROR", "Database must be open and boardID must be positive to delete a board.");
        return false;
    }

    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database, "DELETE FROM boards WHERE board_id = ?;", &statement)) {
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, boardID) != SQLITE_OK ||
        !runStatement(database, statement, "Could not delete board")) {
        sqlite3_finalize(statement);
        return false;
    }

    const bool boardDeleted = sqlite3_changes(database) > 0;
    sqlite3_finalize(statement);
    return boardDeleted;
}

// Finds the next sequential default board name
std::string BoardDatabase::nextDefaultBoardName(const BoardList& boardList) const {
    uint32_t highestBoardNumber = 0;
    for (const auto& entry : boardList) {
        const std::string& boardName = entry.first;
        if (boardName.compare(0, 6, "Board ") != 0) {
            continue;
        }

        const std::string numberText = boardName.substr(6);
        char* numberEnd = nullptr;
        const unsigned long parsedNumber = std::strtoul(numberText.c_str(), &numberEnd, 10);
        if (numberEnd != numberText.c_str() && *numberEnd == '\0' &&
            std::to_string(parsedNumber) == numberText &&
            parsedNumber <= std::numeric_limits<uint32_t>::max() &&
            parsedNumber > highestBoardNumber) {
            highestBoardNumber = static_cast<uint32_t>(parsedNumber);
        }
    }

    if (highestBoardNumber == std::numeric_limits<uint32_t>::max()) {
        return std::string{};
    }
    return "Board " + std::to_string(highestBoardNumber + 1);
}

// Assigns sequential names to saved boards that do not have one
bool BoardDatabase::assignDefaultBoardNames() {
    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database, "SELECT board_id FROM boards WHERE board_name = '' ORDER BY board_id;", &statement)) {
        return false;
    }

    std::vector<uint32_t> unnamedBoardIDs;
    int result = SQLITE_ROW;
    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
        uint32_t boardID = 0;
        if (!readUint32Value(statement, 0, boardID)) {
            logServerMessage("ERROR", "Board database contains an invalid board ID.");
            sqlite3_finalize(statement);
            return false;
        }
        unnamedBoardIDs.push_back(boardID);
    }
    sqlite3_finalize(statement);
    if (result != SQLITE_DONE) {
        logServerMessage("ERROR", std::string("Could not find boards without names: ") + sqlite3_errmsg(database));
        return false;
    }

    BoardList boardList;
    if (!listBoards(boardList)) {
        return false;
    }
    if (unnamedBoardIDs.empty()) {
        return true;
    }

    if (!prepareStatement(database, "UPDATE boards SET board_name = ? WHERE board_id = ?;", &statement)) {
        return false;
    }
    for (uint32_t boardID : unnamedBoardIDs) {
        const std::string boardName = nextDefaultBoardName(boardList);
        if (boardName.empty()) {
            sqlite3_finalize(statement);
            return false;
        }
        if (sqlite3_bind_text(statement, 1, boardName.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_bind_int64(statement, 2, boardID) != SQLITE_OK ||
            !runStatement(database, statement, "Could not assign a default board name")) {
            sqlite3_finalize(statement);
            return false;
        }
        BoardInfo boardInfo;
        boardInfo.boardID = boardID;
        boardList.emplace(boardName, boardInfo);
    }
    sqlite3_finalize(statement);
    return true;
}

// Loads one board and its saved cards and connectors
bool BoardDatabase::loadBoard(uint32_t boardID, BoardState& board, bool& found) {
    found = false;
    board = BoardState{};
    board.boardID = boardID;
    if (database == nullptr || boardID == 0) {
        logServerMessage("ERROR", "Database must be open and boardID must be positive to load a board.");
        return false;
    }

    const char* boardSQL = R"sql(
        SELECT board_name, created_at, last_edited_at, next_card_id, next_connector_id,
               board_background_red, board_background_green, board_background_blue, board_background_alpha,
               card_red, card_green, card_blue, card_alpha,
               connector_red, connector_green, connector_blue, connector_alpha,
               accent_red, accent_green, accent_blue, accent_alpha,
               important_elements_red, important_elements_green, important_elements_blue, important_elements_alpha
        FROM boards WHERE board_id = ?;
    )sql";
    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database, boardSQL, &statement)) {
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, boardID) != SQLITE_OK) {
        logServerMessage("ERROR", "Could not bind boardID while loading a board.");
        sqlite3_finalize(statement);
        return false;
    }

    int result = sqlite3_step(statement);
    if (result == SQLITE_DONE) {
        sqlite3_finalize(statement);
        return true;
    }
    if (result != SQLITE_ROW) {
        logServerMessage("ERROR", std::string("Could not load board: ") + sqlite3_errmsg(database));
        sqlite3_finalize(statement);
        return false;
    }

    board.boardName = readTextValue(statement, 0);
    board.createdAt = readTextValue(statement, 1);
    board.lastEditedAt = readTextValue(statement, 2);
    if (!readUint32Value(statement, 3, board.nextCardID) ||
        !readUint32Value(statement, 4, board.nextConnectorID)) {
        logServerMessage("ERROR", "Board has invalid saved ID values.");
        sqlite3_finalize(statement);
        return false;
    }
    board.theme.boardBackgroundColor = readColorValues(statement, 5);
    board.theme.cardColor = readColorValues(statement, 9);
    board.theme.connectorColor = readColorValues(statement, 13);
    board.theme.accentColor = readColorValues(statement, 17);
    board.theme.importantElements = readColorValues(statement, 21);
    sqlite3_finalize(statement);

    const char* cardSQL = R"sql(
        SELECT card_id, x, y, width, height, z_index, text, media_url,
               color_red, color_green, color_blue, color_alpha
        FROM cards WHERE board_id = ? ORDER BY z_index, card_id;
    )sql";
    statement = nullptr;
    if (!prepareStatement(database, cardSQL, &statement)) {
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, boardID) != SQLITE_OK) {
        logServerMessage("ERROR", "Could not bind boardID while loading cards.");
        sqlite3_finalize(statement);
        return false;
    }

    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
        Card card{};
        if (!readUint32Value(statement, 0, card.cardID) ||
            !readUint32Value(statement, 5, card.zIndex)) {
            logServerMessage("ERROR", "Board contains a card with an invalid ID.");
            sqlite3_finalize(statement);
            return false;
        }
        card.x = static_cast<float>(sqlite3_column_double(statement, 1));
        card.y = static_cast<float>(sqlite3_column_double(statement, 2));
        card.width = static_cast<float>(sqlite3_column_double(statement, 3));
        card.height = static_cast<float>(sqlite3_column_double(statement, 4));
        if (!std::isfinite(card.x) || !std::isfinite(card.y) ||
            !std::isfinite(card.width) || !std::isfinite(card.height) ||
            card.width < 20.0f || card.width > 1000.0f ||
            card.height < 20.0f || card.height > 1000.0f) {
            logServerMessage("ERROR", "Board contains a card with invalid geometry.");
            sqlite3_finalize(statement);
            return false;
        }
        card.text = readTextValue(statement, 6);
        card.mediaURL = readTextValue(statement, 7);
        card.color = readColorValues(statement, 8);
        board.cards[card.cardID] = card;
    }
    if (result != SQLITE_DONE) {
        logServerMessage("ERROR", std::string("Could not load cards: ") + sqlite3_errmsg(database));
        sqlite3_finalize(statement);
        return false;
    }
    sqlite3_finalize(statement);

    const char* connectorSQL = R"sql(
        SELECT connector_id, source_card_id, target_card_id, thickness,
               color_red, color_green, color_blue, color_alpha
        FROM connectors WHERE board_id = ? ORDER BY connector_id;
    )sql";
    statement = nullptr;
    if (!prepareStatement(database, connectorSQL, &statement)) {
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, boardID) != SQLITE_OK) {
        logServerMessage("ERROR", "Could not bind boardID while loading connectors.");
        sqlite3_finalize(statement);
        return false;
    }

    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
        Connector connector{};
        if (!readUint32Value(statement, 0, connector.connectorID) ||
            !readUint32Value(statement, 1, connector.sourceCardID) ||
            !readUint32Value(statement, 2, connector.targetCardID)) {
            logServerMessage("ERROR", "Board contains a connector with an invalid ID.");
            sqlite3_finalize(statement);
            return false;
        }
        connector.thickness = static_cast<float>(sqlite3_column_double(statement, 3));
        if (!std::isfinite(connector.thickness) || connector.thickness < 0.1f || connector.thickness > 1000.0f) {
            logServerMessage("ERROR", "Board contains a connector with invalid thickness.");
            sqlite3_finalize(statement);
            return false;
        }
        const float maxThickness = board.getMaxConnectorThickness(connector);
        if (maxThickness > 0.0f) {
            connector.thickness = std::min(connector.thickness, maxThickness);
        }
        connector.color = readColorValues(statement, 4);
        board.connectors[connector.connectorID] = connector;
    }
    if (result != SQLITE_DONE) {
        logServerMessage("ERROR", std::string("Could not load connectors: ") + sqlite3_errmsg(database));
        sqlite3_finalize(statement);
        return false;
    }
    sqlite3_finalize(statement);
    found = true;
    return true;
}

// Saves a board and its cards and connectors in one transaction, assigning a default name when needed
bool BoardDatabase::saveBoard(BoardState& board, bool updateEditDate, std::int64_t newOwner) {
    if (database == nullptr || !board.isValid()) {
        logServerMessage("ERROR", "Database must be open and board must be valid to save a board.");
        return false;
    }
    if (!executeSQL("BEGIN TRANSACTION;")) {
        return false;
    }

    std::string boardName = board.boardName;
    if (boardName.empty()) {
        BoardList boardList;
        if (!listBoards(boardList)) {
            rollbackTransaction();
            return false;
        }
        boardName = nextDefaultBoardName(boardList);
        if (boardName.empty()) {
            rollbackTransaction();
            return false;
        }
    }

    sqlite3_stmt* statement = nullptr;
    if (!prepareStatement(database,
            "INSERT OR IGNORE INTO boards (board_id, board_name, created_at, last_edited_at) "
            "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);", &statement)) {
        rollbackTransaction();
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, board.boardID) != SQLITE_OK ||
        sqlite3_bind_text(statement, 2, boardName.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        !runStatement(database, statement, "Could not create board record")) {
        if (sqlite3_errcode(database) == SQLITE_OK) {
            logServerMessage("ERROR", "Could not bind boardID while saving a board.");
        }
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    if (!prepareStatement(database,
            "UPDATE board_id_sequence SET next_board_id = CASE "
            "WHEN next_board_id <= ? THEN ? + 1 ELSE next_board_id END "
            "WHERE sequence_id = 1;", &statement)) {
        rollbackTransaction();
        return false;
    }
    const sqlite3_int64 savedBoardID = static_cast<sqlite3_int64>(board.boardID);
    const bool sequenceValuesBound =
        sqlite3_bind_int64(statement, 1, savedBoardID) == SQLITE_OK &&
        sqlite3_bind_int64(statement, 2, savedBoardID) == SQLITE_OK;
    if (!sequenceValuesBound || !runStatement(database, statement, "Could not update the next board ID")) {
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    const char* updateBoardSQL = R"sql(
        UPDATE boards SET board_name = ?,
            last_edited_at = CASE WHEN ? = 1 THEN CURRENT_TIMESTAMP ELSE last_edited_at END,
            next_card_id = ?, next_connector_id = ?,
            board_background_red = ?, board_background_green = ?, board_background_blue = ?, board_background_alpha = ?,
            card_red = ?, card_green = ?, card_blue = ?, card_alpha = ?,
            connector_red = ?, connector_green = ?, connector_blue = ?, connector_alpha = ?,
            accent_red = ?, accent_green = ?, accent_blue = ?, accent_alpha = ?,
            important_elements_red = ?, important_elements_green = ?, important_elements_blue = ?, important_elements_alpha = ?
        WHERE board_id = ?;
    )sql";
    statement = nullptr;
    if (!prepareStatement(database, updateBoardSQL, &statement)) {
        rollbackTransaction();
        return false;
    }
    const bool boardValuesBound =
        sqlite3_bind_text(statement, 1, boardName.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_int(statement, 2, updateEditDate ? 1 : 0) == SQLITE_OK &&
        sqlite3_bind_int64(statement, 3, board.nextCardID) == SQLITE_OK &&
        sqlite3_bind_int64(statement, 4, board.nextConnectorID) == SQLITE_OK &&
        bindColorValues(statement, 5, board.theme.boardBackgroundColor) &&
        bindColorValues(statement, 9, board.theme.cardColor) &&
        bindColorValues(statement, 13, board.theme.connectorColor) &&
        bindColorValues(statement, 17, board.theme.accentColor) &&
        bindColorValues(statement, 21, board.theme.importantElements) &&
        sqlite3_bind_int64(statement, 25, board.boardID) == SQLITE_OK;
    if (!boardValuesBound || !runStatement(database, statement, "Could not save board theme and IDs")) {
        if (!boardValuesBound) {
            logServerMessage("ERROR", "Could not bind board data.");
        }
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    const char* deleteConnectorsSQL = "DELETE FROM connectors WHERE board_id = ?;";
    statement = nullptr;
    if (!prepareStatement(database, deleteConnectorsSQL, &statement)) {
        rollbackTransaction();
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, board.boardID) != SQLITE_OK ||
        !runStatement(database, statement, "Could not replace saved connectors")) {
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    const char* deleteCardsSQL = "DELETE FROM cards WHERE board_id = ?;";
    statement = nullptr;
    if (!prepareStatement(database, deleteCardsSQL, &statement)) {
        rollbackTransaction();
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, board.boardID) != SQLITE_OK ||
        !runStatement(database, statement, "Could not replace saved cards")) {
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    sqlite3_finalize(statement);

    const char* insertCardSQL = R"sql(
        INSERT INTO cards (board_id, card_id, x, y, width, height, z_index, text, media_url,
                           color_red, color_green, color_blue, color_alpha)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    statement = nullptr;
    if (!prepareStatement(database, insertCardSQL, &statement)) {
        rollbackTransaction();
        return false;
    }
    for (const auto& entry : board.cards) {
        const Card& card = entry.second;
        const bool cardValuesBound =
            sqlite3_bind_int64(statement, 1, board.boardID) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 2, card.cardID) == SQLITE_OK &&
            sqlite3_bind_double(statement, 3, card.x) == SQLITE_OK &&
            sqlite3_bind_double(statement, 4, card.y) == SQLITE_OK &&
            sqlite3_bind_double(statement, 5, card.width) == SQLITE_OK &&
            sqlite3_bind_double(statement, 6, card.height) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 7, card.zIndex) == SQLITE_OK &&
            sqlite3_bind_text(statement, 8, card.text.data(), static_cast<int>(card.text.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
            sqlite3_bind_text(statement, 9, card.mediaURL.data(), static_cast<int>(card.mediaURL.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
            bindColorValues(statement, 10, card.color);
        if (!cardValuesBound || !runStatement(database, statement, "Could not save card")) {
            if (!cardValuesBound) {
                logServerMessage("ERROR", "Could not bind card data.");
            }
            sqlite3_finalize(statement);
            rollbackTransaction();
            return false;
        }
    }
    sqlite3_finalize(statement);

    const char* insertConnectorSQL = R"sql(
        INSERT INTO connectors (board_id, connector_id, source_card_id, target_card_id, thickness,
                                color_red, color_green, color_blue, color_alpha)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    statement = nullptr;
    if (!prepareStatement(database, insertConnectorSQL, &statement)) {
        rollbackTransaction();
        return false;
    }
    for (const auto& entry : board.connectors) {
        const Connector& connector = entry.second;
        const bool connectorValuesBound =
            sqlite3_bind_int64(statement, 1, board.boardID) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 2, connector.connectorID) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 3, connector.sourceCardID) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 4, connector.targetCardID) == SQLITE_OK &&
            sqlite3_bind_double(statement, 5, connector.thickness) == SQLITE_OK &&
            bindColorValues(statement, 6, connector.color);
        if (!connectorValuesBound || !runStatement(database, statement, "Could not save connector")) {
            if (!connectorValuesBound) {
                logServerMessage("ERROR", "Could not bind connector data.");
            }
            sqlite3_finalize(statement);
            rollbackTransaction();
            return false;
        }
    }
    sqlite3_finalize(statement);

    if (!prepareStatement(database,
            "SELECT created_at, last_edited_at FROM boards WHERE board_id = ?;", &statement)) {
        rollbackTransaction();
        return false;
    }
    if (sqlite3_bind_int64(statement, 1, board.boardID) != SQLITE_OK || sqlite3_step(statement) != SQLITE_ROW) {
        logServerMessage("ERROR", std::string("Could not read saved board dates: ") + sqlite3_errmsg(database));
        sqlite3_finalize(statement);
        rollbackTransaction();
        return false;
    }
    const std::string createdAt = readTextValue(statement, 0);
    const std::string lastEditedAt = readTextValue(statement, 1);
    sqlite3_finalize(statement);

    if (newOwner) {
        sqlite3_stmt* membership = nullptr;
        const bool assigned = prepareStatement(database,
            "INSERT INTO access_memberships(board_id,account_id,role) VALUES(?,?,3);", &membership) &&
            sqlite3_bind_int64(membership, 1, board.boardID) == SQLITE_OK &&
            sqlite3_bind_int64(membership, 2, newOwner) == SQLITE_OK &&
            runStatement(database, membership, "Could not set the new board owner");
        sqlite3_finalize(membership);
        if (!assigned) {
            rollbackTransaction();
            return false;
        }
    }

    if (!executeSQL("COMMIT;")) {
        rollbackTransaction();
        return false;
    }
    board.boardName = boardName;
    board.createdAt = createdAt;
    board.lastEditedAt = lastEditedAt;
    return true;
}

// Rolls back the current database transaction
bool BoardDatabase::rollbackTransaction() {
    char* errorMessage = nullptr;
    const int result = sqlite3_exec(database, "ROLLBACK;", nullptr, nullptr, &errorMessage);
    if (result != SQLITE_OK) {
        logServerMessage("ERROR", std::string("Database rollback failed: ") +
                         (errorMessage != nullptr ? errorMessage : sqlite3_errmsg(database)));
        sqlite3_free(errorMessage);
        return false;
    }
    sqlite3_free(errorMessage);
    return true;
}

// Runs one SQL statement and reports any database error
bool BoardDatabase::executeSQL(const char* sql) {
    char* errorMessage = nullptr;
    const int result = sqlite3_exec(database, sql, nullptr, nullptr, &errorMessage);
    if (result != SQLITE_OK) {
        logServerMessage("ERROR", std::string("Database operation failed: ") +
                         (errorMessage != nullptr ? errorMessage : sqlite3_errmsg(database)));
        sqlite3_free(errorMessage);
        return false;
    }
    sqlite3_free(errorMessage);
    return true;
}
