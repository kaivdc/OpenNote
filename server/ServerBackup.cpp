#include "ServerBackup.h"

#include "AtomicFile.h"
#include "PlatformPaths.h"
#include "ServerLogging.h"

#include <array>
#include <chrono>
#include <ctime>
#include <fstream>
#include <memory>
#include <sqlite3.h>
#include <stdexcept>
#include <thread>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

Database openDatabase(const fs::path& path, int flags) {
    sqlite3* handle = nullptr;
    const int result = sqlite3_open_v2(pathToUtf8(path).c_str(), &handle, flags, nullptr);
    Database database(handle, sqlite3_close);
    if (result != SQLITE_OK) throw std::runtime_error(handle ? sqlite3_errmsg(handle) : "Could not open SQLite.");
    return database;
}

void copyDatabase(const fs::path& source, const fs::path& temporary) {
    auto input = openDatabase(source, SQLITE_OPEN_READONLY);
    auto output = openDatabase(temporary, SQLITE_OPEN_READWRITE);
    sqlite3_backup* backup = sqlite3_backup_init(output.get(), "main", input.get(), "main");
    if (!backup) throw std::runtime_error(sqlite3_errmsg(output.get()));

    const auto deadline = Clock::now() + 60s;
    int result = SQLITE_OK;
    do {
        result = sqlite3_backup_step(backup, 256);
        if (result == SQLITE_BUSY || result == SQLITE_LOCKED) std::this_thread::sleep_for(25ms);
    } while ((result == SQLITE_OK || result == SQLITE_BUSY || result == SQLITE_LOCKED) && Clock::now() < deadline);
    const int finish = sqlite3_backup_finish(backup);
    if (result != SQLITE_DONE || finish != SQLITE_OK) {
        throw std::runtime_error(Clock::now() >= deadline ? "SQLite backup did not complete in time."
                                                        : sqlite3_errmsg(output.get()));
    }

    sqlite3_stmt* check = nullptr;
    if (sqlite3_prepare_v2(output.get(), "PRAGMA quick_check;", -1, &check, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(output.get()));
    }
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(check, sqlite3_finalize);
    if (sqlite3_step(check) != SQLITE_ROW) throw std::runtime_error("SQLite backup integrity check failed.");
    const auto* resultText = sqlite3_column_text(check, 0);
    if (!resultText || std::string_view(reinterpret_cast<const char*>(resultText)) != "ok") {
        throw std::runtime_error("SQLite backup integrity check failed.");
    }
}

void createBackup(const fs::path& source, const fs::path& destination) {
    if (fs::exists(destination)) throw std::runtime_error("Backup destination already exists.");
#ifdef _WIN32
    fs::path temporary;
    HANDLE file = openTemporaryFileNear(destination, temporary);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
    }
    CloseHandle(file);
#else
    const auto pattern = destination.string() + ".XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = mkstemp(name.data());
    if (fd < 0) throw std::runtime_error(std::strerror(errno));
    close(fd);

    const fs::path temporary(name.data());
#endif
    try {
        copyDatabase(source, temporary);
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
        }
#else
        // A hard link publishes the complete snapshot and fails if the destination already exists.
        fs::create_hard_link(temporary, destination);
#endif
    } catch (...) {
        std::error_code cleanup;
        fs::remove(temporary, cleanup);
        throw;
    }
    std::error_code cleanup;
    fs::remove(temporary, cleanup);
}

std::string utcTimestamp() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return text;
}

} // namespace

bool runServerBackup(const ServerConfig& config, const fs::path& destination) {
    bool success = false;
    try {
        const auto target = fs::weakly_canonical(destination);
        for (const auto& path : config.statePaths()) {
            if (!path.empty() && fs::weakly_canonical(path) == target) {
                throw std::runtime_error("Choose a backup destination outside the server state files.");
            }
        }
        createBackup(config.databasePath, destination);
        success = true;
        logServerMessage("INFO", "Backup saved to " + pathToUtf8(destination));
    } catch (const std::exception& error) {
        logServerMessage("ERROR", std::string("Backup failed: ") + error.what());
    }
    const nlohmann::json record = {{"state", success ? "succeeded" : "failed"},
                                   {"finished_at", utcTimestamp()}};
    std::string error;
    if (!writeAtomicFile(config.backupStatusPath(), record.dump() + "\n", error)) {
        logServerMessage("WARN", "Could not record backup status: " + error);
    }
    return success;
}

nlohmann::json readBackupStatus(const ServerConfig& config) {
    std::ifstream file(config.backupStatusPath(), std::ios::binary);
    if (!file) return {{"state", "never"}};
    std::array<char, 512> body{};
    file.read(body.data(), body.size());
    if (!file.eof()) return {{"state", "unavailable"}};
    const auto data = nlohmann::json::parse(body.data(), body.data() + file.gcount(), nullptr, false);
    if (data.is_object() && (data.value("state", nlohmann::json{}) == "succeeded" ||
                             data.value("state", nlohmann::json{}) == "failed") &&
        data.contains("finished_at") && data["finished_at"].is_string() &&
        data["finished_at"].get_ref<const std::string&>().size() == 20) {
        return {{"state", data["state"]}, {"finished_at", data["finished_at"]}};
    }
    return {{"state", "unavailable"}};
}
