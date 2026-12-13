#include "LanDiscovery.h"

#include "AccessProtocol.h"
#include "Socket.h"

#include <windows.h>
#include <windns.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr wchar_t Service[] = L"_opennote._tcp.local";
constexpr std::wstring_view ServiceSuffix = L"._opennote._tcp.local";
constexpr std::size_t MaxServices = 128;
using Instance = std::unique_ptr<DNS_SERVICE_INSTANCE, decltype(&DnsServiceFreeInstance)>;

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (size <= 0) return {};
    std::wstring wide(size, L'\0');
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, wide.data(), size) == size
        ? wide : std::wstring{};
}

std::string narrow(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string bytes(size, '\0');
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, bytes.data(), size, nullptr, nullptr) == size
        ? bytes : std::string{};
}

std::wstring_view withoutRoot(std::wstring_view name) {
    if (name.ends_with(L'.')) name.remove_suffix(1);
    return name;
}

bool hasServiceSuffix(std::wstring_view name) {
    if (name.size() <= ServiceSuffix.size()) return false;
    const auto suffix = name.substr(name.size() - ServiceSuffix.size());
    return CompareStringOrdinal(suffix.data(), static_cast<int>(suffix.size()),
                                ServiceSuffix.data(), static_cast<int>(ServiceSuffix.size()), TRUE) == CSTR_EQUAL;
}

std::wstring instanceName(const std::string& display) {
    const auto label = widen(display);
    if (label.empty()) return {};
    std::wstring name;
    for (const wchar_t character : label) {
        if (character == L'.' || character == L'\\') name += L'\\';
        name += character;
    }
    name += ServiceSuffix;
    return name;
}

std::string displayName(std::wstring_view full) {
    full = withoutRoot(full);
    if (!hasServiceSuffix(full)) return {};
    full.remove_suffix(ServiceSuffix.size());
    std::wstring label;
    for (std::size_t i = 0; i < full.size(); ++i) {
        if (full[i] == L'\\' && i + 1 < full.size() && (full[i+1] == L'.' || full[i+1] == L'\\')) ++i;
        label += full[i];
    }
    return narrow(label);
}

std::string recordKey(ULONG interfaceIndex, std::wstring_view name) {
    auto key = narrow(withoutRoot(name));
    for (char& value : key) {
        if (value >= 'A' && value <= 'Z') value += 'a' - 'A';
    }
    return std::to_string(interfaceIndex) + ";" + key;
}

std::string property(const DNS_SERVICE_INSTANCE& instance, std::wstring_view key) {
    if (!instance.keys || !instance.values) return {};
    for (DWORD i = 0; i < std::min<DWORD>(instance.dwPropertyCount, 32); ++i) {
        if (instance.keys[i] && instance.values[i] &&
            CompareStringOrdinal(instance.keys[i], -1, key.data(), static_cast<int>(key.size()), TRUE) == CSTR_EQUAL) {
            return narrow(instance.values[i]);
        }
    }
    return {};
}

// A cancel can race a callback. Each request uses an opaque ID so a late callback
// cannot touch the owner or be mistaken for a newer request.
template<typename Context>
class Callbacks {
public:
    static PVOID add(Context context) {
        auto& state = table();
        std::lock_guard lock(state.mutex);
        const auto id = reinterpret_cast<PVOID>(++state.serial);
        state.contexts.emplace(id, std::move(context));
        return id;
    }

    static std::optional<Context> find(PVOID id) {
        auto& state = table();
        std::lock_guard lock(state.mutex);
        const auto found = state.contexts.find(id);
        if (found == state.contexts.end()) return std::nullopt;
        return found->second;
    }

    static void remove(PVOID id) {
        auto& state = table();
        std::lock_guard lock(state.mutex);
        state.contexts.erase(id);
    }

private:
    struct Table {
        std::mutex mutex;
        std::uintptr_t serial = 0;
        std::map<PVOID, Context> contexts;
    };
    static Table& table() {
        // Winsock can deliver a final DNS callback while the process is exiting.
        static Table& state = *new Table;
        return state;
    }
};

struct PointerRecord {
    ULONG interfaceIndex;
    DWORD ttl;
    std::wstring name;
};
struct BrowserEvents {
    std::mutex mutex;
    std::vector<PointerRecord> pointers;
    std::map<PVOID, Instance> instances;
    std::set<ULONG> failedInterfaces;
};
struct BrowserContext {
    std::weak_ptr<BrowserEvents> events;
    ULONG interfaceIndex;
};
using Browsers = Callbacks<BrowserContext>;

void WINAPI browsed(DWORD status, PVOID id, PDNS_RECORD records) noexcept {
    const auto freeRecords = [](PDNS_RECORD record) { DnsRecordListFree(record, DnsFreeRecordList); };
    const std::unique_ptr<DNS_RECORD, decltype(freeRecords)> owned(records, freeRecords);
    try {
        const auto context = Browsers::find(id);
        const auto events = context ? context->events.lock() : nullptr;
        if (!events) return;
        std::lock_guard lock(events->mutex);
        if (status != ERROR_SUCCESS) {
            if (status != ERROR_CANCELLED && status != DNS_INFO_NO_RECORDS) {
                events->failedInterfaces.insert(context->interfaceIndex);
            }
            return;
        }
        for (auto* record = records; record && events->pointers.size() < 2 * MaxServices; record = record->pNext) {
            if (record->wType != DNS_TYPE_PTR || !record->Data.PTR.pNameHost) continue;
            const auto name = withoutRoot(record->Data.PTR.pNameHost);
            if (name.size() <= 255 && hasServiceSuffix(name)) {
                events->pointers.push_back({context->interfaceIndex, record->dwTtl, std::wstring(name)});
            }
        }
    } catch (...) {
        // Exceptions must not escape the DNS API callback.
    }
}

void WINAPI resolved(DWORD status, PVOID id, PDNS_SERVICE_INSTANCE service) noexcept {
    Instance owned(service, DnsServiceFreeInstance);
    try {
        const auto context = Browsers::find(id);
        const auto events = context ? context->events.lock() : nullptr;
        if (!events) return;
        if (status != ERROR_SUCCESS) owned.reset();
        std::lock_guard lock(events->mutex);
        if (events->instances.size() < MaxServices) events->instances.insert_or_assign(id, std::move(owned));
    } catch (...) {
    }
}

struct BrowseRequest {
    BrowseRequest(const std::shared_ptr<BrowserEvents>& events, ULONG index)
        : id(Browsers::add({events, index})) {
        DNS_SERVICE_BROWSE_REQUEST request{};
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = index;
        request.QueryName = Service;
        request.pBrowseCallback = browsed;
        request.pQueryContext = id;
        active = DnsServiceBrowse(&request, &cancel) == DNS_REQUEST_PENDING;
    }
    ~BrowseRequest() {
        Browsers::remove(id);
        if (active) DnsServiceBrowseCancel(&cancel);
    }
    const PVOID id;
    DNS_SERVICE_CANCEL cancel{};
    bool active = false;
};

struct ResolveRequest {
    ResolveRequest(const std::shared_ptr<BrowserEvents>& events, ULONG index, const std::wstring& query)
        : name(query), id(Browsers::add({events, index})) {
        DNS_SERVICE_RESOLVE_REQUEST request{};
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = index;
        request.QueryName = name.data();
        request.pResolveCompletionCallback = resolved;
        request.pQueryContext = id;
        active = DnsServiceResolve(&request, &cancel) == DNS_REQUEST_PENDING;
    }
    ~ResolveRequest() {
        Browsers::remove(id);
        if (active) DnsServiceResolveCancel(&cancel);
    }
    std::wstring name;
    const PVOID id;
    DNS_SERVICE_CANCEL cancel{};
    bool active = false;
};

struct Registration {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<DWORD> result;
    Instance instance{nullptr, DnsServiceFreeInstance};
};
using Registrations = Callbacks<std::weak_ptr<Registration>>;

void WINAPI registered(DWORD status, PVOID id, PDNS_SERVICE_INSTANCE service) noexcept {
    Instance owned(service, DnsServiceFreeInstance);
    try {
        const auto route = Registrations::find(id);
        if (auto state = route ? route->lock() : nullptr) {
            {
                std::lock_guard lock(state->mutex);
                state->result = status;
                state->instance = std::move(owned);
            }
            state->changed.notify_one();
        }
    } catch (...) {
    }
}

std::wstring localHostName() {
    wchar_t name[256]{};
    DWORD length = sizeof(name) / sizeof(name[0]);
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &length) || length == 0) return {};
    return std::wstring(name, length) + L".local";
}
} // namespace

struct LanAdvertisement::Provider {
    std::shared_ptr<Registration> completion = std::make_shared<Registration>();
    const PVOID id = Registrations::add(completion);
    Instance offered{nullptr, DnsServiceFreeInstance};
    DNS_SERVICE_CANCEL cancel{};
    ULONG interfaceIndex = 0;
    bool active = false;

    DNS_SERVICE_REGISTER_REQUEST request(DNS_SERVICE_INSTANCE* instance, PVOID context) const {
        DNS_SERVICE_REGISTER_REQUEST request{};
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = interfaceIndex;
        request.pServiceInstance = instance;
        request.pRegisterCompletionCallback = registered;
        request.pQueryContext = context;
        return request;
    }

    ~Provider() {
        if (active) {
            std::unique_lock lock(completion->mutex);
            if (!completion->result) {
                lock.unlock();
                DnsServiceRegisterCancel(&cancel);
                lock.lock();
                completion->changed.wait_for(lock, 250ms, [&] { return completion->result.has_value(); });
            }
            if (completion->result == ERROR_SUCCESS) {
                auto deletion = std::make_shared<Registration>();
                const auto deletionId = Registrations::add(deletion);
                auto args = request(completion->instance ? completion->instance.get() : offered.get(), deletionId);
                lock.unlock();
                if (DnsServiceDeRegister(&args, nullptr) == DNS_REQUEST_PENDING) {
                    std::unique_lock done(deletion->mutex);
                    deletion->changed.wait_for(done, 500ms, [&] { return deletion->result.has_value(); });
                }
                Registrations::remove(deletionId);
            }
        }
        Registrations::remove(id);
    }
};

LanAdvertisement::LanAdvertisement() = default;
LanAdvertisement::~LanAdvertisement() = default;

bool LanAdvertisement::start(const std::string& name, const ServerEndpoint& listener,
                             const std::optional<ServerEndpoint>& advertised) {
    stop();
    const auto instance = instanceName(name);
    const auto host = localHostName();
    if (instance.empty() || host.empty()) return false;

    auto provider = std::make_unique<Provider>();
    std::vector<PCWSTR> keys{L"protocol", L"transport"};
    const auto version = std::to_wstring(AccessProtocolVersion);
    std::vector<PCWSTR> values{version.c_str(), listener.tls ? L"tls" : L"tcp"};
    const auto bind = widen(listener.host);
    const auto tlsHost = advertised ? widen(advertised->host) : std::wstring{};
    in_addr ipv4{};
    IP4_ADDRESS* address = nullptr;
    if (listener.host != "0.0.0.0") {
        if (inet_pton(AF_INET, listener.host.c_str(), &ipv4) != 1) return false;
        for (const auto& local : localIpv4Addresses()) {
            if (local.multicast && local.address.s_addr == ipv4.s_addr) {
                provider->interfaceIndex = local.interfaceIndex;
                break;
            }
        }
        if (!provider->interfaceIndex) return false;
        address = &ipv4.s_addr;
        keys.push_back(L"bind");
        values.push_back(bind.c_str());
    }
    if (listener.tls && !tlsHost.empty()) {
        keys.push_back(L"tls-host");
        values.push_back(tlsHost.c_str());
    }
    provider->offered.reset(DnsServiceConstructInstance(instance.c_str(), host.c_str(), address, nullptr,
                              listener.port, 0, 0, static_cast<DWORD>(keys.size()), keys.data(), values.data()));
    if (!provider->offered) return false;
    auto request = provider->request(provider->offered.get(), provider->id);
    provider->active = DnsServiceRegister(&request, &provider->cancel) == DNS_REQUEST_PENDING;
    if (!provider->active) return false;
    provider_ = std::move(provider);
    return true;
}

bool LanAdvertisement::stopped() {
    if (!provider_) return false;
    {
        std::lock_guard lock(provider_->completion->mutex);
        if (!provider_->completion->result || provider_->completion->result == ERROR_SUCCESS) return false;
    }
    stop();
    return true;
}

void LanAdvertisement::stop() { provider_.reset(); }

struct LanBrowser::Provider {
    struct Service {
        ULONG interfaceIndex;
        std::wstring name;
        Clock::time_point expires;
        std::unique_ptr<ResolveRequest> request;
        Clock::time_point queryAgain{};
    };

    std::shared_ptr<BrowserEvents> events = std::make_shared<BrowserEvents>();
    std::map<ULONG, std::unique_ptr<BrowseRequest>> browsers;
    std::map<std::string, Service> services;
};

LanBrowser::LanBrowser() = default;
LanBrowser::~LanBrowser() = default;

void LanBrowser::show(bool visible) {
    if (!setVisible(visible)) return;
    provider_.reset();
    if (!visible) return;

    auto provider = std::make_unique<Provider>();
    std::set<unsigned> visited;
    for (const auto& address : localIpv4Addresses()) {
        if (!address.multicast || !visited.insert(address.interfaceIndex).second) continue;
        auto request = std::make_unique<BrowseRequest>(provider->events, address.interfaceIndex);
        if (request->active) provider->browsers.emplace(address.interfaceIndex, std::move(request));
    }
    if (provider->browsers.empty()) {
        error_ = "Local discovery is unavailable. Use a host and port to connect manually.";
        return;
    }
    provider_ = std::move(provider);
}

void LanBrowser::update() {
    if (!provider_) return;
    auto& provider = *provider_;
    std::vector<PointerRecord> pointers;
    std::map<PVOID, Instance> instances;
    std::set<ULONG> failedInterfaces;
    {
        std::lock_guard lock(provider.events->mutex);
        pointers.swap(provider.events->pointers);
        instances.swap(provider.events->instances);
        failedInterfaces.swap(provider.events->failedInterfaces);
    }
    for (const auto index : failedInterfaces) provider.browsers.erase(index);
    if (provider.browsers.empty()) {
        provider_.reset();
        records_.clear();
        error_ = "Local discovery stopped. Use a host and port to connect manually.";
        return;
    }

    const auto now = Clock::now();
    for (auto& pointer : pointers) {
        const auto key = recordKey(pointer.interfaceIndex, pointer.name);
        if (pointer.ttl == 0) {
            provider.services.erase(key);
            records_.erase(key);
            continue;
        }
        const auto expires = now + std::chrono::seconds(std::min<DWORD>(pointer.ttl, 4500));
        if (auto known = provider.services.find(key); known != provider.services.end()) {
            known->second.expires = expires;
        } else if (provider.services.size() < MaxServices && provider.browsers.contains(pointer.interfaceIndex)) {
            provider.services.emplace(key, Provider::Service{pointer.interfaceIndex, std::move(pointer.name), expires, {}});
        }
    }
    for (auto service = provider.services.begin(); service != provider.services.end();) {
        auto& [key, entry] = *service;
        if (entry.expires <= now || !provider.browsers.contains(entry.interfaceIndex)) {
            records_.erase(key);
            service = provider.services.erase(service);
            continue;
        }

        if (entry.request) {
            if (const auto reply = instances.find(entry.request->id); reply != instances.end()) {
                entry.request->active = false;
                entry.request.reset();
                entry.queryAgain = now + 2s;
                const auto& instance = reply->second;
                char address[INET_ADDRSTRLEN]{};
                if (instance && instance->ip4Address && instance->pszHostName &&
                    inet_ntop(AF_INET, instance->ip4Address, address, sizeof(address)) &&
                    remember(key, displayName(entry.name), narrow(withoutRoot(instance->pszHostName)),
                             address, instance->wPort, property(*instance, L"protocol"), property(*instance, L"transport"),
                             property(*instance, L"bind"), property(*instance, L"tls-host"))) {
                    entry.queryAgain = now + 30s;
                } else {
                    records_.erase(key);
                }
            } else if (now >= entry.queryAgain) {
                entry.request.reset();
                records_.erase(key);
                entry.queryAgain = now + 2s;
            }
        } else if (now >= entry.queryAgain) {
            auto request = std::make_unique<ResolveRequest>(provider.events, entry.interfaceIndex, entry.name);
            if (request->active) entry.request = std::move(request);
            entry.queryAgain = now + (entry.request ? 6s : 2s);
        }
        ++service;
    }
}
