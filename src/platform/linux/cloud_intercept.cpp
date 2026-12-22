#include "cloud_intercept.h"
#include "log.h"
#include "file_util.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <sstream>
#include <pwd.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <poll.h>
#include <limits.h>
#include "yaml_parser.h"
#include "xdg.h"
#include "linux64_profile.h"

static std::string g_steamPath;
static std::string g_homePath;
static std::atomic<uint32_t> g_accountId{0};
static std::mutex g_mutex;
static std::unordered_set<uint32_t> g_namespaceApps;
static std::mutex g_nsMutex;
static std::atomic<bool> g_initDone{false};
struct WatcherState {
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::thread thread;
};
static WatcherState& Watcher() {
    static auto* state = new WatcherState;
    return *state;
}

// ── Helpers ─────────────────────────────────────────────────────────────

static std::string GetHome() { return XdgHome(); }

static std::string DetectSteamPath() {
    std::string home = GetHome();
    std::string path = home + "/.local/share/Steam/";
    if (std::filesystem::is_directory(path)) return path;
    path = home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam/";
    if (std::filesystem::is_directory(path)) return path;
    path = home + "/.steam/debian-installation/";
    if (std::filesystem::is_directory(path)) return path;
    path = home + "/.steam/steam/";
    if (std::filesystem::is_directory(path)) return path;
    return home + "/.local/share/Steam/";
}

// ── Parse SLSsteam config.yaml ──────────────────────────────────────────

// Returns true and sets outPath if the file was read and DisableCloud == false.
// Adds any newly-seen appIds to g_namespaceApps. Existing entries are never removed.
static bool LoadNamespaceAppsFrom(const std::string& configPath, int* outAdded) {
    auto yaml = ParseYamlFile(configPath);
    if (yaml.empty()) return false;

    auto dcIt = yaml.find("DisableCloud");
    if (dcIt == yaml.end() || !dcIt->second.isBool || dcIt->second.boolVal) {
        LOG("[Linux] DisableCloud enabled/missing - cloud saves blocked by SLSsteam");
        return false;
    }

    auto appsIt = yaml.find("AdditionalApps");
    if (appsIt == yaml.end() || !appsIt->second.isList || appsIt->second.list.empty()) {
        return true;
    }

    int added = 0;
    {
        std::lock_guard<std::mutex> lock(g_nsMutex);
        for (const auto& appStr : appsIt->second.list) {
            char* endp = nullptr;
            unsigned long val = strtoul(appStr.c_str(), &endp, 10);
            if (endp != appStr.c_str() && val > 0 && val <= 0xFFFFFFFF) {
                if (g_namespaceApps.insert((uint32_t)val).second) {
                    ++added;
                }
            }
        }
    }
    if (outAdded) *outAdded = added;
    return true;
}

static std::string LoadNamespaceAppsFromSLSsteam() {
    std::string home = GetHome();

    std::vector<std::string> configPaths = {
        XdgConfigHome() + "/SLSsteam/config.yaml",
        home + "/.var/app/com.valvesoftware.Steam/.config/SLSsteam/config.yaml",
    };

    for (const auto& configPath : configPaths) {
        int added = 0;
        if (!LoadNamespaceAppsFrom(configPath, &added)) continue;
        LOG("[Linux] Reading SLSsteam config: %s", configPath.c_str());
        if (added > 0) {
            LOG("[Linux] Loaded %d apps from AdditionalApps", added);
        } else {
            LOG("[Linux] DisableCloud: no but no AdditionalApps configured");
        }
        return configPath;
    }

    LOG("[Linux] No SLSsteam config found");
    return {};
}

static void WatchSLSsteamConfig(std::string configPath) {
    std::string watchDir = ".";
    std::string targetName = configPath;
    if (auto slash = configPath.find_last_of('/'); slash != std::string::npos) {
        watchDir = configPath.substr(0, slash);
        targetName = configPath.substr(slash + 1);
    }

    int notifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (notifyFd == -1) {
        LOG("[Linux] inotify_init failed: %s", strerror(errno));
        return;
    }
    int wd = inotify_add_watch(notifyFd, watchDir.c_str(),
                               IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    if (wd == -1) {
        LOG("[Linux] inotify_add_watch %s failed: %s", watchDir.c_str(), strerror(errno));
        close(notifyFd);
        return;
    }
    LOG("[Linux] Watching SLSsteam config dir for changes: %s (target: %s)",
        watchDir.c_str(), targetName.c_str());

    alignas(inotify_event) char buf[sizeof(inotify_event) + NAME_MAX + 1];
    while (!Watcher().stopping.load(std::memory_order_acquire)) {
        pollfd descriptor{notifyFd, POLLIN, 0};
        const int ready = poll(&descriptor, 1, 200);
        if (Watcher().stopping.load(std::memory_order_acquire)) break;
        if (!ready) continue;
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!(descriptor.revents & POLLIN)) break;
        ssize_t n = read(notifyFd, buf, sizeof(buf));
        if (n <= 0) {
            if (n == -1 && (errno == EINTR || errno == EAGAIN)) continue;
            break;
        }
        bool hit = false;
        for (char* p = buf; p < buf + n; ) {
            auto* ev = reinterpret_cast<inotify_event*>(p);
            if (ev->len > 0 && targetName == ev->name) hit = true;
            p += sizeof(inotify_event) + ev->len;
        }
        if (!hit) continue;
        int added = 0;
        if (LoadNamespaceAppsFrom(configPath, &added) && added > 0) {
            LOG("[Linux] SLSsteam config change: registered %d new namespace app(s)", added);
        }
    }

    inotify_rm_watch(notifyFd, wd);
    close(notifyFd);
}

// Parse loginusers.vdf for account ID (MostRecent > AutoLogin > Timestamp)

static uint32_t LoadAccountIdFromLoginUsers() {
    std::string steamPath = DetectSteamPath();
    std::string vdfPath = steamPath + "config/loginusers.vdf";

    std::ifstream f(vdfPath);
    if (!f) {
        LOG("[Linux] Cannot open loginusers.vdf at %s", vdfPath.c_str());
        return 0;
    }

    std::string line;
    uint64_t mostRecentSteamId = 0;
    uint64_t autoLoginSteamId = 0;
    uint64_t newestTimestampSteamId = 0;
    uint64_t newestTimestamp = 0;
    uint64_t currentSteamId = 0;
    bool inUser = false;
    int braceDepth = 0;

    while (std::getline(f, line)) {
        // Trim
        size_t start = line.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) continue;
        std::string trimmed = line.substr(start);

        if (trimmed == "{") {
            braceDepth++;
            continue;
        }
        if (trimmed == "}") {
            braceDepth--;
            if (braceDepth == 1) inUser = false;
            continue;
        }

        // At depth 1, look for SteamID64 keys (quoted numbers)
        if (braceDepth == 1 && trimmed.size() > 2 && trimmed[0] == '"') {
            size_t endQuote = trimmed.find('"', 1);
            if (endQuote != std::string::npos) {
                std::string key = trimmed.substr(1, endQuote - 1);
                // Check if it's a numeric SteamID64
                char* endp = nullptr;
                uint64_t sid = strtoull(key.c_str(), &endp, 10);
                if (endp == key.c_str() + key.size() && sid > 76561197960265728ULL) {
                    currentSteamId = sid;
                    inUser = true;
                }
            }
        }

        // At depth 2, look for selection markers
        if (inUser && braceDepth == 2) {
            if (trimmed.find("\"MostRecent\"") != std::string::npos &&
                trimmed.find("\"1\"") != std::string::npos) {
                mostRecentSteamId = currentSteamId;
            }
            if (trimmed.find("\"AutoLogin\"") != std::string::npos &&
                trimmed.find("\"1\"") != std::string::npos) {
                autoLoginSteamId = currentSteamId;
            }
            static const std::string kTimestamp = "\"Timestamp\"";
            if (trimmed.find(kTimestamp) != std::string::npos) {
                size_t vStart = trimmed.find('"', trimmed.find(kTimestamp) + kTimestamp.size());
                if (vStart != std::string::npos) {
                    size_t vEnd = trimmed.find('"', vStart + 1);
                    if (vEnd != std::string::npos) {
                        std::string tsStr = trimmed.substr(vStart + 1, vEnd - vStart - 1);
                        char* endp = nullptr;
                        uint64_t ts = strtoull(tsStr.c_str(), &endp, 10);
                        if (endp == tsStr.c_str() + tsStr.size() && ts > newestTimestamp) {
                            newestTimestamp = ts;
                            newestTimestampSteamId = currentSteamId;
                        }
                    }
                }
            }
        }
    }

    // Priority: MostRecent > AutoLogin > highest Timestamp
    uint64_t selected = mostRecentSteamId;
    const char* method = "MostRecent";
    if (selected == 0) {
        selected = autoLoginSteamId;
        method = "AutoLogin";
    }
    if (selected == 0) {
        selected = newestTimestampSteamId;
        method = "Timestamp";
    }

    if (selected == 0) {
        LOG("[Linux] No user found in loginusers.vdf (tried MostRecent, AutoLogin, Timestamp)");
        return 0;
    }

    uint32_t accountId = (uint32_t)(selected & 0xFFFFFFFF);
    LOG("[Linux] Bootstrapped accountId=%u from SteamID64=%llu via %s (loginusers.vdf)",
        accountId, (unsigned long long)selected, method);
    return accountId;
}

// ── Public API ──────────────────────────────────────────────────────────

namespace CloudIntercept {

void InitLinux() {
    bool expected = false;
    if (!g_initDone.compare_exchange_strong(expected, true)) return;

    g_homePath = GetHome();

    // Detect Steam path
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_steamPath = DetectSteamPath();
    }
    LOG("[Linux] Steam path: %s", g_steamPath.c_str());

    // Bootstrap account ID from loginusers.vdf
    uint32_t accountId = LoadAccountIdFromLoginUsers();
    uint32_t unresolved = 0;
    if (accountId != 0) g_accountId.compare_exchange_strong(unresolved, accountId);

    // Load namespace apps from SLSsteam config and watch for changes.
    std::string watchedPath = LoadNamespaceAppsFromSLSsteam();
    if (!watchedPath.empty()) {
        std::lock_guard<std::mutex> lock(Watcher().mutex);
        if (!Watcher().stopping.load(std::memory_order_acquire))
            Watcher().thread = std::thread(WatchSLSsteamConfig, watchedPath);
    }
}

bool IsNamespaceApp(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_nsMutex);
    return g_namespaceApps.count(appId) > 0;
}

void RegisterNamespaceApp(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_nsMutex);
    if (g_namespaceApps.insert(appId).second) {
        LOG("[Linux] Dynamically registered namespace app: %u", appId);
    }
}

bool HasNamespaceApps() {
    std::lock_guard<std::mutex> lock(g_nsMutex);
    return !g_namespaceApps.empty();
}

std::vector<uint32_t> GetNamespaceApps() {
    std::lock_guard<std::mutex> lock(g_nsMutex);
    return std::vector<uint32_t>(g_namespaceApps.begin(), g_namespaceApps.end());
}

std::string GetSteamPath() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_steamPath.empty())
        g_steamPath = DetectSteamPath();
    return g_steamPath;
}

static thread_local uint32_t g_requestAccount = 0;
AccountScope::AccountScope(uint32_t accountId) : previous_(g_requestAccount) {
    g_requestAccount = accountId;
}
AccountScope::~AccountScope() { g_requestAccount = previous_; }

uint32_t GetAccountId() {
    return g_requestAccount ? g_requestAccount : GetCurrentAccountId();
}
uint32_t GetCurrentAccountId() { return g_accountId.load(std::memory_order_acquire); }

uint32_t GetNativeAccountId(void* user) {
    // CUser vtable slot 5 is mov rax,[rdi+0x242]; ret.
    // The same packed SteamID is put into CCM message headers from CUser+0x50.
    constexpr unsigned char getter[] = {0x48,0x8b,0x87,0x42,0x02,0x00,0x00,0xc3};
    void* vtable = nullptr;
    uint64_t steamId = 0;
    const auto* profile = Linux64::Active();
    if (!user || !profile || !Linux64::Match(profile->steamIdGetter, getter, sizeof(getter)) ||
        !Linux64::Read(user, &vtable, sizeof(vtable)) ||
        vtable != Linux64::Resolve(profile->userVtable, sizeof(void*), false) ||
        !Linux64::Read(static_cast<uint8_t*>(user) + 0x242, &steamId, sizeof(steamId))) return 0;
    const auto universe = steamId >> 56;
    const auto accountType = (steamId >> 52) & 0xf;
    const auto instance = (steamId >> 32) & 0xfffff;
    return universe >= 1 && universe <= 4 && accountType == 1 && instance == 1
        ? static_cast<uint32_t>(steamId) : 0;
}

void SetAccountId(uint32_t id) {
    g_accountId.store(id, std::memory_order_release);
    LOG("[Linux] Account ID set: %u", id);
}

void SetSteamPath(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_steamPath = path;
    if (!g_steamPath.empty() && g_steamPath.back() != '/')
        g_steamPath += '/';
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(Watcher().mutex);
    Watcher().stopping.store(true, std::memory_order_release);
    // The watcher alone owns/closes its fd. A bounded poll avoids a blocked
    // read and descriptor reuse races during shutdown.
    if (Watcher().thread.joinable()) Watcher().thread.join();
    LOG("[Linux] CloudIntercept shutdown");
}

} // namespace CloudIntercept
