#pragma once
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

// Process-wide stop for provider retry loops, requested when Steam exits.
// After it, a failed request is not retried and no backoff sleep runs, so
// shutdown waits for at most the HTTP call already in flight instead of a
// full rate-limit backoff (up to about 20 s per request).
namespace CloudProviderStop {
inline std::atomic<bool>& Flag() {
    static std::atomic<bool> flag{false};
    return flag;
}
inline void Request() { Flag().store(true, std::memory_order_release); }
inline bool Requested() { return Flag().load(std::memory_order_acquire); }
}

// Per-thread time budget for work Steam is waiting on. Cloud RPC handlers run on
// Steam's own thread, which stalls until they return (its main-loop watchdog
// fires at 15 s). Under rate limiting, a provider call can otherwise retry and
// sit out the shared cooldown for a minute. While a Scope is active on a thread,
// that thread's provider calls stop retrying, and stop waiting for the cooldown,
// once the budget is spent; the call fails and the handler serves local data,
// as it does offline. Background threads (no Scope) are unaffected.
namespace CloudProviderBudget {
using Clock = std::chrono::steady_clock;

// Whole-RPC budget for the cloud work done while Steam waits.
inline constexpr std::chrono::milliseconds kSteamWait{10000};

// Upload batches (BeginBatch/CompleteBatch) run on Steam's job coroutine, where
// a wait yields to Steam's scheduler instead of stalling its main loop. Under a
// tight provider quota the fresh cloud state a batch needs can take most of a
// minute; failing sooner shows "cloud out of sync" at every game exit.
inline constexpr std::chrono::milliseconds kSteamWaitYielding{90000};

// A deadline that passed this long ago no longer limits anyone. A Scope still
// running that late has blown far past Steam's 15 s watchdog; more likely its
// owner never unwound (a Steam job torn down mid-wait) and left it behind,
// which would otherwise fail every later Steam call on the thread at 0 ms.
inline std::atomic<long long>& StaleAfterMs() {
    static std::atomic<long long> ms{15000};
    return ms;
}

// The open scopes on this thread, each removed by its own id when it ends.
// Steam's job coroutine shares the main thread: a batch's scope can open inside
// another RPC's scope and end after it. Saving and restoring one shared deadline
// would then write back the other RPC's deadline long after that RPC returned,
// and every later Steam call on the thread would start with 0 ms left.
struct OpenScope {
    uint64_t id;
    Clock::time_point deadline;
};
inline std::vector<OpenScope>& OpenScopes() {
    thread_local std::vector<OpenScope> scopes;
    return scopes;
}

// The earliest deadline of this thread's open scopes, or time_point{} if none.
inline Clock::time_point Deadline() {
    auto& scopes = OpenScopes();
    if (scopes.empty()) return Clock::time_point{};
    const auto now = Clock::now();
    const auto stale = std::chrono::milliseconds(StaleAfterMs().load(std::memory_order_relaxed));
    scopes.erase(std::remove_if(scopes.begin(), scopes.end(),
                                [&](const OpenScope& s) { return now - s.deadline > stale; }),
                 scopes.end());
    Clock::time_point earliest{};
    for (const auto& s : scopes)
        if (earliest == Clock::time_point{} || s.deadline < earliest) earliest = s.deadline;
    return earliest;
}

// Sets a deadline on this thread for its lifetime. Nested scopes only tighten
// the budget (the earliest open deadline applies).
class Scope {
public:
    explicit Scope(std::chrono::milliseconds budget) : id_(NextId()) {
        OpenScopes().push_back({id_, Clock::now() + budget});
    }
    ~Scope() {
        auto& scopes = OpenScopes();
        for (auto it = scopes.begin(); it != scopes.end(); ++it)
            if (it->id == id_) { scopes.erase(it); break; }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    static uint64_t NextId() {
        thread_local uint64_t next = 0;
        return ++next;
    }
    uint64_t id_;
};

inline bool Active() { return Deadline() != Clock::time_point{}; }

// Milliseconds left on this thread's budget (0 once spent), or -1 without one.
inline long long RemainingMs() {
    const auto deadline = Deadline();
    if (deadline == Clock::time_point{}) return -1;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - Clock::now()).count();
    return left > 0 ? left : 0;
}

// True when waiting delayMs more would run past this thread's budget.
inline bool WouldExceed(long long delayMs) {
    const long long left = RemainingMs();
    return left >= 0 && delayMs >= left;
}
}

// Work Steam is waiting on that has no time budget of its own: a file download
// Steam requested from the local HTTP server, a cloud-state fetch an RPC waits
// for. Under a tight request quota its provider calls take the next free slot
// ahead of background work (sweeps, stats, cache warming), which can otherwise
// hold the slots for minutes while Steam's request times out.
namespace CloudProviderPriority {
inline int& Depth() {
    thread_local int depth = 0;
    return depth;
}
class Scope {
public:
    Scope() { ++Depth(); }
    ~Scope() { --Depth(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
// Saves in flight: an upload's cloud-state check, uploading its files and
// publishing the new state. Goes before every other call, including other
// Steam-facing ones (changelist checks for other games), so an upload never
// waits behind them for the quota.
inline int& CriticalDepth() {
    thread_local int depth = 0;
    return depth;
}
class CriticalScope {
public:
    CriticalScope() { ++CriticalDepth(); ++Depth(); }
    ~CriticalScope() { --Depth(); --CriticalDepth(); }
    CriticalScope(const CriticalScope&) = delete;
    CriticalScope& operator=(const CriticalScope&) = delete;
};
inline bool IsCritical() { return CriticalDepth() > 0; }

inline bool Active() { return Depth() > 0; }

// The opposite: work that can always wait (stats and playtime sync). Its calls
// go only when no other call is waiting for a slot, so under a tight quota it
// never delays a save.
inline int& LowDepth() {
    thread_local int depth = 0;
    return depth;
}
class LowScope {
public:
    LowScope() { ++LowDepth(); }
    ~LowScope() { --LowDepth(); }
    LowScope(const LowScope&) = delete;
    LowScope& operator=(const LowScope&) = delete;
};
inline bool IsLow() { return LowDepth() > 0 && !Active(); }
}

// Cloud storage provider interface.
// Paths are relative with forward slashes: "{accountId}/{appId}/blobs/{filename}"

class ICloudProvider {
public:
    enum class ExistsStatus { Missing, Exists, Error };

    virtual ~ICloudProvider() = default;

    virtual const char* Name() const = 0;

    virtual bool Init(const std::string& configPath) = 0;

    virtual void Shutdown() = 0;

    virtual bool IsAuthenticated() const = 0;

    virtual bool Upload(const std::string& path,
                        const uint8_t* data, size_t len) = 0;

    struct UploadItem {
        std::string path;
        std::vector<uint8_t> data;
    };

    // Contract: implementations MUST CAS-skip existing blobs (per-file dedup).
    // Skip only on definite Exists; on Missing/Error, upload (CAS is idempotent).
    virtual bool UploadBatch(const std::vector<UploadItem>& items) {
        for (const auto& item : items) {
            if (CheckExists(item.path) == ExistsStatus::Exists) continue;
            if (!Upload(item.path, item.data.data(), item.data.size()))
                return false;
        }
        return true;
    }

    virtual bool Download(const std::string& path,
                          std::vector<uint8_t>& outData) = 0;

    virtual bool Remove(const std::string& path) = 0;

    virtual ExistsStatus CheckExists(const std::string& path) = 0;

    struct FileInfo {
        std::string path;         // relative path (same format as other calls)
        uint64_t    size = 0;     // file size in bytes
        uint64_t    modifiedTime = 0; // Unix timestamp (seconds)
        std::string versionId;        // opaque provider version id ("" if none)
        bool        isLatest = true;  // this is the current version of the key
        bool        isDeleteMarker = false; // a versioning tombstone, not data
    };

    virtual std::vector<FileInfo> List(const std::string& prefix) = 0;

    virtual std::vector<std::string> ListSubfolders(const std::string& prefix) {
        std::vector<std::string> folders;
        ListSubfoldersChecked(prefix, folders);
        return folders;
    }

    // As ListSubfolders, but false means the listing failed rather than the
    // prefix being empty. Callers that report results to a user want this.
    virtual bool ListSubfoldersChecked(const std::string& prefix,
                                       std::vector<std::string>& outFolders) {
        outFolders.clear();
        std::vector<FileInfo> files;
        bool complete = false;
        if (!ListChecked(prefix, files, &complete) || !complete)
            return false;
        for (const auto& f : files) {
            if (f.path.size() <= prefix.size()) continue;
            std::string rest = f.path.substr(prefix.size());
            size_t slash = rest.find('/');
            if (slash == std::string::npos) continue;
            std::string folder = rest.substr(0, slash);
            if (std::find(outFolders.begin(), outFolders.end(), folder) == outFolders.end())
                outFolders.push_back(folder);
        }
        return true;
    }

    virtual bool ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                             bool* outComplete = nullptr) {
        if (outComplete) *outComplete = false;
        outFiles = List(prefix);
        if (outComplete) *outComplete = true;
        return true;
    }

    // A blob found by a global filename search: its full relative path
    // ("{accountId}/{appId}/{filename}") and content.
    struct SearchHit {
        std::string path;
        std::vector<uint8_t> content;
    };

    // Search account for exact filename matches. Default: unsupported (callers fall back to listing).
    virtual std::vector<SearchHit> SearchByName(const std::string& /*filename*/,
                                                bool* outSupported = nullptr) {
        if (outSupported) *outSupported = false;
        return {};
    }

    virtual bool SupportsVersioning() const { return false; }

    virtual bool ListVersions(const std::string& /*path*/,
                              std::vector<FileInfo>& outVersions) {
        outVersions.clear();
        return false;
    }

    virtual bool DownloadVersion(const std::string& path,
                                 const std::string& versionId,
                                 std::vector<uint8_t>& outData) {
        if (versionId.empty()) return Download(path, outData);
        return false;
    }

    // Permanently remove one specific version (by id) of a key, leaving other
    // versions intact. Default: unsupported.
    virtual bool RemoveVersion(const std::string& /*path*/,
                               const std::string& /*versionId*/) {
        return false;
    }

    // Least time, in ms, before `calls` back-to-back requests can all have been
    // sent under the provider's current rate limiting (rest of a pause plus the
    // gaps between calls). 0 when not limited. Lets work Steam is waiting on
    // serve local data at once instead of waiting for a fetch that can't finish.
    virtual uint64_t PacingDelayMs(int /*calls*/) const { return 0; }
};

std::unique_ptr<ICloudProvider> CreateCloudProvider(const std::string& name);

std::string ResolveProviderTokenPath(const std::string& configDir,
                                     const std::string& configJson,
                                     const std::string& provider);
