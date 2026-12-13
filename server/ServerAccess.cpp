#include "ServerAccess.h"
#include "BoardStructs.h"

#include <iostream>
#include <semaphore>
#ifdef _WIN32
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

namespace {
using Clock = PacketTransport::Clock;
using namespace std::chrono_literals;
std::counting_semaphore<2> passwordWorkers(2);

bool response(PacketTransport& transport, OpCode opcode, const nlohmann::json& body) {
    return transport.writeFrame(static_cast<std::uint8_t>(opcode), body.dump(), Clock::now() + 2s);
}

void reject(PacketTransport& transport, int status, const std::string& message, const char* request) {
    response(transport, OpCode::ERROR_RESPONSE, {{"errCode", status}, {"errorMsg", message}, {"requestType", request}});
}

bool readAuthFrame(PacketTransport& transport, std::uint8_t& opcode, nlohmann::json& body,
                   Clock::time_point deadline) {
    std::uint32_t size = 0;
    if (!transport.readHeader(opcode, size, deadline)) return false;
    if (size > 4096) {
        reject(transport, 413, "The authentication message is too large.", "LOGIN");
        return false;
    }
    std::string payload;
    if (!transport.readBody(payload, size, deadline)) return false;
    body = nlohmann::json::parse(payload, nullptr, false);
    return true;
}

struct PasswordWorker {
    ~PasswordWorker() { passwordWorkers.release(); }
};
} // namespace

bool ServerAccess::allowPassword(const std::string& address) {
    std::lock_guard lock(mutex_);
    const auto now = std::time(nullptr);
    std::erase_if(attempts_, [&](const auto& item) { return item.second.reset <= now; });
    if (attempts_.size() >= 1024 && !attempts_.contains(address)) return false;
    auto& attempt = attempts_[address];
    if (attempt.reset == 0) attempt.reset = now + 60;
    if (attempt.used >= 24) return false;
    ++attempt.used;
    return true;
}

bool ServerAccess::authenticate(int peer, PacketTransport& transport, const std::string& address) {
    const auto deadline = Clock::now() + 12s;
    try {
        std::uint8_t opcode{};
        nlohmann::json hello;
        if (!readAuthFrame(transport, opcode, hello, deadline)) return false;
        if (opcode != static_cast<std::uint8_t>(OpCode::HELLO) || !hello.is_object() ||
            !hello.contains("version") || hello.at("version") != AccessProtocolVersion) {
            reject(transport, 426, "This server requires OpenNote access protocol version 1.", "HELLO");
            return false;
        }
        if (!response(transport, OpCode::HELLO, {{"version", AccessProtocolVersion}})) return false;

        nlohmann::json input;
        if (!readAuthFrame(transport, opcode, input, deadline)) return false;
        if (opcode != static_cast<std::uint8_t>(OpCode::LOGIN) || !input.is_object()) {
            reject(transport, 401, "Sign in before accessing boards.", "LOGIN");
            return false;
        }

        LoginSession login;
        std::string token;
        if (input.contains("token") && input["token"].is_string()) {
            token = input["token"].get<std::string>();
            if (token.size() == 64) {
                std::lock_guard lock(mutex_);
                auto found = tokens_.find(AccessStore::digest(token));
                if (found != tokens_.end() && found->second.expires > std::time(nullptr)) login = found->second;
            }
        } else if (input.contains("name") && input["name"].is_string() &&
                   input.contains("password") && input["password"].is_string()) {
            if (!allowPassword(address) || !passwordWorkers.try_acquire()) {
                reject(transport, 429, "Too many sign-in attempts. Try again shortly.", "LOGIN");
                return false;
            }
            const PasswordWorker permit;
            const auto& name = input["name"].get_ref<const std::string&>();
            const auto& password = input["password"].get_ref<const std::string&>();
            Credentials credentials;
            if (AccessStore::validName(name)) {
                std::lock_guard lock(state_);
                credentials = store_.credentials(name);
            }
            if (AccessStore::verify(credentials, password)) {
                login = {credentials.account, std::time(nullptr) + static_cast<std::time_t>(lifetime_)};
                token = AccessStore::randomCode();
                bool issued = false;
                {
                    std::lock_guard lock(mutex_);
                    const auto now = std::time(nullptr);
                    std::erase_if(tokens_, [&](const auto& item) { return item.second.expires <= now; });
                    if (tokens_.size() < 512) issued = tokens_.emplace(AccessStore::digest(token), login).second;
                }
                if (!issued) {
                    reject(transport, 429, "The server has too many active sign-ins.", "LOGIN");
                    return false;
                }
            }
        }

        if (!login.account) {
            reject(transport, 401, "Sign-in failed or the session expired.", "LOGIN");
            return false;
        }
        {
            std::lock_guard lock(mutex_);
            connected_[peer] = login;
        }
        return response(transport, OpCode::LOGIN,
                        {{"name", login.account.name}, {"token", token}, {"expires_at", login.expires}});
    } catch (const nlohmann::json::exception&) {
        reject(transport, 400, "Invalid sign-in message.", "LOGIN");
        return false;
    } catch (const std::exception&) {
        reject(transport, 500, "Sign-in is temporarily unavailable.", "LOGIN");
        return false;
    }
}

LoginSession ServerAccess::session(int socket) {
    std::lock_guard lock(mutex_);
    const auto found = connected_.find(socket);
    if (found == connected_.end() || found->second.expires <= std::time(nullptr)) return {};
    return found->second;
}

void ServerAccess::forget(int socket) {
    std::lock_guard lock(mutex_);
    connected_.erase(socket);
}

std::string readOperatorPassword() {
#ifdef _WIN32
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD original = 0;
    const bool terminal = GetConsoleMode(input, &original) != 0;
#else
    const bool terminal = isatty(STDIN_FILENO);
    termios original{};
#endif
    if (terminal) {
        std::cerr << "Password: " << std::flush;
#ifdef _WIN32
        if (!SetConsoleMode(input, original & ~ENABLE_ECHO_INPUT)) {
            throw std::runtime_error("Could not disable password echo.");
        }
#else
        if (tcgetattr(STDIN_FILENO, &original) != 0) throw std::runtime_error("Could not read terminal settings.");
        auto settings = original;
        settings.c_lflag &= ~ECHO;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &settings) != 0) throw std::runtime_error("Could not disable password echo.");
#endif
    }

    std::string password;
    const bool read = static_cast<bool>(std::getline(std::cin, password));
    if (terminal) {
#ifdef _WIN32
        SetConsoleMode(input, original);
#else
        tcsetattr(STDIN_FILENO, TCSANOW, &original);
#endif
        std::cerr << '\n';
    }
    if (!read) throw std::runtime_error("Supply a password on standard input.");
    return password;
}
