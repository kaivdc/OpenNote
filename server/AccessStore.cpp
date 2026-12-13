#include "AccessStore.h"

#include <array>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <string_view>

namespace {
class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        if (sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) != SQLITE_OK) fail();
    }
    ~Statement() { sqlite3_finalize(statement_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void integer(int column, std::int64_t value) {
        if (sqlite3_bind_int64(statement_, column, value) != SQLITE_OK) fail();
    }
    void text(int column, std::string_view value) {
        if (sqlite3_bind_text(statement_, column, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT)
            != SQLITE_OK) fail();
    }
    bool next() {
        const int result = sqlite3_step(statement_);
        if (result != SQLITE_ROW && result != SQLITE_DONE) fail();
        return result == SQLITE_ROW;
    }
    std::int64_t number(int column) const { return sqlite3_column_int64(statement_, column); }
    std::string string(int column) const {
        const auto* text = sqlite3_column_text(statement_, column);
        return text ? std::string(reinterpret_cast<const char*>(text), sqlite3_column_bytes(statement_, column)) : "";
    }

private:
    [[noreturn]] void fail() { throw std::runtime_error(sqlite3_errmsg(database_)); }
    sqlite3* database_;
    sqlite3_stmt* statement_ = nullptr;
};

void execute(sqlite3* database, const char* sql) {
    if (sqlite3_exec(database, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(database));
    }
}

class Transaction {
public:
    explicit Transaction(sqlite3* database) : database_(database) { execute(database_, "BEGIN IMMEDIATE;"); }
    ~Transaction() { if (active_) sqlite3_exec(database_, "ROLLBACK;", nullptr, nullptr, nullptr); }
    void commit() {
        execute(database_, "COMMIT;");
        active_ = false;
    }
private:
    sqlite3* database_;
    bool active_ = true;
};

std::string hex(const unsigned char* bytes, std::size_t length) {
    static constexpr char alphabet[] = "0123456789abcdef";
    std::string result;
    result.reserve(length * 2);
    for (std::size_t i = 0; i < length; ++i) {
        result.push_back(alphabet[bytes[i] >> 4]);
        result.push_back(alphabet[bytes[i] & 15]);
    }
    return result;
}

std::string passwordHash(const std::string& password, const std::string& salt) {
    std::array<unsigned char, 32> bytes{};
    // The OpenSSL implementation supplies scrypt. This profile keeps concurrent memory bounded.
    if (EVP_PBE_scrypt(password.data(), password.size(), reinterpret_cast<const unsigned char*>(salt.data()),
                       salt.size(), 32768, 8, 3, 64 * 1024 * 1024, bytes.data(), bytes.size()) != 1) {
        throw std::runtime_error("Could not hash the password.");
    }
    return hex(bytes.data(), bytes.size());
}

bool inviteRole(BoardRole role) {
    return role == BoardRole::Viewer || role == BoardRole::Editor;
}
} // namespace

bool AccessStore::validName(std::string_view name) {
    return !name.empty() && name.size() <= 32 &&
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == std::string_view::npos;
}

std::string AccessStore::randomCode() {
    std::array<unsigned char, 32> bytes{};
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) throw std::runtime_error("Could not generate a secure token.");
    return hex(bytes.data(), bytes.size());
}

std::string AccessStore::digest(std::string_view code) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> bytes{};
    SHA256(reinterpret_cast<const unsigned char*>(code.data()), code.size(), bytes.data());
    return hex(bytes.data(), bytes.size());
}

void AccessStore::createSchema() {
    execute(database_, R"sql(
        CREATE TABLE IF NOT EXISTS access_accounts (
            id INTEGER PRIMARY KEY,
            name TEXT UNIQUE NOT NULL,
            salt TEXT NOT NULL,
            hash TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS access_memberships (
            board_id INTEGER NOT NULL REFERENCES boards(board_id) ON DELETE CASCADE,
            account_id INTEGER NOT NULL REFERENCES access_accounts(id),
            role INTEGER NOT NULL CHECK (role BETWEEN 1 AND 3),
            PRIMARY KEY (board_id, account_id)
        );
        CREATE INDEX IF NOT EXISTS access_boards_by_account ON access_memberships(account_id, role);
        CREATE TABLE IF NOT EXISTS access_invites (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            board_id INTEGER NOT NULL REFERENCES boards(board_id) ON DELETE CASCADE,
            code_hash TEXT UNIQUE NOT NULL,
            role INTEGER NOT NULL CHECK (role IN (1, 2)),
            expires INTEGER NOT NULL,
            redeemed INTEGER NOT NULL DEFAULT 0
        );
        CREATE TABLE IF NOT EXISTS access_policy (enabled INTEGER PRIMARY KEY CHECK (enabled = 1));
    )sql");
}

bool AccessStore::activated() {
    Statement table(database_, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='access_policy';");
    if (!table.next()) return false;
    Statement marker(database_, "SELECT 1 FROM access_policy WHERE enabled=1;");
    return marker.next();
}

void AccessStore::addAccount(const std::string& name, const std::string& password) {
    if (!validName(name)) throw AccessError(400, "Use an account name of up to 32 letters, numbers, dots, underscores or hyphens.");
    if (password.size() < 12 || password.size() > 1024) throw AccessError(400, "Use a password between 12 and 1024 bytes.");
    createSchema();
    if (findAccount(name)) throw AccessError(409, "That account already exists.");
    const auto salt = randomCode();
    Statement save(database_, "INSERT INTO access_accounts(name,salt,hash) VALUES(?,?,?);");
    save.text(1, name);
    save.text(2, salt);
    save.text(3, passwordHash(password, salt));
    save.next();
}

void AccessStore::activate(const std::string& legacyOwner) {
    Transaction transaction(database_);
    createSchema();
    {
        Statement accounts(database_, "SELECT COUNT(*) FROM access_accounts;");
        if (!accounts.next() || accounts.number(0) == 0) {
            throw AccessError(400, "Create a local account with --add-user before starting authenticated mode.");
        }
    }

    bool needsOwner = false;
    {
        Statement orphaned(database_, "SELECT 1 FROM boards b WHERE NOT EXISTS "
                                      "(SELECT 1 FROM access_memberships m WHERE m.board_id=b.board_id AND m.role=3) LIMIT 1;");
        needsOwner = orphaned.next();
    }
    if (needsOwner) {
        const auto owner = findAccount(legacyOwner);
        if (!owner) throw AccessError(400, "Set legacy_owner to an existing account before upgrading saved boards.");
        Statement assign(database_, "INSERT INTO access_memberships(board_id,account_id,role) "
                                    "SELECT b.board_id,?,3 FROM boards b WHERE NOT EXISTS "
                                    "(SELECT 1 FROM access_memberships m WHERE m.board_id=b.board_id AND m.role=3) "
                                    "ON CONFLICT(board_id,account_id) DO UPDATE SET role=3;");
        assign.integer(1, owner.id);
        assign.next();
    }
    execute(database_, "INSERT OR IGNORE INTO access_policy(enabled) VALUES(1);");
    execute(database_, "DROP INDEX IF EXISTS unique_board_name;");
    transaction.commit();
}

Account AccessStore::findAccount(const std::string& name) {
    Statement query(database_, "SELECT id, name FROM access_accounts WHERE name=?;");
    query.text(1, name);
    if (!query.next()) return {};
    return {query.number(0), query.string(1)};
}

Credentials AccessStore::credentials(const std::string& name) {
    Statement query(database_, "SELECT id, name, salt, hash FROM access_accounts WHERE name=?;");
    query.text(1, name);
    if (!query.next()) return {};
    return {{query.number(0), query.string(1)}, query.string(2), query.string(3)};
}

bool AccessStore::verify(const Credentials& credentials, const std::string& password) {
    if (password.empty() || password.size() > 1024) return false;
    const std::string salt = credentials.account ? credentials.salt : std::string(64, '0');
    const std::string known = credentials.account ? credentials.hash : std::string(64, '0');
    const auto actual = passwordHash(password, salt);
    return known.size() == actual.size() && CRYPTO_memcmp(actual.data(), known.data(), actual.size()) == 0 &&
           static_cast<bool>(credentials.account);
}

BoardRole AccessStore::role(std::uint32_t board, std::int64_t account) {
    Statement query(database_, "SELECT role FROM access_memberships WHERE board_id=? AND account_id=?;");
    query.integer(1, board);
    query.integer(2, account);
    return query.next() ? static_cast<BoardRole>(query.number(0)) : BoardRole::None;
}

bool AccessStore::mayCreateBoard(std::int64_t owner) {
    Statement query(database_, "SELECT COUNT(*) FROM access_memberships WHERE account_id=? AND role=3;");
    query.integer(1, owner);
    return query.next() && query.number(0) < 64;
}

BoardInvite AccessStore::issueInvite(std::uint32_t board, BoardRole role, unsigned lifetime) {
    if (!inviteRole(role) || lifetime == 0 || lifetime > 7 * 24 * 60 * 60) {
        throw AccessError(400, "Choose viewer or editor and an expiry within seven days.");
    }
    const auto now = std::time(nullptr);
    Statement prune(database_, "DELETE FROM access_invites WHERE expires<=?;");
    prune.integer(1, now);
    prune.next();
    Statement count(database_, "SELECT COUNT(*) FROM access_invites WHERE board_id=? AND redeemed=0;");
    count.integer(1, board);
    if (!count.next() || count.number(0) >= 32) throw AccessError(429, "This board has too many pending invitations.");
    const auto code = randomCode();
    const auto expires = now + static_cast<std::time_t>(lifetime);
    Statement save(database_, "INSERT INTO access_invites(board_id,code_hash,role,expires) VALUES(?,?,?,?);");
    save.integer(1, board);
    save.text(2, digest(code));
    save.integer(3, static_cast<int>(role));
    save.integer(4, expires);
    save.next();
    return {sqlite3_last_insert_rowid(database_), board, code, expires};
}

std::uint32_t AccessStore::redeemInvite(std::int64_t account, const std::string& code) {
    if (code.size() != 64 || code.find_first_not_of("0123456789abcdef") != std::string::npos) {
        throw AccessError(404, "This invitation is unavailable.");
    }
    Transaction transaction(database_);
    Statement lookup(database_, "SELECT id,board_id,role FROM access_invites WHERE code_hash=? AND expires>? AND redeemed=0;");
    lookup.text(1, digest(code));
    lookup.integer(2, std::time(nullptr));
    if (!lookup.next()) throw AccessError(404, "This invitation is unavailable.");
    const auto board = static_cast<std::uint32_t>(lookup.number(1));
    Statement membership(database_, "INSERT INTO access_memberships(board_id,account_id,role) VALUES(?,?,?) "
                                    "ON CONFLICT(board_id,account_id) DO UPDATE SET role=MAX(role,excluded.role);");
    membership.integer(1, board);
    membership.integer(2, account);
    membership.integer(3, lookup.number(2));
    membership.next();
    Statement mark(database_, "UPDATE access_invites SET redeemed=1 WHERE id=?;");
    mark.integer(1, lookup.number(0));
    mark.next();
    transaction.commit();
    return board;
}

void AccessStore::revokeInvite(std::uint32_t board, std::int64_t invite) {
    Statement remove(database_, "DELETE FROM access_invites WHERE board_id=? AND id=? AND redeemed=0;");
    remove.integer(1, board);
    remove.integer(2, invite);
    remove.next();
    if (sqlite3_changes(database_) == 0) throw AccessError(404, "This invitation is unavailable.");
}

void AccessStore::setMember(std::uint32_t board, std::int64_t account, BoardRole updated) {
    if (role(board, account) == BoardRole::Owner || updated == BoardRole::Owner) {
        throw AccessError(403, "A board owner cannot be changed through member settings.");
    }
    if (updated == BoardRole::None) {
        Statement remove(database_, "DELETE FROM access_memberships WHERE board_id=? AND account_id=?;");
        remove.integer(1, board);
        remove.integer(2, account);
        remove.next();
        return;
    }
    Statement save(database_, "INSERT INTO access_memberships(board_id,account_id,role) VALUES(?,?,?) "
                               "ON CONFLICT(board_id,account_id) DO UPDATE SET role=excluded.role;");
    save.integer(1, board);
    save.integer(2, account);
    save.integer(3, static_cast<int>(updated));
    save.next();
}
