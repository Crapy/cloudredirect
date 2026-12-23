#include "rpc_handlers.h"
#include "metadata_sync.h"
#include "autocloud_scan.h"
#include "autocloud_util.h"
#include "batch_tracker.h"
#include "cloud_intercept.h"
#include "local_storage.h"
#include "manifest_store.h"
#include "http_server.h"
#include "http_util.h"
#include "cloud_staging.h"
#include "cloud_work_queue.h"
#include "app_state.h"
#include "cloud_storage.h"
#include "coop_yield.h"
#include "notes.h"
#include "pending_ops_journal.h"
#include "file_util.h"
#include "remotecache_repair.h"
#include "save_snapshots.h"
#include "steam_kv_injector.h"
#include "vdf.h"
#include "log.h"
#include "json.h"
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <unistd.h>
extern "C" void CR_SetCrashContext(const char* hook, const char* method, uint32_t appId);
#endif

namespace CloudIntercept {

// Defined with the publish helpers before HandleCompleteBatch.
void MaybeStartCatchUpPublish(uint32_t accountId, uint32_t appId,
                              uint64_t localCN, uint64_t cloudCN);
static bool NoteCutOffUpload(uint32_t accountId, uint32_t appId,
                             const CloudStorage::Manifest* cloud, bool batchStarts = false);
namespace {  // defined with the publish helpers below
static std::string PendingPublishPath(uint32_t accountId, uint32_t appId);
static bool IsPendingPublishKnown(uint32_t accountId, uint32_t appId);
static std::string OutdatedCopiesPath(uint32_t accountId, uint32_t appId);
static bool HasPendingPublishFor(uint32_t accountId, uint32_t appId, uint64_t cn);
static uint64_t OwnPublishedCN(uint32_t accountId, uint32_t appId);
static uint64_t LastSharedCN(uint32_t accountId, uint32_t appId);
// The local CN, and whether a commit behind it is still being decided on.
struct WaitingCommit {
    uint64_t localCN = 0;
    bool unsettled = false;
};
static WaitingCommit SettleWaitingCommit(uint32_t accountId, uint32_t appId, uint64_t cloudCN,
                                         bool batchStarts = false);
static void FinishInterruptedCommit(uint32_t accountId, uint32_t appId);
static bool RequireFullList(uint32_t accountId, uint32_t appId,
                            const std::unordered_map<std::string, std::string>& shaOf = {});
// What Steam must not take from the cloud: copies older than this device's file, because
// the newer version never got there and can't be sent any more.
struct OutdatedCopies {
    std::unordered_map<std::string, std::string> shaOf;   // file name -> SHA of the copy
    // Steam counts files as synced that the cloud never got. It has to be given a full
    // list once: it then keeps those that aren't on it and uploads them after the next
    // game, and replaces those another device's save has a version of.
    bool fullListDue = false;
    uint64_t fullListCn = 0;   // it was given one, and has this CN once it has taken that ...
    bool hadThatCn = false;    // ... unless it had it before: then another request of it tells
};
static OutdatedCopies CurrentOutdatedCopies(uint32_t accountId, uint32_t appId,
                                            const CloudStorage::Manifest& cloud);
static bool IsOutdated(const OutdatedCopies& outdated, const std::string& name,
                       const std::vector<uint8_t>& sha);
static bool ApplyWaitingCommit(uint32_t accountId, uint32_t appId, uint64_t localCN,
                               CloudStorage::Manifest& files);
static std::string OutdatedCopiesPath(uint32_t accountId, uint32_t appId);
static void ConfirmFullList(uint32_t accountId, uint32_t appId, uint64_t clientCN);
static bool NeedsFullListAgain(uint32_t accountId, uint32_t appId);
static void NoteFilesInCloud(uint32_t accountId, uint32_t appId, const CloudStorage::CloudAppState& cloud,
                             uint64_t clientCN, const std::vector<LocalStorage::FileEntry>& told);
static void LeaveOutOutdatedCopies(uint32_t accountId, uint32_t appId,
                                   const OutdatedCopies& outdated, bool fromCloud, bool fullList,
                                   uint64_t clientCN, uint64_t serverCN,
                                   std::vector<LocalStorage::FileEntry>& files);
}

// The app lock, but not for longer than Steam can wait for the answer: a publish on a
// slow provider can hold it for minutes. Check owns_lock().
static std::unique_lock<std::mutex> LockWhileSteamWaits(std::mutex& mtx) {
    std::unique_lock<std::mutex> lock(mtx, std::defer_lock);
    CoopYield::PumpUntil([&lock] {
        return lock.try_lock() || CloudProviderBudget::RemainingMs() == 0;
    });
    return lock;
}

// per-app upload batch tracking -- state lives in batch_tracker.cpp

static std::mutex g_conflictMutex;
static std::unordered_set<uint64_t> g_conflictKeepLocal;
// Apps whose next upload may replace cloud versions this device never had: the
// user chose this device's copy in Steam's conflict prompt. Cleared by that upload.
static std::unordered_set<uint64_t> g_conflictOverwriteAllowed;

// Apps whose upload batch is starting. The batch's own publish carries a commit
// that is still waiting to reach the cloud, so no catch-up publish may start
// alongside it (the cloud fetch in BeginBatch would otherwise trigger one). The mutex
// is also held while starting a resumed publish, so an app never has two.
static std::mutex& g_batchStartingMutex = *new std::mutex();
static std::unordered_set<uint64_t>& g_batchStarting = *new std::unordered_set<uint64_t>();
namespace {
struct BatchStartingScope {
    explicit BatchStartingScope(uint64_t appKey) : key(appKey) {
        std::lock_guard<std::mutex> lock(g_batchStartingMutex);
        g_batchStarting.insert(key);
    }
    ~BatchStartingScope() {
        std::lock_guard<std::mutex> lock(g_batchStartingMutex);
        g_batchStarting.erase(key);
    }
    BatchStartingScope(const BatchStartingScope&) = delete;
    BatchStartingScope& operator=(const BatchStartingScope&) = delete;
    const uint64_t key;
};
} // namespace

void RecordConflictResolution(uint32_t appId, bool choseLocal) {
    const uint64_t key = (static_cast<uint64_t>(GetAccountId()) << 32) | appId;
    std::lock_guard<std::mutex> lock(g_conflictMutex);
    if (choseLocal) g_conflictOverwriteAllowed.insert(key);
    else g_conflictOverwriteAllowed.erase(key);
    if (choseLocal) {
        g_conflictKeepLocal.insert(key);
        LOG("[NS] ConflictResolution app=%u: user chose keep-local, will skip pre-restore", appId);
    } else {
        g_conflictKeepLocal.erase(key);
        LOG("[NS] ConflictResolution app=%u: user chose keep-cloud", appId);
    }
}

bool ConsumeConflictLocalChoice(uint32_t appId) {
    const uint64_t key = (static_cast<uint64_t>(GetAccountId()) << 32) | appId;
    std::lock_guard<std::mutex> lock(g_conflictMutex);
    return g_conflictKeepLocal.erase(key) > 0;
}

// Per-(account,app) cleanNames with confirmed-present remotecache.vdf rows.
// Pre-seeded persiststate=0 closes Steam's reconcile false-delete window.
static std::mutex g_remotecacheRepairMutex;
static std::unordered_map<uint64_t, std::unordered_set<std::string>> g_remotecachePlantedRows;

// Per-(account,app) IO lock for read+atomic-write of remotecache.vdf.
static std::mutex g_remotecacheRepairIoMapMutex;
static std::unordered_map<uint64_t, std::shared_ptr<std::mutex>> g_remotecacheRepairIoMutexes;

static std::shared_ptr<std::mutex> AcquireRemotecacheRepairIoMutex(uint64_t appKey) {
    std::lock_guard<std::mutex> lock(g_remotecacheRepairIoMapMutex);
    auto& slot = g_remotecacheRepairIoMutexes[appKey];
    if (!slot) slot = std::make_shared<std::mutex>();
    return slot;
}

static bool RequireAccountId(const char* op, uint32_t appId, uint32_t& accountId) {
    // Brief wait for the network thread to publish g_steamId.
    constexpr uint64_t timeoutMs = 200;
    constexpr uint32_t sleepMs = 5;

#ifdef _WIN32
    ULONGLONG deadline = GetTickCount64() + timeoutMs;
    do {
        accountId = GetAccountId();
        if (accountId != 0) return true;
        Sleep(sleepMs);
    } while (GetTickCount64() < deadline);
#else
    auto start = std::chrono::steady_clock::now();
    do {
        accountId = GetAccountId();
        if (accountId != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    } while (std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count() < (int64_t)timeoutMs);
#endif

    LOG("[NS] %s app=%u no Steam account ID after %llums -- returning safe no-op",
        op, appId, timeoutMs);
    return false;
}

// Clamp file sizes at the wire boundary; Steam's protobuf fields are uint32.
static uint32_t ClampFileSizeToUint32(uint64_t rawSize, const char* fieldName,
                                      uint32_t appId, const std::string& filename) {
    if (rawSize > 0xFFFFFFFFull) {
        LOG("[Wire] %s for app %u file '%s' is %llu bytes; "
            "Steam's protobuf field is uint32, clamping to UINT32_MAX",
            fieldName, appId, filename.c_str(), (unsigned long long)rawSize);
        return 0xFFFFFFFFu;
    }
    return static_cast<uint32_t>(rawSize);
}


static void SetRpcCrashContext(const char* phase, const char* method, uint32_t appId) {
#ifndef _WIN32
    CR_SetCrashContext(phase, method, appId);
#else
    (void)phase;
    (void)method;
    (void)appId;
#endif
}

// Shutdown

void ShutdownRpcHandlers() {
}

// Track (account, app) pairs that received a full manifest this session. (These four
// are never destroyed: publish threads use them while Steam exits.)
static std::unordered_set<uint64_t>& g_fullManifestSentApps = *new std::unordered_set<uint64_t>();
static std::mutex& g_fullManifestSentMutex = *new std::mutex();
// Those that got one because they needed it (OutdatedCopies::fullListDue). Same mutex.
static std::unordered_set<uint64_t> g_fullListGiven;

// Per-(account, app) cached CN and buildId for the fast repeat-call path.
static std::unordered_map<uint64_t, uint64_t>& g_cachedCloudCN =
    *new std::unordered_map<uint64_t, uint64_t>();
static std::unordered_map<uint64_t, uint64_t>& g_cachedAppBuildIdHwm =
    *new std::unordered_map<uint64_t, uint64_t>();

static uint64_t GetCachedCloudCN(uint32_t accountId, uint32_t appId) {
    auto it = g_cachedCloudCN.find(MakeAppAccountKey(accountId, appId));
    return (it != g_cachedCloudCN.end()) ? it->second : 0;
}
static uint64_t GetCachedAppBuildIdHwm(uint32_t accountId, uint32_t appId) {
    auto it = g_cachedAppBuildIdHwm.find(MakeAppAccountKey(accountId, appId));
    return (it != g_cachedAppBuildIdHwm.end()) ? it->second : 0;
}

// The CN Steam said it has in its last changelist request, per app.
static std::unordered_map<uint64_t, uint64_t> g_steamCN;
static std::mutex g_steamCNMutex;
// 0 if it hasn't asked yet.
static uint64_t SteamCN(uint64_t appKey) {
    std::lock_guard<std::mutex> lock(g_steamCNMutex);
    const auto steam = g_steamCN.find(appKey);
    return steam == g_steamCN.end() ? 0 : steam->second;
}

// The files Steam was last told of, and the CN it has once it has taken that list. An upload
// of one of them then proves that Steam knows this version: else it would have downloaded it
// or asked the player.
struct ToldFiles {
    uint64_t cn = 0;
    std::unordered_map<std::string, std::vector<uint8_t>> shaOf;
};
static std::mutex g_toldFilesMutex;
static std::unordered_map<uint64_t, ToldFiles>& g_toldFiles =
    *new std::unordered_map<uint64_t, ToldFiles>();

// Steam asks again. If it doesn't have that CN, it hasn't taken the list (yet).
static void CheckToldFiles(uint64_t appKey, uint64_t clientCN) {
    std::lock_guard<std::mutex> lock(g_toldFilesMutex);
    const auto told = g_toldFiles.find(appKey);
    if (told != g_toldFiles.end() && told->second.cn != clientCN) g_toldFiles.erase(told);
}
static void NoteToldFiles(uint64_t appKey, uint64_t serverCN, bool fullList,
                          const std::vector<LocalStorage::FileEntry>& files) {
    if (files.empty()) return;
    std::lock_guard<std::mutex> lock(g_toldFilesMutex);
    auto& told = g_toldFiles[appKey];
    if (fullList) told.shaOf.clear();
    told.cn = serverCN;
    for (const auto& f : files) told.shaOf[f.filename] = f.deleted ? std::vector<uint8_t>() : f.sha;
}
// Steam downloads it, so it didn't have it. Whether it gets it shows in the cached copy.
static void ForgetToldFile(uint64_t appKey, const std::string& name) {
    std::lock_guard<std::mutex> lock(g_toldFilesMutex);
    const auto told = g_toldFiles.find(appKey);
    if (told != g_toldFiles.end()) told->second.shaOf.erase(name);
}
static bool SteamKnowsVersion(uint64_t appKey, uint64_t cloudCN, const std::string& name,
                              const std::vector<uint8_t>& sha) {
    std::lock_guard<std::mutex> lock(g_toldFilesMutex);
    const auto told = g_toldFiles.find(appKey);
    if (told == g_toldFiles.end() || told->second.cn != cloudCN) return false;
    const auto file = told->second.shaOf.find(name);
    return file != told->second.shaOf.end() && file->second == sha;
}

// The next changelist looks at the cloud again and lists every file.
static void ForgetSentManifest(uint32_t accountId, uint32_t appId) {
    const uint64_t cacheKey = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
    g_fullManifestSentApps.erase(cacheKey);
    g_cachedCloudCN.erase(cacheKey);
    g_cachedAppBuildIdHwm.erase(cacheKey);
}

// Per-app root tokens (e.g., "%GameInstall%") seen on uploads.
static std::unordered_map<uint64_t, std::unordered_set<std::string>> g_appRootTokens;
static std::mutex g_rootTokenMutex;

// Per-app file -> root-token. Each file is emitted only under its upload token.
static std::unordered_map<uint64_t, std::unordered_map<std::string, std::string>> g_fileTokens;
static std::mutex g_fileTokensMutex;

// Apps with batch-dirty file tokens; persisted once at HandleCompleteBatch.
static std::unordered_set<uint64_t> g_fileTokensDirtyApps;
static std::mutex g_fileTokensDirtyMutex;

// Per-batch AutoCloud canonical root map: resolve once, reuse across begin/commit.
static std::unordered_map<uint64_t, std::unordered_map<std::string, std::string>> g_batchCanonicalTokens;
// Tracked separately so an empty map still counts as "prepared" (avoids
// re-hitting the provider on every per-file commit).
static std::unordered_set<uint64_t> g_batchTokensPrepared;
static std::mutex g_batchCanonicalTokensMutex;

// Serializes token load-merge-save cycles.
static std::mutex g_tokenCaptureMutex;

static bool EnsureVdfSectionPath(std::string& vdfContent,
                                  const char* const* sections,
                                  size_t sectionCount);

// Cloud sync-icon state (last_sync_state) was never wired up: SetCloudSyncState
// had no callers, so the icon writer is dead code. Retained as a no-op to keep
// the OnUnload contract; the value is only read by Steam's UI, never by us.
void FlushPendingSyncStates() {}

// Namespace apps may lack PICS data (ufs.quota/maxnumfiles default to 0,
// causing over-quota eviction). Inject cached PICS values or fallback.
static constexpr uint64_t kFallbackQuotaBytes = 1073741824ULL; // 1 GB
static constexpr uint32_t kFallbackMaxFiles   = 10000;

// Number of savefiles rules declared for this app. 2+ rules resolving to the same
// dir trigger native's multi-root collision (see ApplyNativeOverQuotaEviction).
static uint32_t CountSaveFilesRules(uint32_t accountId, uint32_t appId) {
    std::string steamPath = CloudIntercept::GetSteamPath();
    if (steamPath.empty()) return 0;
    try {
        auto rules = AutoCloudScan::GetRules(steamPath, appId, accountId);
        return static_cast<uint32_t>(rules.size());
    } catch (...) {
        return 0;
    }
}

// Fixed, idempotent per-root budget: generous enough that any real save game stays
// under it, and not derived from the live value (deriving from the current cap
// compounds: 20->80->320...).
static constexpr uint32_t kCollisionFilesPerRoot = 256;
static constexpr uint64_t kCollisionBytesPerRoot = 64ull * 1024 * 1024; // 64 MB

// Effective quota after multi-root collision floor (2+ rules -> same dir).
// Used by both quota injection and eviction prediction.
static void EffectiveQuotaForCollision(uint32_t accountId, uint32_t appId,
                                       uint32_t picsFiles, uint64_t picsBytes,
                                       uint32_t& outFiles, uint64_t& outBytes) {
    outFiles = picsFiles;
    outBytes = picsBytes;
    uint32_t ruleCount = CountSaveFilesRules(accountId, appId);
    if (ruleCount < 2) return;
    uint32_t floorFiles = ruleCount * kCollisionFilesPerRoot;
    uint64_t floorBytes = (uint64_t)ruleCount * kCollisionBytesPerRoot;
    if (floorFiles > outFiles) outFiles = floorFiles;
    if (floorBytes > outBytes) outBytes = floorBytes;
}

static bool EnsureAppQuotaInjected(uint32_t accountId, uint32_t appId,
                                   CloudStorage::CloudAppState* cloudState) {
    if (!SteamKvInjector::IsReady()) {
        LOG("[NS] EnsureAppQuotaInjected app=%u: KV injector not ready", appId);
        return false;
    }

    // Multi-root collision (2+ rules -> same dir): raise maxnumfiles floor below
    // to prevent native's double-count eviction. See ApplyNativeOverQuotaEviction.

    uint64_t existingQuota = 0;
    uint32_t existingFiles = 0;
    bool readOk = SteamKvInjector::ReadAppQuota(appId, existingQuota, existingFiles);

        if (readOk && existingQuota > 0 && existingFiles > 0) {
        if (cloudState &&
            (cloudState->quota.quotaBytes != existingQuota ||
             cloudState->quota.maxNumFiles != existingFiles)) {
            cloudState->quota.quotaBytes = existingQuota;
            cloudState->quota.maxNumFiles = existingFiles;
            cloudState->quota.fetchedAtUnix = static_cast<uint64_t>(time(nullptr));
            cloudState->quota.lastSeenBuildId = cloudState->appBuildId;
            LOG("[NS] EnsureAppQuotaInjected app=%u: caching PICS quota=%llu files=%u (publish deferred to next batch)",
                appId, (unsigned long long)existingQuota, existingFiles);
            // Quota persisted on next CompleteBatch; async publish risks overwriting newer state.
        }
        LOG("[NS] EnsureAppQuotaInjected app=%u: Steam has quota=%llu files=%u",
            appId, (unsigned long long)existingQuota, existingFiles);

        // Multi-root collision floor: raise live maxnumfiles to match eviction logic.
        {
            uint32_t effFiles; uint64_t effBytes;
            EffectiveQuotaForCollision(accountId, appId, existingFiles, existingQuota,
                                       effFiles, effBytes);
            if (effFiles > existingFiles) {
                LOG("[NS] EnsureAppQuotaInjected app=%u: multi-root collision -- "
                    "raising maxnumfiles %u -> %u, quota -> %llu",
                    appId, existingFiles, effFiles, (unsigned long long)effBytes);
                SteamKvInjector::EnsureMaxNumFilesFloor(appId, effFiles, effBytes);
                // Do NOT write the inflated floor into cloudState->quota: that value
                // propagates cross-machine and must stay the real developer PICS
                // value (already cached above).
            }
        }
        return true;
    }

    uint64_t injectQuota = kFallbackQuotaBytes;
    uint32_t injectFiles = kFallbackMaxFiles;
    const char* source = "fallback";

    if (cloudState && CloudStorage::QuotaConfigIsUsable(cloudState->quota)) {
        injectQuota = cloudState->quota.quotaBytes;
        injectFiles = cloudState->quota.maxNumFiles;
        source = "cached";
    }

    LOG("[NS] EnsureAppQuotaInjected app=%u: no PICS quota (readOk=%d existing=%llu/%u) "
        "-- injecting %s %lluB / %u files",
        appId, readOk ? 1 : 0,
        (unsigned long long)existingQuota, existingFiles,
        source, (unsigned long long)injectQuota, injectFiles);

    return SteamKvInjector::InjectAppQuota(appId, injectQuota, injectFiles);
}

// Inject savefiles rules so AC exit-sync builds a valid file-root tree.
// Without this, namespace apps get all files deleted ("no longer matches patterns").
//
// Not memoized: Steam can rebuild an app's in-memory appinfo at any time, dropping rules
// we injected, and a one-shot flag would then leave the exit sync with no rule. The
// injector skips a populated savefiles node, so repeating it is idempotent; the mutex
// only keeps two RPC threads from editing the same KV together.
static std::mutex g_saveFilesInjectedMutex;

static void EnsureSaveFilesInjected(uint32_t appId) {
    if (!SteamKvInjector::IsReady()) return;

    std::string steamPath = CloudIntercept::GetSteamPath();
    if (steamPath.empty()) return;

    auto rules = AutoCloudScan::GetRules(steamPath, appId);
    if (rules.empty()) return;

    std::vector<SteamKvInjector::SaveFileRule> kvRules;
    kvRules.reserve(rules.size());
    for (const auto& r : rules) {
        SteamKvInjector::SaveFileRule sr;
        sr.root = r.root;
        sr.path = r.path;
        sr.pattern = r.pattern;
        sr.recursive = r.recursive;
        sr.platforms = r.platforms;
        kvRules.push_back(std::move(sr));
    }

    std::lock_guard<std::mutex> lock(g_saveFilesInjectedMutex);
    SteamKvInjector::InjectSaveFiles(appId, kvRules);
}

// g_lastVerifiedCN removed -- session lock in unified state file prevents concurrent writes.

// Strip Steam root token prefix plus any \r\n between token and path.
// Sanitize control chars in RPC-sourced strings before logging to prevent log injection.
static std::string SanitizeForLog(const std::string& s) {
    std::string out = s;
    for (auto& c : out) { if (c == '\n' || c == '\r') c = '?'; }
    return out;
}

static std::string StripRootToken(const std::string& filename) {
    if (filename.size() >= 2 && filename[0] == '%') {
        size_t end = filename.find('%', 1);
        if (end != std::string::npos && end + 1 < filename.size()) {
            size_t start = end + 1;
            while (start < filename.size() && (filename[start] == '\r' || filename[start] == '\n'))
                ++start;
            return filename.substr(start);
        }
    }
    return filename;
}

// Extract the root token (e.g., "%GameInstall%") or empty string.
static std::string ExtractRootToken(const std::string& filename) {
    if (filename.size() >= 2 && filename[0] == '%') {
        size_t end = filename.find('%', 1);
        if (end != std::string::npos && end + 1 < filename.size()) {
            return filename.substr(0, end + 1);
        }
    }
    return "";
}

static void PrepareBatchCanonicalTokens(uint32_t accountId, uint32_t appId) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    {
        std::lock_guard<std::mutex> lock(g_batchCanonicalTokensMutex);
        // Already prepared this batch (even if empty) -- skip the provider load.
        if (g_batchTokensPrepared.count(key)) return;
    }

    // File->root-token mappings are persisted to disk by the upload path; load
    // them directly. (Previously also checked the AutoCloud bootstrap's in-memory
    // cache, but that component is gone -- disk is the single source of truth.)
    std::unordered_map<std::string, std::string> tokens =
        CloudStorage::LoadFileTokens(accountId, appId);

    std::lock_guard<std::mutex> lock(g_batchCanonicalTokensMutex);
    // Mark prepared unconditionally so an empty result is cached too.
    g_batchTokensPrepared.insert(key);
    if (!tokens.empty())
        g_batchCanonicalTokens.emplace(key, std::move(tokens));
}

static void ClearBatchCanonicalTokens(uint32_t accountId, uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_batchCanonicalTokensMutex);
    uint64_t key = MakeAppAccountKey(accountId, appId);
    g_batchCanonicalTokens.erase(key);
    g_batchTokensPrepared.erase(key);
}

static std::string CanonicalizeUploadRootToken(uint32_t accountId, uint32_t appId,
                                               const std::string& cleanName,
                                               const std::string& fallbackToken) {
    if (cleanName.empty()) return fallbackToken;

    // Check batch cache first (populated by PrepareBatchCanonicalTokens)
    std::string canonical;
    bool foundCanonical = false;
    {
        std::lock_guard<std::mutex> lock(g_batchCanonicalTokensMutex);
        auto appIt = g_batchCanonicalTokens.find(MakeAppAccountKey(accountId, appId));
        if (appIt != g_batchCanonicalTokens.end()) {
            auto tokenIt = appIt->second.find(cleanName);
            if (tokenIt != appIt->second.end()) {
                canonical = tokenIt->second;
                foundCanonical = true;
            }
        }
    }

    if (!foundCanonical) return fallbackToken;
    if (canonical != fallbackToken) {
        LOG("[NS-TOK] Canonicalized upload token for account %u app %u file %s: %s -> %s",
            accountId, appId, cleanName.c_str(), fallbackToken.c_str(), canonical.c_str());
    }
    return canonical;
}

// Capture a per-app root token seen on an upload. Serializes against
// concurrent persist operations; unions memory + disk before save.
static bool TryCaptureRootToken(uint32_t accountId, uint32_t appId, const std::string& token) {
    if (token.empty()) return false;

    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> captureLock(g_tokenCaptureMutex);

    bool isNew = false;
    std::unordered_set<std::string> memorySnapshot;
    {
        std::lock_guard<std::mutex> lock(g_rootTokenMutex);
        auto& tokenSet = g_appRootTokens[key];
        auto result = tokenSet.insert(token);
        isNew = result.second;
        if (isNew) {
            LOG("[NS-TOK] Captured root token for account %u app %u: %s (now %zu tokens)",
                accountId, appId, token.c_str(), tokenSet.size());
            memorySnapshot = tokenSet;
        }
    }
    if (!isNew) return false;

    auto diskTokens = LocalMetadataStore::LoadRootTokens(accountId, appId);
    size_t memoryOnlyCount = memorySnapshot.size();
    memorySnapshot.insert(diskTokens.begin(), diskTokens.end());
    if (memorySnapshot.size() > memoryOnlyCount) {
        LOG("[NS-TOK] Merged %zu extra root token(s) from disk for account %u app %u during capture",
            memorySnapshot.size() - memoryOnlyCount, accountId, appId);
        std::lock_guard<std::mutex> lock(g_rootTokenMutex);
        auto& tokenSet = g_appRootTokens[key];
        tokenSet.insert(memorySnapshot.begin(), memorySnapshot.end());
        memorySnapshot = tokenSet;
    }
    if (!CloudStorage::SaveRootTokens(accountId, appId, memorySnapshot)) {
        LOG("[TryCaptureRootToken] root_token.dat local persist FAILED app %u -- in-memory set diverges from disk", appId);
    }
    return isNew;
}

// Record which root token a file was uploaded under.
static bool RecordFileToken(uint32_t accountId, uint32_t appId, const std::string& cleanName, const std::string& token) {
    if (cleanName.empty()) return false;
    if (IsReservedBlobFilename(cleanName)) return false;
    std::lock_guard<std::mutex> lock(g_fileTokensMutex);
    auto& fileTokens = g_fileTokens[MakeAppAccountKey(accountId, appId)];
    auto it = fileTokens.find(cleanName);
    if (it != fileTokens.end() && it->second == token) return false;
    fileTokens[cleanName] = token;
    LOG("[NS-FT] Recorded file token: account=%u app=%u file=%s token=%s",
        accountId, appId, cleanName.c_str(), token.c_str());
    return true;
}

// Remove a file's token mapping (called on delete).
static bool RemoveFileToken(uint32_t accountId, uint32_t appId, const std::string& cleanName) {
    std::lock_guard<std::mutex> lock(g_fileTokensMutex);
    auto appIt = g_fileTokens.find(MakeAppAccountKey(accountId, appId));
    if (appIt != g_fileTokens.end()) {
        if (appIt->second.erase(cleanName) > 0) {
            LOG("[NS-FT] Removed file token: account=%u app=%u file=%s", accountId, appId, cleanName.c_str());
            return true;
        }
    }
    return false;
}

static void MarkFileTokensDirty(uint32_t accountId, uint32_t appId);

// Persist file -> root-token map (memory wins on key conflicts).
static void PersistFileTokens(uint32_t accountId, uint32_t appId) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> captureLock(g_tokenCaptureMutex);

    std::unordered_map<std::string, std::string> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_fileTokensMutex);
        auto it = g_fileTokens.find(key);
        if (it != g_fileTokens.end()) snapshot = it->second;
    }

    auto diskTokens = CloudStorage::LoadFileTokens(accountId, appId);
    size_t mergedFromDisk = 0;
    for (auto& kv : diskTokens) {
        if (IsReservedBlobFilename(kv.first)) continue;
        if (snapshot.find(kv.first) == snapshot.end()) {
            snapshot.emplace(kv.first, kv.second);
            ++mergedFromDisk;
        }
    }
    if (mergedFromDisk > 0) {
        LOG("[NS-FT] PersistFileTokens account %u app %u: merged %zu extra entries from disk",
            accountId, appId, mergedFromDisk);
        std::lock_guard<std::mutex> lock(g_fileTokensMutex);
        auto& mapRef = g_fileTokens[key];
        for (auto& kv : snapshot) {
            mapRef.emplace(kv.first, kv.second);
        }
        snapshot = mapRef;
    }
    if (!CloudStorage::SaveFileTokens(accountId, appId, snapshot)) {
        LOG("[RecordFileToken] file_tokens.dat local persist FAILED app %u -- in-memory mapping diverges from disk", appId);
        MarkFileTokensDirty(accountId, appId);   // the next batch tries again
    }
}

// Defer persistence to HandleCompleteBatch.
static void MarkFileTokensDirty(uint32_t accountId, uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_fileTokensDirtyMutex);
    g_fileTokensDirtyApps.insert(MakeAppAccountKey(accountId, appId));
}

static void ClearFileTokensDirty(uint32_t accountId, uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_fileTokensDirtyMutex);
    g_fileTokensDirtyApps.erase(MakeAppAccountKey(accountId, appId));
}

// Persists the tokens this batch added, once per batch.
static void PersistDirtyFileTokens(uint32_t accountId, uint32_t appId) {
    bool wasDirty = false;
    {
        std::lock_guard<std::mutex> lock(g_fileTokensDirtyMutex);
        wasDirty = g_fileTokensDirtyApps.erase(MakeAppAccountKey(accountId, appId)) > 0;
    }
    if (wasDirty) PersistFileTokens(accountId, appId);
}

static std::string GetMachineName() {
#ifdef _WIN32
    char buf[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD len = sizeof(buf);
    if (GetComputerNameA(buf, &len))
        return std::string(buf, len);
    return "UNKNOWN";
#else
    char buf[256];
    if (gethostname(buf, sizeof(buf)) == 0)
        return std::string(buf);
    return "UNKNOWN";
#endif
}


// A request that decides by a game's notes needs to know all of them. Something can have one
// open for longer than Steam can wait (notes.h). Guessing then could put an older save in
// place of a newer one; a failure only makes Steam say that it couldn't sync, or try again.
static bool AreNotesKnown(uint32_t accountId, uint32_t appId, const char* request) {
    CloudStorage::Manifest unused;
    if (IsPendingPublishKnown(accountId, appId) &&
        Notes::IsKnown(OutdatedCopiesPath(accountId, appId)) &&
        LocalStorage::IsChangeNumberKnown(accountId, appId) &&
        CloudStorage::ReadLocalManifest(accountId, appId, unused) != FileRead::Unreadable &&
        PendingOpsJournal::IsReadable(accountId, appId) &&
        LocalMetadataStore::AreTokensReadable(accountId, appId)) return true;
    LOG("[NS] %s app=%u: something keeps a file of this game's from being read; not answering "
        "without it", request, appId);
    return false;
}

static std::atomic<int> g_changelistFetchMs{12000};
#ifdef CLOUDREDIRECT_TESTING
void SetChangelistFetchMsForTesting(int ms) { g_changelistFetchMs.store(ms); }
#endif

// Returns the blob-store file list; Steam compares vs. remotecache.vdf.
RpcResult HandleGetChangelist(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    SetRpcCrashContext("GetChangelist:entry", "Cloud.GetAppFileChangelist#1", appId);
    auto* cnField = PB::FindField(reqBody, 2);
    uint64_t clientChangeNumber = cnField ? cnField->varintVal : 0;

    uint32_t accountId = 0;
    SetRpcCrashContext("GetChangelist:account", "Cloud.GetAppFileChangelist#1", appId);
    if (!RequireAccountId("GetAppFileChangelist", appId, accountId)) {
        // is_only_delta=1 prevents Steam queuing ClientDeleteFile.
        PB::Writer body;
        body.WriteVarint(1, 0);                    // current_change_number
        body.WriteVarint(3, 1);                    // is_only_delta = 1
        body.WriteString(5, GetMachineName());     // machine_names
        body.WriteVarint(6, 0);                    // app_buildid_hwm
        return body;
    }
    uint64_t appKey = MakeAppAccountKey(accountId, appId);
    {
        std::lock_guard<std::mutex> lock(g_steamCNMutex);
        g_steamCN[appKey] = clientChangeNumber;
    }
    CheckToldFiles(appKey, clientChangeNumber);
    if (!AreNotesKnown(accountId, appId, "GetAppFileChangelist"))
        return RpcResult(PB::Writer(), kEResultFail);
    ConfirmFullList(accountId, appId, clientChangeNumber);

    // Inject quota before ComputeLastKnownSyncState can run.
    EnsureAppQuotaInjected(accountId, appId, nullptr);
    EnsureSaveFilesInjected(appId);

    // Wait for any in-flight publish so the cloud fetch below sees post-upload CN.
    // Without this, a rapid quit→launch reads stale state. Typically instant. A slow
    // one gets half of the time Steam can wait: the fetch needs the rest, and a commit
    // that is still on its way is protected below.
    if (CloudStorage::IsCloudActive()) {
        std::optional<CloudProviderBudget::Scope> half;
        const long long left = CloudProviderBudget::RemainingMs();
        if (left >= 0) half.emplace(std::chrono::milliseconds(left / 2));
        CloudStorage::WaitForPendingPublish(accountId, appId);
    }
    FinishInterruptedCommit(accountId, appId);

    // Fast path: if full manifest already sent this session and cloud CN unchanged,
    // return empty delta. Serving 0 files is the only way to prevent per-file
    // reconciliation (IDA-verified: sub_138534B80 CN check is logging-only).
    {
        const uint64_t cacheKey = MakeAppAccountKey(accountId, appId);
        bool repeatCall = false;
        uint64_t cachedCN = 0;
        uint64_t cachedBuildId = 0;
        {
            std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
            if (g_fullManifestSentApps.count(cacheKey) > 0) {
                repeatCall = true;
                cachedCN = GetCachedCloudCN(accountId, appId);
                cachedBuildId = GetCachedAppBuildIdHwm(accountId, appId);
            }
        }
        // A commit waiting to reach the cloud is resumed, or settled, further down. What
        // Steam was told before may not hold any more then. Nor was a full list that it
        // needs taken, if it still doesn't have its CN; unless the player chose this
        // device's files over those.
        if (repeatCall && (HasPendingPublishFor(accountId, appId,
                               LocalStorage::GetChangeNumber(accountId, appId)) ||
                           NeedsFullListAgain(accountId, appId))) {
            repeatCall = false;
            ForgetSentManifest(accountId, appId);
        }
        if (repeatCall) {
            // CN probe; on change, invalidate cache and fall through to full fetch.
            bool probeNeeded = CloudStorage::IsCloudActive() && cachedCN > 0;
            uint64_t remoteCN = cachedCN;
            if (probeNeeded) {
                // Short budget of its own: under rate limiting the probe could
                // otherwise spend the whole Steam-wait budget before the bounded
                // full fetch below even starts. A failed probe falls through to it.
                CloudProviderBudget::Scope probeBudget(std::chrono::milliseconds(4000));
                remoteCN = CloudStorage::FetchCloudCN(accountId, appId);
            }
            if (probeNeeded && remoteCN == 0) {
                // Probe failed; invalidate cache and fall through to full fetch.
                LOG("[NS-CL] GetAppFileChangelist app=%u: CN probe failed, invalidating cache",
                    appId);
                ForgetSentManifest(accountId, appId);
                // Fall through to full fetch below
            } else if (remoteCN != cachedCN) {
                LOG("[NS-CL] GetAppFileChangelist app=%u: remote CN=%llu differs from cached CN=%llu, invalidating cache",
                    appId, remoteCN, cachedCN);
                ForgetSentManifest(accountId, appId);
                // Fall through to full fetch below
            } else {
                LOG("[NS-CL] GetAppFileChangelist app=%u: repeat call, CN unchanged (%llu), returning cached empty delta",
                    appId, cachedCN);
                PB::Writer body;
                body.WriteVarint(1, cachedCN);
                body.WriteVarint(3, 1); // is_only_delta = 1
                body.WriteString(5, GetMachineName());
                body.WriteVarint(6, cachedBuildId);
                return body;
            }
        }
    }

    // Track whether we fetched fresh manifest from cloud this call
    CloudStorage::Manifest cloudManifest;
    std::unordered_map<std::string, CloudStorage::FileEntry> cloudFileEntries; // full per-file state from cloud
    bool haveCloudManifest = false;
    uint64_t cloudCN = 0;
    uint64_t appBuildIdHwm = 0;
    CloudStorage::CloudAppState fetchedState; // retained for quota caching
    bool haveFetchedState = false;
    bool cloudHasNoState = false;        // definitely nothing there, not a failed fetch
    // Timeout/FetchFailed/ParseFailed: cloud state is UNKNOWN, not empty. Must never
    // present authoritative-empty (is_only_delta=0, CN=0) -- Steam reads that as
    // "cloud empty" and uploads local over a newer cloud save (the rollback bug).
    bool inconclusiveFetch = false;

    if (CloudStorage::IsCloudActive()) {
        SetRpcCrashContext("GetChangelist:fetch-cloud", "Cloud.GetAppFileChangelist#1", appId);
        // Bounded: timeout falls through to local-manifest fallback (background fetch
        // warms cache). Stay under the 15s BMainLoop watchdog.
        const int kChangelistFetchDeadlineMs = g_changelistFetchMs.load();
        // Also within what is left of this RPC's Steam-wait budget (the CN probe
        // above may have used some of it).
        int fetchDeadlineMs = kChangelistFetchDeadlineMs;
        const long long budgetLeft = CloudProviderBudget::RemainingMs();
        if (budgetLeft >= 0 && budgetLeft < fetchDeadlineMs)
            fetchDeadlineMs = static_cast<int>(budgetLeft);
        auto stateResult = CloudStorage::FetchCloudStateBounded(
            accountId, appId, fetchDeadlineMs);
        if (stateResult.status == CloudStorage::StateFetchStatus::Ok) {
            auto& state = stateResult.state;
            cloudCN = state.cn;
            appBuildIdHwm = state.appBuildId;
            for (const auto& [name, fe] : state.files) {
                CloudStorage::ManifestEntry me;
                me.sha = fe.sha;
                me.timestamp = fe.timestamp;
                me.size = fe.size;
                cloudManifest[name] = std::move(me);
                cloudFileEntries[name] = fe;
            }
            haveCloudManifest = true;
            fetchedState = state;
            haveFetchedState = true;

            // Read-only: serve cloud state, don't advance localCN. Adopting it before
            // the blobs are on disk would make a later sweep think we're in sync and
            // skip downloads. SyncFromCloud advances localCN once blobs are durable.
            LOG("[NS-CL] GetAppFileChangelist app=%u: cloud state CN=%llu (%zu files)",
                appId, cloudCN, cloudManifest.size());
        } else if (stateResult.status == CloudStorage::StateFetchStatus::NotFound) {
            // Definitively no cloud data (not a fetch failure). Treat as an empty
            // cloud manifest so the authoritative path returns is_only_delta=0,
            // which tells Steam "cloud is empty" and triggers its disk scan + upload.
            haveCloudManifest = true;
            cloudHasNoState = true;
            cloudCN = 0;
            LOG("[NS-CL] GetAppFileChangelist app=%u: no cloud state (new app), using local",
                appId);
        } else if (stateResult.status == CloudStorage::StateFetchStatus::Timeout) {
            inconclusiveFetch = true;
            LOG("[NS-CL] GetAppFileChangelist app=%u: cloud fetch timed out, using local "
                "(avoids BMainLoop stall; cache warms in background)", appId);
        } else {
            inconclusiveFetch = true;
            LOG("[NS-CL] GetAppFileChangelist app=%u: cloud state fetch failed (status=%d), using local",
                appId, static_cast<int>(stateResult.status));
        }
    }

    // A fresh cloud state didn't fit in the time Steam can wait. Never present this
    // device's copy as current without evidence: that let Steam launch a game on
    // an older save while the cloud had a newer one, and upload over it at exit.
    //  - The newest cloud state this session fetched is at least as new as this
    //    device: answer from it as if just fetched (Steam downloads what differs).
    //  - This device is ahead (its own unpublished commit): its copy is newest.
    //  - Nothing known: fail, so Steam reports it couldn't sync and retries,
    //    instead of syncing from an unverified copy.
    if (inconclusiveFetch) {
        const uint64_t localCnNow = LocalStorage::GetChangeNumber(accountId, appId);
        const bool deviceAhead = PendingOpsJournal::HasInterruptedUpload(accountId, appId) ||
                                 HasPendingPublishFor(accountId, appId, localCnNow);
        CloudStorage::CloudAppState known;
        int64_t knownAgeMs = 0;
        const bool haveKnown =
            CloudStorage::PeekLastKnownCloudState(accountId, appId, &known, &knownAgeMs);
        if (haveKnown && known.cn >= localCnNow && !deviceAhead) {
            cloudCN = known.cn;
            appBuildIdHwm = known.appBuildId;
            for (const auto& [name, fe] : known.files) {
                CloudStorage::ManifestEntry me;
                me.sha = fe.sha;
                me.timestamp = fe.timestamp;
                me.size = fe.size;
                cloudManifest[name] = std::move(me);
                cloudFileEntries[name] = fe;
            }
            haveCloudManifest = true;
            inconclusiveFetch = false;
            LOG("[NS-CL] GetAppFileChangelist app=%u: cloud fetch didn't fit; answering from "
                "the cloud state fetched %llds ago (CN=%llu, %zu files; local CN=%llu)",
                appId, (long long)(knownAgeMs / 1000), (unsigned long long)known.cn,
                known.files.size(), (unsigned long long)localCnNow);
        } else if (!deviceAhead && !(haveKnown && known.cn < localCnNow)) {
            LOG("[NS-CL] GetAppFileChangelist app=%u: cloud state unknown (no fetch fit, none "
                "known this session) -- failing so Steam doesn't sync from an unverified copy; "
                "it will retry", appId);
            return RpcResult(PB::Writer(), kEResultFail);
        }
        // else: this device holds the newest copy; serve it below (inconclusive path).
    }

    // A local commit that hasn't reached the cloud (its upload failed, or Steam
    // exited first) leaves the cloud CN behind ours; publish it now rather than at
    // the game's next upload. Only on a definite cloud answer, never on a failed
    // fetch. A cloud without any state may also be a newly selected provider: there
    // only a saved file list shows that something is waiting. The earlier publish
    // barrier was awaited above, and the merge keeps cloud entries.

    if (!NoteCutOffUpload(accountId, appId, haveCloudManifest ? &cloudManifest : nullptr)) {
        LOG("[NS-CL] GetAppFileChangelist app=%u: can't note what the last upload handed over -- "
            "failing so Steam isn't offered older files; it will retry", appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }

    // Set when this device has a commit the fetched state doesn't include. Decided
    // before the catch-up starts: it can finish before the answer is built.
    bool protectLocal = false;
    if (haveFetchedState || cloudHasNoState) {
        const WaitingCommit commit = SettleWaitingCommit(accountId, appId, cloudCN);
        const bool ahead = commit.localCN > cloudCN;
        protectLocal = commit.unsettled ||
            (ahead && (HasPendingPublishFor(accountId, appId, commit.localCN) ||
                       (haveFetchedState && OwnPublishedCN(accountId, appId) >= commit.localCN)));
        // Steam is behind the cloud too: its own records are gone (remotecache.vdf), or its
        // last batch was cut short. It needs a list then, but with what is waiting here
        // instead of the cloud's older copies.
        if (protectLocal && !commit.unsettled && clientChangeNumber < cloudCN &&
            ApplyWaitingCommit(accountId, appId, commit.localCN, cloudManifest))
            protectLocal = false;
        if (ahead && !commit.unsettled &&
            (haveFetchedState || HasPendingPublishFor(accountId, appId, commit.localCN)))
            MaybeStartCatchUpPublish(accountId, appId, commit.localCN, cloudCN);
    } else {
        // Signed out, or no answer in time: what is waiting is still the newest.
        protectLocal = HasPendingPublishFor(accountId, appId,
                                            LocalStorage::GetChangeNumber(accountId, appId));
    }

    // Inject quota (cached PICS values or fallback).
    EnsureAppQuotaInjected(accountId, appId,
                           haveFetchedState ? &fetchedState : nullptr);

    const bool listIsFromCloud = haveCloudManifest;   // else still empty here
    const OutdatedCopies outdated = CurrentOutdatedCopies(accountId, appId, cloudManifest);
    if (!haveCloudManifest) {
        SetRpcCrashContext("GetChangelist:local-fallback", "Cloud.GetAppFileChangelist#1", appId);
        uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);

        // An empty one says that there are no saves (any more), whatever is in the cache.
        CloudStorage::Manifest localManifest;
        if (CloudStorage::ReadLocalManifest(accountId, appId, localManifest) == FileRead::Ok) {
            cloudCN = localCN;
            for (const auto& [name, me] : localManifest) {
                cloudManifest[name] = me;
            }
            haveCloudManifest = true;
        } else {
            cloudCN = 0;
        }

        LOG("[NS-CL] GetAppFileChangelist app=%u: local fallback CN=%llu (%zu files)",
            appId, cloudCN, cloudManifest.size());
    }

    // Answer with real cloud state and let Steam drive uploads via its own
    // BeginBatch/CompleteBatch. Reconciling a merged manifest from local blobs here
    // advertised files before their blobs were durable -- the phantom-manifest bug.

    // Build file list - either from cloud manifest (fast path) or local blobs
    std::vector<LocalStorage::FileEntry> files;
    uint64_t serverChangeNumber = 0;  // Initialize to prevent UB in edge cases
    bool responseIsDelta = true;
    // False when the answer protects this device's saves and its CN isn't the
    // cloud's. Caching that CN would hide another device's publish of the same one.
    bool answerIsCloudState = true;

    const uint64_t guardLocalCN = LocalStorage::GetChangeNumber(accountId, appId);
    const bool interruptedUpload =
        PendingOpsJournal::HasInterruptedUpload(accountId, appId);

    if (protectLocal) {
        // This device committed CN guardLocalCN but it hasn't reached the cloud yet
        // (it is being resumed, or checked against another device's save). The cloud
        // has older copies of Steam's files, or none: offering those would make Steam
        // download them over newer saves, and an empty list would make it stop
        // syncing files it counts as synced.
        serverChangeNumber = clientChangeNumber;
        responseIsDelta = true;
        answerIsCloudState = false;
        LOG("[NS-CL] GetAppFileChangelist app=%u: local CN %llu not yet published (cloud CN "
            "%llu); returning empty delta at CN=%llu to protect local saves",
            appId, (unsigned long long)guardLocalCN, (unsigned long long)cloudCN,
            (unsigned long long)serverChangeNumber);
    } else if (CloudStorage::IsSignedOut() && clientChangeNumber > 0 &&
               clientChangeNumber >= guardLocalCN &&
               (!outdated.fullListDue || outdated.fullListCn == clientChangeNumber)) {
        // Steam has all that this device knows of, or more: the manifest doesn't have every
        // file that came from another device. A full list would make Steam forget those, with
        // whatever was changed in them since. (A full list that is still due by its CN was
        // most likely taken.)
        serverChangeNumber = clientChangeNumber;
        answerIsCloudState = false;
        LOG("[NS-CL] GetAppFileChangelist app=%u: signed out, nothing newer here than Steam's CN "
            "%llu; returning empty delta", appId, (unsigned long long)clientChangeNumber);
    } else if (inconclusiveFetch) {
        // Cloud state unknown: serve local files as a pure delta (is_only_delta=1)
        // so Steam never reconcile-deletes or treats it as cloud-empty. Don't rewind CN.
        SetRpcCrashContext("GetChangelist:inconclusive-fetch", "Cloud.GetAppFileChangelist#1", appId);
        files = LocalStorage::GetFileList(accountId, appId);
        serverChangeNumber = clientChangeNumber > cloudCN ? clientChangeNumber : cloudCN;
        responseIsDelta = true;
        answerIsCloudState = false;
        // Not in the manifest: a deleted save whose cached copy couldn't be removed, for one.
        files.erase(std::remove_if(files.begin(), files.end(),
            [&](const LocalStorage::FileEntry& fe) {
                return IsReservedBlobFilename(fe.filename) ||
                       (haveCloudManifest && !cloudManifest.count(fe.filename));
            }), files.end());
        LOG("[NS-CL] GetAppFileChangelist app=%u: INCONCLUSIVE cloud fetch -- serving %zu "
            "local files as delta at CN=%llu (clientCN=%llu); will NOT signal cloud-empty",
            appId, files.size(), serverChangeNumber, clientChangeNumber);
    } else if (haveCloudManifest && cloudManifest.empty() && cloudCN == 0) {
        // New app at CN=0 -- return empty authoritative inventory
        serverChangeNumber = cloudCN;
        responseIsDelta = false;
        LOG("[NS-CL] GetAppFileChangelist app=%u: cloud manifest is empty at CN=%llu, returning empty authoritative inventory",
            appId, cloudCN);
    } else if (haveCloudManifest && cloudManifest.empty() && cloudCN > 0) {
        serverChangeNumber = cloudCN;
        responseIsDelta = false;
        LOG("[NS-CL] GetAppFileChangelist app=%u: cloud manifest is empty at CN=%llu, "
            "returning empty authoritative (native advances local CN to match)",
            appId, cloudCN);
    } else if (haveCloudManifest && !cloudManifest.empty() && interruptedUpload &&
               cloudCN <= guardLocalCN && clientChangeNumber >= cloudCN) {
        SetRpcCrashContext("GetChangelist:interrupted-upload", "Cloud.GetAppFileChangelist#1", appId);
        serverChangeNumber = clientChangeNumber > cloudCN ? clientChangeNumber : cloudCN;
        responseIsDelta = true;
        answerIsCloudState = false;
        LOG("[NS-CL] GetAppFileChangelist app=%u: interrupted upload (cloudCN=%llu <= "
            "localCN=%llu, %zu cloud files); returning empty delta at CN=%llu to protect "
            "unpublished local content",
            appId, cloudCN, guardLocalCN, cloudManifest.size(), serverChangeNumber);
    } else if (haveCloudManifest && !cloudManifest.empty()) {
        SetRpcCrashContext("GetChangelist:manifest-delta", "Cloud.GetAppFileChangelist#1", appId);
        // Steam-faithful delta: compute diff between clientCN snapshot and current manifest.
        // Steam's server returns only changed files -- not the full inventory.
        auto delta = CloudStorage::ComputeManifestDelta(accountId, appId,
                                                         clientChangeNumber, cloudCN,
                                                         cloudManifest);
        if (!delta.files.empty() && !outdated.fullListDue) {
            serverChangeNumber = delta.serverCN;
            responseIsDelta = true;
            for (auto& fc : delta.files) {
                if (IsReservedBlobFilename(fc.filename)) continue;
                LocalStorage::FileEntry fe;
                fe.filename = std::move(fc.filename);
                fe.sha = std::move(fc.sha);
                fe.timestamp = fc.timestamp;
                fe.rawSize = fc.size;
                fe.deleted = fc.deleted;
                files.push_back(std::move(fe));
            }
            LOG("[NS-CL] GetAppFileChangelist app=%u delta clientCN=%llu serverCN=%llu (%zu changed)",
                appId, clientChangeNumber, cloudCN, files.size());
        } else {
            // No per-CN delta. clientCN > cloudCN (failed batch) → empty delta to
            // protect local saves. Already sent full → empty delta. Else first call →
            // full authoritative manifest.
            const uint64_t cacheKey = MakeAppAccountKey(accountId, appId);
            bool alreadySentFull;
            {
                std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
                alreadySentFull = g_fullManifestSentApps.count(cacheKey) > 0;
            }

            serverChangeNumber = cloudCN;

            if (clientChangeNumber > cloudCN && !outdated.fullListDue) {
                // Client ahead of cloud (failed batch). IDA-verified: Steam iterates
                // ALL response files through sub_138532B20 regardless of CN match.
                // Zero files = zero damage.
                responseIsDelta = true;
                LOG("[NS-CL] GetAppFileChangelist app=%u: clientCN=%llu > cloudCN=%llu "
                    "(failed batch), returning empty delta to protect local saves",
                    appId, clientChangeNumber, cloudCN);
            } else if (alreadySentFull) {
                // Subsequent call: empty delta (avoids stale SHA/timestamp conflicts).
                responseIsDelta = true;
                LOG("[NS-CL] GetAppFileChangelist app=%u: already sent full manifest this session, returning empty delta at CN=%llu",
                    appId, cloudCN);
            } else {
                // First call: full manifest. Use cloud timestamps so subsequent
                // compares see the same remotetime (avoids false conflicts).
                responseIsDelta = false;

                for (const auto& [filename, entry] : cloudManifest) {
                    if (IsReservedBlobFilename(filename)) continue;
                    LocalStorage::FileEntry fe;
                    fe.filename = filename;
                    fe.sha = entry.sha;
                    fe.timestamp = entry.timestamp;
                    fe.rawSize = entry.size;
                    fe.deleted = false;
                    files.push_back(std::move(fe));
                }

                {
                    std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
                    g_fullManifestSentApps.insert(cacheKey);
                    g_cachedCloudCN[cacheKey] = cloudCN;
                    g_cachedAppBuildIdHwm[cacheKey] = appBuildIdHwm;
                }
                LOG("[NS-CL] GetAppFileChangelist app=%u: returning full manifest (%zu files) at CN=%llu (clientCN=%llu)",
                    appId, files.size(), cloudCN, clientChangeNumber);
            }
        }
    } else {
        // No cloud manifest -- serve local files as delta (don't trigger reconcile-deletes)
        SetRpcCrashContext("GetChangelist:local-files", "Cloud.GetAppFileChangelist#1", appId);
        
        bool complete = false;
        files = LocalStorage::GetFileList(accountId, appId, &complete);
        serverChangeNumber = LocalStorage::GetChangeNumber(accountId, appId);
        // cloud active but fetch failed -> delta (don't delete unverified); cloud inactive -> authoritative
        responseIsDelta = CloudStorage::IsCloudActive() || !complete;

        files.erase(std::remove_if(files.begin(), files.end(),
            [](const LocalStorage::FileEntry& fe) {
                return IsReservedBlobFilename(fe.filename);
            }), files.end());
    }

    // Signed out: the CN Steam has is the only trace of what it last synced with. A save
    // made now is based on that (LastSharedCN). Unless Steam has it from a save that was
    // dropped or lost: another device's save can have the same CN by now.
    if (CloudStorage::IsSignedOut() &&
        (!outdated.fullListDue || (clientChangeNumber > 0 && outdated.fullListCn == clientChangeNumber)))
        serverChangeNumber = (std::max)(serverChangeNumber, clientChangeNumber);
    // Steam forgets the files that a full list leaves out. Were that not on the disk, the next
    // session would offer it the older copies, and Steam would take them without asking.
    if (!responseIsDelta && !outdated.shaOf.empty() &&
        !Notes::IsSettled(OutdatedCopiesPath(accountId, appId))) {
        LOG("[NS-CL] GetAppFileChangelist app=%u: can't note which copies are outdated now -- "
            "failing; Steam will retry", appId);
        ForgetSentManifest(accountId, appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }
    LeaveOutOutdatedCopies(accountId, appId, outdated, listIsFromCloud, !responseIsDelta,
                           clientChangeNumber, serverChangeNumber, files);
    if (haveFetchedState && !protectLocal && answerIsCloudState)
        NoteFilesInCloud(accountId, appId, fetchedState, clientChangeNumber, files);
    if (answerIsCloudState && listIsFromCloud)
        NoteToldFiles(appKey, serverChangeNumber, !responseIsDelta, files);

    LOG("[NS-CL] GetAppFileChangelist app=%u clientCN=%llu serverCN=%llu files=%zu",
        appId, clientChangeNumber, serverChangeNumber, files.size());

    // Cache result so repeat calls (CM reconnects) skip cloud I/O entirely.
    // Don't cache placeholder responses (CN==0, empty files).
    if (answerIsCloudState && (serverChangeNumber > 0 || !files.empty())) {
        const uint64_t cacheKey = MakeAppAccountKey(accountId, appId);
        std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
        if (g_fullManifestSentApps.count(cacheKey) == 0) {
            g_fullManifestSentApps.insert(cacheKey);
            g_cachedCloudCN[cacheKey] = serverChangeNumber;
            g_cachedAppBuildIdHwm[cacheKey] = appBuildIdHwm;
        }
    }

    // build path_prefix table and file entries
    std::unordered_map<std::string, uint32_t> prefixMap;
    std::vector<std::string> prefixList;
    std::string machineName = GetMachineName();

    std::unordered_set<std::string> rootTokens;
    bool appHasUfsRules = true; // assume yes until proven otherwise
    {
        SetRpcCrashContext("GetChangelist:root-token-cache", "Cloud.GetAppFileChangelist#1", appId);
        std::lock_guard<std::mutex> lock(g_rootTokenMutex);
        auto it = g_appRootTokens.find(appKey);
        if (it != g_appRootTokens.end()) {
            rootTokens = it->second;
        }
    }
    // Disk-only fallback (no cloud download yet). Tokens are persisted by the
    // upload path; safe to cache directly (no async ingest worker to straddle).
    if (rootTokens.empty()) {
        SetRpcCrashContext("GetChangelist:root-token-disk", "Cloud.GetAppFileChangelist#1", appId);
        rootTokens = LocalMetadataStore::LoadRootTokens(accountId, appId);
        if (!rootTokens.empty()) {
            std::lock_guard<std::mutex> lock(g_rootTokenMutex);
            auto it = g_appRootTokens.find(appKey);
            if (it != g_appRootTokens.end()) {
                rootTokens = it->second;
            } else {
                g_appRootTokens[appKey] = rootTokens;
            }
        }
    }
    // No disk tokens: skip cloud download for apps with no UFS rules.
    if (rootTokens.empty()) {
        std::string steamPath = CloudIntercept::GetSteamPath();
        if (!steamPath.empty()) {
            auto scanResult = AutoCloudScan::GetFileList(steamPath, accountId, appId);
            appHasUfsRules = scanResult.hasRules;
            if (appHasUfsRules) {
                // Has rules but no tokens on disk -- fall back to full cloud load.
                rootTokens = CloudStorage::LoadRootTokens(accountId, appId);
            }
            for (const auto& fe : scanResult.files) {
                if (!fe.rootToken.empty()) rootTokens.insert(fe.rootToken);
            }
            if (rootTokens.empty()) {
                rootTokens = std::move(scanResult.ruleRootTokens);
            }
        }
        if (rootTokens.empty()) {
            rootTokens.insert("");
        }
    }

    for (auto& t : rootTokens) {
        LOG("[NS-CL] Root token for app %u: '%s'", appId, t.c_str());
    }

    // Snapshot file -> root-token map; same straddle gate as root tokens.
    // No UFS rules: skip cloud download.
    std::unordered_map<std::string, std::string> fileTokenSnapshot;
    bool needsDiskLoad = false;
    {
        SetRpcCrashContext("GetChangelist:file-token-cache", "Cloud.GetAppFileChangelist#1", appId);
        std::lock_guard<std::mutex> lock(g_fileTokensMutex);
        auto it = g_fileTokens.find(appKey);
        if (it != g_fileTokens.end()) {
            fileTokenSnapshot = it->second;
        } else {
            needsDiskLoad = true;
        }
    }
    if (needsDiskLoad) {
        SetRpcCrashContext("GetChangelist:file-token-disk", "Cloud.GetAppFileChangelist#1", appId);
        auto loaded = appHasUfsRules
            ? CloudStorage::LoadFileTokens(accountId, appId)
            : LocalMetadataStore::LoadFileTokens(accountId, appId);
        std::lock_guard<std::mutex> lock(g_fileTokensMutex);
        auto it = g_fileTokens.find(appKey);
        if (it != g_fileTokens.end()) {
            fileTokenSnapshot = it->second;
        } else if (!loaded.empty()) {
            g_fileTokens[appKey] = std::move(loaded);
            LOG("[NS-CL] Loaded %zu file-token mappings for account %u app %u",
                g_fileTokens[appKey].size(), accountId, appId);
            fileTokenSnapshot = g_fileTokens[appKey];
        }
    }

    // Default token: prefer %GameInstall%, else lexicographically smallest.
    std::string defaultToken;
    if (!rootTokens.empty()) {
        if (rootTokens.count("%GameInstall%"))
            defaultToken = "%GameInstall%";
        else {
            std::vector<std::string> sorted(rootTokens.begin(), rootTokens.end());
            std::sort(sorted.begin(), sorted.end());
            defaultToken = sorted.front();
        }
    }


    struct PreparedFile {
        std::string leaf;
        uint32_t prefixIdx;
        const LocalStorage::FileEntry* entry;
    };
    std::vector<PreparedFile> prepared;

    std::vector<RemotecacheCandidate> remotecacheCandidates;
    remotecacheCandidates.reserve(files.size());

    // Multi-root serving: emit one wire entry per matching rule root (mirrors native).
    // One blob stored, but listed under each root for lossless over-quota eviction.
    struct RuleRoot {
        std::string token;      // %WinAppDataLocal%
        std::string cloudPath;  // rule path, normalized, no leading/trailing slash
        std::string pattern;    // * etc.
        bool recursive = false;
    };
    std::string steamPath = CloudIntercept::GetSteamPath();

    auto resolvableTokens = steamPath.empty()
        ? std::unordered_map<std::string, std::string>{}
        : AutoCloudScan::GetRootTokenDirectories(steamPath, appId, accountId);

    std::unordered_map<std::string, std::string> foreignTokenRemap;
    if (!steamPath.empty()) {
        auto overrides = AutoCloudScan::GetRootOverrides(steamPath, appId);
        for (const auto& ov : overrides) {
            if (!AutoCloudUtil::IsRootOverrideActiveForPlatform(
                    ov, AutoCloudUtil::AutoCloudEffectivePlatform::Current))
                continue;
            std::string fromToken = "%" + ov.root + "%";
            if (resolvableTokens.count(fromToken))
                continue;
            if (ov.useInstead.empty())
                continue;
            std::string toToken = "%" + ov.useInstead + "%";
            if (!resolvableTokens.count(toToken))
                continue;
            if (!foreignTokenRemap.count(fromToken))
                foreignTokenRemap[fromToken] = toToken;
        }
    }

    std::vector<RuleRoot> ruleRoots;
    {
        if (!steamPath.empty()) {
            auto rules = AutoCloudScan::GetRules(steamPath, appId, accountId);
            for (const auto& r : rules) {
                // Use RAW rule root (cloudRoot), not override-resolved root. Native
                // keys cloud storage by raw root; collapsing loses cross-root dupes.
                const std::string& rawRoot =
                    !r.cloudRoot.empty() ? r.cloudRoot : r.root;
                if (rawRoot.empty()) continue;
                RuleRoot rr;
                rr.token = "%" + rawRoot + "%";
                std::string p = r.path;  // cloud path uses the rule's (untransformed) path
                for (auto& c : p) if (c == '\\') c = '/';
                while (!p.empty() && p.front() == '/') p.erase(0, 1);
                while (!p.empty() && p.back() == '/') p.pop_back();
                rr.cloudPath = p;
                rr.pattern = r.pattern.empty() ? "*" : r.pattern;
                rr.recursive = r.recursive;
                ruleRoots.push_back(std::move(rr));
            }
        }
    }

    // Return the set of root tokens a file's cloud path belongs to, native-faithful.
    // Falls back to the file's recorded token (or default) when rules are
    // unavailable, preserving prior single-root behavior for non-collision apps.
    auto rootsForFile = [&](const std::string& filename) -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto& rr : ruleRoots) {
            // file must live under the rule's cloud path prefix
            std::string rel;
            if (rr.cloudPath.empty()) {
                rel = filename;
            } else {
                std::string pfx = rr.cloudPath + "/";
                if (filename.size() <= pfx.size() ||
                    AutoCloudUtil::ToLowerAscii(filename.substr(0, pfx.size())) !=
                        AutoCloudUtil::ToLowerAscii(pfx))
                    continue;
                rel = filename.substr(pfx.size());
            }
            // non-recursive rules only match files directly in the dir
            if (!rr.recursive && rel.find('/') != std::string::npos) continue;
            // match pattern against the leaf (patterns here are leaf globs like *.sav)
            std::string leafName = rel;
            size_t s = leafName.rfind('/');
            if (s != std::string::npos) leafName = leafName.substr(s + 1);
            const std::string& matchTarget =
                rr.pattern.find('/') == std::string::npos ? leafName : rel;
            if (!AutoCloudUtil::WildcardMatchInsensitive(rr.pattern, matchTarget)) continue;
            if (std::find(out.begin(), out.end(), rr.token) == out.end())
                out.push_back(rr.token);
        }
        return out;
    };

    SetRpcCrashContext("GetChangelist:prepare-files", "Cloud.GetAppFileChangelist#1", appId);
    for (auto& fe : files) {
        // split filename into directory prefix + leaf
        size_t lastSlash = fe.filename.rfind('/');
        std::string dirPrefix, leaf;
        if (lastSlash != std::string::npos) {
            dirPrefix = fe.filename.substr(0, lastSlash + 1);
            leaf = fe.filename.substr(lastSlash + 1);
        } else {
            leaf = fe.filename;
        }

        // Determine the roots this file is served under. Prefer native-faithful
        // rule matching; fall back to recorded/default single token.
        std::vector<std::string> fileRoots = rootsForFile(fe.filename);
        if (fileRoots.empty()) {
            std::string fileToken;
            auto ftIt = fileTokenSnapshot.find(fe.filename);
            if (ftIt != fileTokenSnapshot.end()) fileToken = ftIt->second;
            else {
                fileToken = defaultToken;
                LOG("[NS-CL]   file: %s has no recorded token, using default '%s'",
                    fe.filename.c_str(), fileToken.c_str());
            }
            if (!fileToken.empty() && !resolvableTokens.count(fileToken)) {
                auto remapIt = foreignTokenRemap.find(fileToken);
                if (remapIt != foreignTokenRemap.end()) {
                    LOG("[NS-CL]   file: %s remapped foreign token %s -> %s",
                        fe.filename.c_str(), fileToken.c_str(), remapIt->second.c_str());
                    fileToken = remapIt->second;
                } else if (!defaultToken.empty()) {
                    LOG("[NS-CL]   file: %s foreign token %s unresolvable, using default '%s'",
                        fe.filename.c_str(), fileToken.c_str(), defaultToken.c_str());
                    fileToken = defaultToken;
                }
            }
            fileRoots.push_back(fileToken);
        }

        // The recorded/primary token is used for the remotecache candidate (one
        // physical entry per file). Prefer it if present, else first root.
        std::string primaryToken = fileRoots.front();
        {
            auto ftIt = fileTokenSnapshot.find(fe.filename);
            if (ftIt != fileTokenSnapshot.end() &&
                std::find(fileRoots.begin(), fileRoots.end(), ftIt->second) != fileRoots.end())
                primaryToken = ftIt->second;
        }

        // Emit one wire entry per matching root (native mirrors this exactly).
        for (const auto& fileToken : fileRoots) {
            std::string fullPrefix = fileToken + dirPrefix;
            uint32_t prefixIdx;
            auto it = prefixMap.find(fullPrefix);
            if (it != prefixMap.end()) {
                prefixIdx = it->second;
            } else {
                prefixIdx = (uint32_t)prefixList.size();
                prefixMap[fullPrefix] = prefixIdx;
                prefixList.push_back(fullPrefix);
            }
            prepared.push_back({leaf, prefixIdx, &fe});
            LOG("[NS-CL]   file: %s (prefix[%u]=%s, size=%llu, ts=%llu)%s",
                fe.filename.c_str(), prefixIdx, fullPrefix.c_str(), fe.rawSize, fe.timestamp,
                fileRoots.size() > 1 ? " [multi-root]" : "");
        }

        // One physical blob per file -> one remotecache candidate (primary root).
        remotecacheCandidates.push_back(
            { fe.filename, primaryToken, fe.sha, fe.timestamp, fe.rawSize });
    }

    // Don't pre-seed remotecache.vdf; let Steam manage it via GetChangelist diffs.
    // Pre-seeding caused conflicts (Steam interpreted it as "local changed").

    SetRpcCrashContext("GetChangelist:write-response", "Cloud.GetAppFileChangelist#1", appId);
    PB::Writer body;
    body.WriteVarint(1, serverChangeNumber);                     // current_change_number
    body.WriteVarint(3, responseIsDelta ? 1u : 0u);              // is_only_delta

    LOG("[NS-CL-WIRE] app=%u response: current_change_number=%llu is_only_delta=%u nfiles=%zu",
        appId, (unsigned long long)serverChangeNumber, responseIsDelta ? 1u : 0u, prepared.size());

    // file entries (field 2, repeated)
    for (auto& pf : prepared) {
        PB::Writer fileSub;
        fileSub.WriteString(1, pf.leaf);                        // file_name (leaf only)
        if (!pf.entry->sha.empty())
            fileSub.WriteBytes(2, pf.entry->sha.data(), pf.entry->sha.size()); // sha_file
        fileSub.WriteVarint(3, pf.entry->timestamp);            // time_stamp
        fileSub.WriteVarint(4, ClampFileSizeToUint32(pf.entry->rawSize,
                                                     "AppFileInfo.raw_file_size",
                                                     appId, pf.entry->filename));
        // persist_state: 0=Persisted, 2=Deleted; platforms_to_sync: 0xFFFFFFFF=all
        uint32_t persistState = pf.entry->deleted ? 2u : pf.entry->persistState;
        uint32_t platforms = pf.entry->platformsToSync;
        auto cfeIt = cloudFileEntries.find(pf.entry->filename);
        if (cfeIt != cloudFileEntries.end()) {
            if (!pf.entry->deleted) persistState = cfeIt->second.persistState;
            platforms = cfeIt->second.platformsToSync;
        }
        fileSub.WriteVarint(5, persistState);                    // persist_state
        fileSub.WriteVarint(6, platforms);                       // platforms_to_sync
        fileSub.WriteVarint(7, pf.prefixIdx);                    // path_prefix_index
        fileSub.WriteVarint(8, 0);                              // machine_name_index
        body.WriteSubmessage(2, fileSub);

        LOG("[NS-CL-WIRE]   file=%s deleted=%d persist_state=%u platforms=0x%X sha_len=%zu ts=%llu size=%llu prefix=%u%s",
            pf.entry->filename.c_str(), pf.entry->deleted ? 1 : 0, persistState, platforms,
            pf.entry->sha.size(), (unsigned long long)pf.entry->timestamp,
            (unsigned long long)pf.entry->rawSize, pf.prefixIdx,
            (cfeIt != cloudFileEntries.end()) ? " [from-cloud]" : " [no-cloud-entry]");
    }

    // path_prefixes (field 4, repeated)
    for (auto& p : prefixList) {
        body.WriteString(4, p);
    }

    // machine_names (field 5, repeated)
    body.WriteString(5, machineName);

    // app_buildid_hwm (field 6) - not critical, set to 0
    body.WriteVarint(6, appBuildIdHwm);

    LOG("[NS-CL] Response: %zu files, %zu prefixes, CN=%llu",
        prepared.size(), prefixList.size(), serverChangeNumber);


#ifdef DEBUG_HEX_DUMP
    {
        auto& ourData = body.Data();
        LOG("[NS-CL-HEX] Our changelist response: %zu bytes", ourData.size());
        for (size_t off = 0; off < ourData.size(); off += 32) {
            char hexLine[200];
            int pos = 0;
            size_t end = (off + 32 < ourData.size()) ? off + 32 : ourData.size();
            for (size_t i = off; i < end; i++) {
                pos += snprintf(hexLine + pos, sizeof(hexLine) - pos, "%02X ", ourData[i]);
            }
            LOG("[NS-CL-HEX] offset=%04X: %s", (unsigned)off, hexLine);
        }
    }
#endif

    return body;
}

// SignalAppLaunchIntent: return pending_remote_operations.
// Also pre-restores cloud files to game folders so Steam's sync finds them on disk.
RpcResult HandleLaunchIntent(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    LOG("[NS] SignalAppLaunchIntent app=%u", appId);

    uint32_t accountId = 0;
    if (!RequireAccountId("SignalAppLaunchIntent", appId, accountId)) {
        PB::Writer body;
        return body;
    }
    EnsureAppQuotaInjected(accountId, appId, nullptr);
    EnsureSaveFilesInjected(appId);

    // Fetch cloud state (SHAs for cache-first restore + session management).
    CloudStorage::StateFetchResult stateResult;
    if (CloudStorage::IsCloudActive()) {
        stateResult = CloudStorage::FetchCloudState(accountId, appId);
    }

    ConsumeConflictLocalChoice(appId);

    PendingOpsJournal::Entry currentSession;
    currentSession.machineName = GetMachineName();
    currentSession.timeLastUpdated = static_cast<uint32_t>(time(nullptr));
    bool ignorePendingOperations = false;
    for (const auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::Varint) currentSession.clientId = f.varintVal;
        if (f.fieldNum == 3 && f.wireType == PB::LengthDelimited) {
            currentSession.machineName.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
        }
        if (f.fieldNum == 4 && f.wireType == PB::Varint) ignorePendingOperations = f.varintVal != 0;
        if (f.fieldNum == 5 && f.wireType == PB::Varint) currentSession.osType = static_cast<uint32_t>(f.varintVal);
        if (f.fieldNum == 6 && f.wireType == PB::Varint) currentSession.deviceType = static_cast<uint32_t>(f.varintVal);
    }
    // This id came from OUR Steam client's request -- report it so the serve
    // cache can tell our session apart from a foreign machine's.
    CloudStorage::NoteOwnClientId(currentSession.clientId);

    // Cloud session management -- reuse stateResult from above (already fetched).
    PB::Writer body;
    bool sessionConflict = false;
    // Sync mutex: serialize state RMW to prevent interleaved publishes.
    auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
    std::unique_lock<std::mutex> syncLock;
    if (stateResult.status == CloudStorage::StateFetchStatus::Ok) {
        syncLock = LockWhileSteamWaits(*syncMtx);
        if (!syncLock.owns_lock())
            LOG("[NS] LaunchIntent app=%u: a save is still being published; starting without "
                "taking the cloud session", appId);
        auto& state = stateResult.state;
        uint64_t now = static_cast<uint64_t>(time(nullptr));

        if (state.hasActiveSession() &&
            state.session.clientId != currentSession.clientId) {
            // Another machine holds session lock; EResult=108 triggers conflict UI.
            LOG("[NS] LaunchIntent app=%u: another session active (machine=%s, client=%llu, age=%llus)",
                appId, state.session.machineName.c_str(),
                state.session.clientId,
                now - state.session.timeLastUpdated);
            PB::Writer op;
            op.WriteVarint(1, 1); // operation = AppSessionActive
            op.WriteString(2, state.session.machineName);
            op.WriteVarint(3, state.session.clientId);
            op.WriteVarint(4, static_cast<uint32_t>(state.session.timeLastUpdated));
            body.WriteSubmessage(1, op);

            if (!ignorePendingOperations) {
                // Steam expects EResult=108 to trigger the conflict UI.
                sessionConflict = true;
            } else if (syncLock.owns_lock()) {
                // "Play anyway" -- override stale session.
                state.session.clientId = currentSession.clientId;
                state.session.machineName = currentSession.machineName;
                state.session.timeLastUpdated = now;
                state.session.operation = "active";
                // Session-only: skip blob verification (lockOnly=true).
                if (!CloudStorage::PublishCloudState(accountId, appId, state, /*lockOnly=*/true)) {
                    LOG("[NS] LaunchIntent app=%u: session override publish failed", appId);
                }
                LOG("[NS] LaunchIntent app=%u: forced session override (machine=%s, client=%llu)",
                    appId, currentSession.machineName.c_str(), currentSession.clientId);
            }
        } else if (syncLock.owns_lock()) {
            state.session.clientId = currentSession.clientId;
            state.session.machineName = currentSession.machineName;
            state.session.timeLastUpdated = now;
            state.session.operation = "active";
            // Session-only: skip blob verification (lockOnly=true).
            if (!CloudStorage::PublishCloudState(accountId, appId, state, /*lockOnly=*/true)) {
                // Publish refused/failed -- typically the CN-monotonic guard saw a
                // newer cloud state (another machine published in the window).
                // Re-fetch the fresh state and re-apply our session onto it.
                LOG("[NS] LaunchIntent app=%u: session acquire publish failed, re-fetching to reconcile", appId);
                auto freshResult = CloudStorage::FetchCloudState(accountId, appId);
                if (freshResult.status == CloudStorage::StateFetchStatus::Ok) {
                    auto& freshState = freshResult.state;
                    if (freshState.hasActiveSession() &&
                        freshState.session.clientId != currentSession.clientId) {
                        // Another machine acquired the session in the window.
                        LOG("[NS] LaunchIntent app=%u: another machine acquired session during retry", appId);
                        sessionConflict = !ignorePendingOperations;
                    } else {
                        freshState.session = state.session;
                        if (!CloudStorage::PublishCloudState(accountId, appId, freshState, /*lockOnly=*/true)) {
                            LOG("[NS] LaunchIntent app=%u: session acquire retry also failed", appId);
                        }
                    }
                }
            }
            LOG("[NS] LaunchIntent app=%u: acquired session (machine=%s, client=%llu)",
                appId, currentSession.machineName.c_str(), currentSession.clientId);
        }
        if (syncLock.owns_lock()) syncLock.unlock();
    }

    // Don't clear UploadPending here: this runs before GetAppFileChangelist reads the
    // marker. RecordLaunchIntent re-persists it and honours ignorePendingOperations.
    auto pending = PendingOpsJournal::RecordLaunchIntent(
        accountId, appId, currentSession, ignorePendingOperations);

    for (const auto& entry : pending) {
        PB::Writer op;
        op.WriteVarint(1, static_cast<uint32_t>(entry.operation));
        if (!entry.machineName.empty()) op.WriteString(2, entry.machineName);
        if (entry.clientId != 0) op.WriteVarint(3, entry.clientId);
        if (entry.timeLastUpdated != 0) op.WriteVarint(4, entry.timeLastUpdated);
        if (entry.osType != 0) op.WriteVarint(5, entry.osType);
        if (entry.deviceType != 0) op.WriteVarint(6, entry.deviceType);
        body.WriteSubmessage(1, op);
    }
    return RpcResult(std::move(body), sessionConflict ? kEResultDisabled : kEResultOK);
}

RpcResult HandleSuspendSession(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    LOG("[NS] SuspendAppSession app=%u", appId);

    uint32_t accountId = 0;
    if (!RequireAccountId("SuspendAppSession", appId, accountId)) {
        return PB::Writer();
    }

    PendingOpsJournal::Entry session;
    session.operation = PendingOpsJournal::Operation::AppSessionSuspended;
    session.machineName = GetMachineName();
    session.timeLastUpdated = static_cast<uint32_t>(time(nullptr));
    bool cloudSyncCompleted = false;
    for (const auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::Varint) session.clientId = f.varintVal;
        if (f.fieldNum == 3 && f.wireType == PB::LengthDelimited) {
            session.machineName.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
        }
        if (f.fieldNum == 4 && f.wireType == PB::Varint) cloudSyncCompleted = f.varintVal != 0;
    }
    CloudStorage::NoteOwnClientId(session.clientId);

    PendingOpsJournal::RecordSuspendState(accountId, appId, session, cloudSyncCompleted);
    return PB::Writer();
}

RpcResult HandleResumeSession(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    LOG("[NS] ResumeAppSession app=%u", appId);

    uint32_t accountId = 0;
    if (!RequireAccountId("ResumeAppSession", appId, accountId)) {
        return PB::Writer();
    }

    uint64_t clientId = 0;
    for (const auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::Varint) {
            clientId = f.varintVal;
        }
    }
    CloudStorage::NoteOwnClientId(clientId);

    PendingOpsJournal::RecordResumeState(accountId, appId, clientId);
    return PB::Writer();
}

// ClientGetAppQuotaUsage
RpcResult HandleQuotaUsage(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    uint32_t accountId = 0;
    if (!RequireAccountId("ClientGetAppQuotaUsage", appId, accountId)) {
        PB::Writer body;
        body.WriteVarint(1, 0);
        body.WriteVarint(2, 0);
        body.WriteVarint(3, 10000);
        body.WriteVarint(4, 1073741824ULL);
        return body;
    }

    // count from manifest, not blob cache -- blobs may be orphaned/stale
    auto manifest = CloudStorage::LoadLocalManifest(accountId, appId);
    size_t fileCount = 0;
    uint64_t totalBytes = 0;
    for (const auto& [name, entry] : manifest) {
        if (IsReservedBlobFilename(name)) continue;
        ++fileCount;
        totalBytes += entry.size;
    }

    // Report quota from PICS KV injection.
    uint64_t maxBytes = kFallbackQuotaBytes;
    uint32_t maxFiles = kFallbackMaxFiles;
    uint64_t kvQuota = 0;
    uint32_t kvFiles = 0;
    if (SteamKvInjector::IsReady() &&
        SteamKvInjector::ReadAppQuota(appId, kvQuota, kvFiles) &&
        kvQuota > 0 && kvFiles > 0) {
        maxBytes = kvQuota;
        maxFiles = kvFiles;
    }

    PB::Writer body;
    body.WriteVarint(1, ClampFileSizeToUint32((uint64_t)fileCount,
                                              "QuotaUsage.existing_files",
                                              appId, std::string{}));  // existing_files
    body.WriteVarint(2, totalBytes);                 // existing_bytes
    body.WriteVarint(3, maxFiles);                   // max_num_files
    body.WriteVarint(4, maxBytes);                   // max_num_bytes

    LOG("[NS] QuotaUsage app=%u files=%zu bytes=%llu (max %u/%llu)",
        appId, fileCount, totalBytes, maxFiles, (unsigned long long)maxBytes);
    return body;
}

// BeginAppUploadBatch
RpcResult HandleBeginBatch(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    uint64_t batchId = BatchTracker_NextId();
    uint32_t accountId = 0;
    if (!RequireAccountId("BeginAppUploadBatch", appId, accountId)) {
        // Fail early: error skips CompleteBatch, preventing orphaned local blobs.
        return RpcResult(PB::Writer(), kEResultFail);
    }
    BatchStartingScope starting(MakeAppAccountKey(accountId, appId));

    // If a previous batch's cloud publish is still in-flight, wait for it so
    // FetchCloudStateForServe sees the fresh CN. Typically a no-op (single batch)
    // or instant (publish already landed between batches).
    if (!CloudStorage::WaitForPendingPublish(accountId, appId)) {
        // The earlier publish is still running (rate limited?) and Steam can't wait
        // for it. Without it the cloud CN is unknown: fail; Steam retries the batch.
        LOG("[NS] BeginBatch app=%u: earlier publish still running -- failing batch; "
            "Steam will retry", appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }

    if (!AreNotesKnown(accountId, appId, "BeginBatch"))
        return RpcResult(PB::Writer(), kEResultFail);
    FinishInterruptedCommit(accountId, appId);
    if (!NoteCutOffUpload(accountId, appId, nullptr, /*batchStarts=*/true))
        return RpcResult(PB::Writer(), kEResultFail);

    // The CN returned here is what Steam records as synced and what we must publish
    // at CompleteBatch -- they have to match, or Steam re-downloads what it just
    // uploaded. Assign max(local, cloud)+1, strictly above whatever the cloud holds.
    uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);
    uint64_t cloudCN = 0;
    // The cloud CN this batch is made on; without a cloud, the last one known.
    uint64_t baseCN = LastSharedCN(accountId, appId);
    if (CloudStorage::IsCloudActive()) {
        // Runs on Steam's BeginAppUploadBatch thread; time it (serve-cached, usually
        // fast, but a cache miss does a live fetch that could stall the main loop).
        auto tbb = std::chrono::steady_clock::now();
        CloudProviderPriority::CriticalScope saving;   // an upload: before other games' checks
        auto cloud = CloudStorage::FetchCloudStateForServe(accountId, appId);
        auto bbMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tbb).count();
        if (bbMs > 500)
            LOG("[NS] BeginBatch app=%u: FetchCloudStateForServe took %lldms "
                "(on Steam's thread)", appId, (long long)bbMs);
        if (cloud.status == CloudStorage::StateFetchStatus::Ok) {
            cloudCN = baseCN = cloud.state.cn;
            // A commit still waiting to be sent must not outrank another device's
            // newer save: once dropped, localCN is again the last CN both shared.
            const WaitingCommit commit =
                SettleWaitingCommit(accountId, appId, cloudCN, /*batchStarts=*/true);
            if (commit.unsettled) {
                LOG("[NS] BeginBatch app=%u: still checking an earlier save against the cloud's "
                    "CN %llu -- failing batch; Steam will retry", appId,
                    (unsigned long long)cloudCN);
                return RpcResult(PB::Writer(), kEResultFail);
            }
            localCN = commit.localCN;
            // Refuse an upload that would replace a cloud version this device
            // never had (another device saved since this one last synced). Steam
            // re-syncs, sees the newer cloud save and asks the user which to keep.
            const uint64_t key = (static_cast<uint64_t>(accountId) << 32) | appId;
            bool overwriteAllowed;
            {
                std::lock_guard<std::mutex> lock(g_conflictMutex);
                overwriteAllowed = g_conflictOverwriteAllowed.count(key) > 0;
            }
            if (overwriteAllowed || localCN <= cloudCN) {
                std::vector<std::string> notListed;   // not in this device's last committed list
                std::vector<std::string> unseen;      // nor is the stored copy that version
                auto manifest = CloudStorage::LoadLocalManifest(accountId, appId);
                const auto outdated = CurrentOutdatedCopies(accountId, appId, {});
                for (const auto& f : reqBody) {
                    if ((f.fieldNum != 3 && f.fieldNum != 4) || f.wireType != PB::LengthDelimited)
                        continue;
                    const std::string clean = StripRootToken(
                        std::string(reinterpret_cast<const char*>(f.data), f.dataLen));
                    auto cit = cloud.state.files.find(clean);
                    if (clean.empty() || cit == cloud.state.files.end() || cit->second.sha.empty())
                        continue;                              // not in the cloud: nothing to lose
                    const auto& cloudSha = cit->second.sha;
                    auto mit = manifest.find(clean);
                    if (mit != manifest.end() && mit->second.sha == cloudSha) continue;
                    if (IsOutdated(outdated, clean, cloudSha)) continue;   // older than what comes now
                    notListed.push_back(clean);
                    // Synced down or up: seen here as well.
                    if (SteamKnowsVersion(key, cloudCN, clean, cloudSha)) continue;
                    auto stored = LocalStorage::GetFileEntry(accountId, appId, clean);
                    if (!stored || stored->sha != cloudSha) unseen.push_back(clean);
                }
                if (!unseen.empty() && !overwriteAllowed) {
                    LOG("[NS] BeginBatch app=%u: %zu file(s) were changed in the cloud since this "
                        "device last synced (cloud CN %llu, local CN %llu), e.g. %s -- refusing the "
                        "upload so it can't overwrite them; Steam will re-sync and ask",
                        appId, unseen.size(), (unsigned long long)cloudCN,
                        (unsigned long long)localCN, unseen.front().c_str());
                    // Steam only sees and asks if it is told. At the cloud's CN it wouldn't be:
                    // it may well have this version, but that couldn't be noted here (a full
                    // disk, a file in use), and each upload would be refused from now on.
                    if (SteamCN(key) >= cloudCN) RequireFullList(accountId, appId);
                    return RpcResult(PB::Writer(), kEResultFail);
                }
                // The upload replaces the stored copies. If it is cut short, these versions
                // would count as another device's from then on, and every later upload of
                // them would be refused.
                if (!notListed.empty()) {
                    for (const auto& name : notListed) {
                        const auto& there = cloud.state.files.at(name);
                        auto& entry = manifest[name];
                        entry.sha = there.sha;
                        entry.timestamp = there.timestamp;
                        entry.size = there.size;
                        entry.cloudCn = cloudCN;
                    }
                    auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
                    auto lock = LockWhileSteamWaits(*syncMtx);
                    if (!lock.owns_lock() ||
                        !CloudStorage::SaveManifestLocal(accountId, appId, manifest)) {
                        LOG("[NS] BeginBatch app=%u: can't note which versions this device has "
                            "seen -- failing batch; Steam will retry", appId);
                        return RpcResult(PB::Writer(), kEResultFail);
                    }
                }
            }
            if (overwriteAllowed) {
                std::lock_guard<std::mutex> lock(g_conflictMutex);
                g_conflictOverwriteAllowed.erase(key);
                LOG("[NS] BeginBatch app=%u: user chose this device's copy; uploading over the "
                    "cloud versions", appId);
            }
        } else if (cloud.status == CloudStorage::StateFetchStatus::NotFound) {
            baseCN = 0;
        } else {
            // Cloud CN unknown: assigning localCN+1 could regress the cloud CN.
            // Fail the batch; Steam retries once the fetch resolves.
            LOG("[NS] BeginBatch app=%u: cloud CN unverifiable (status=%d) -- failing batch "
                "to avoid regressive CN; Steam will retry", appId,
                static_cast<int>(cloud.status));
            return RpcResult(PB::Writer(), kEResultFail);
        }
    }
    uint64_t assignedCN = (std::max)({localCN, cloudCN, baseCN}) + 1;
    uint64_t appBuildId = 0;
    PrepareBatchCanonicalTokens(accountId, appId);
    std::vector<std::string> announced[2];                       // uploads, deletes
    for (const auto& f : reqBody) {
        if ((f.fieldNum != 3 && f.fieldNum != 4) || f.wireType != PB::LengthDelimited) continue;
        std::string clean = StripRootToken(
            std::string(reinterpret_cast<const char*>(f.data), f.dataLen));
        if (!clean.empty()) announced[f.fieldNum - 3].push_back(std::move(clean));
    }
    if (!PendingOpsJournal::RecordUploadBatchStart(accountId, appId, baseCN, assignedCN,
                                                   std::move(announced[0]), std::move(announced[1]))) {
        // Were Steam to end halfway, nothing would protect the files handed over by then.
        LOG("[NS] BeginBatch app=%u: can't note that an upload starts -- failing batch; Steam "
            "will retry", appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }

    int uploadCount = 0, deleteCount = 0;
    for (auto& f : reqBody) {
        if (f.fieldNum == 3 && f.wireType == PB::LengthDelimited) {
            std::string name(reinterpret_cast<const char*>(f.data), f.dataLen);
            LOG("[NS-BATCH]   upload: %s", SanitizeForLog(name).c_str());
            TryCaptureRootToken(accountId, appId,
                CanonicalizeUploadRootToken(accountId, appId, StripRootToken(name), ExtractRootToken(name)));
            ++uploadCount;
        }
        if (f.fieldNum == 4 && f.wireType == PB::LengthDelimited) {
            std::string name(reinterpret_cast<const char*>(f.data), f.dataLen);
            LOG("[NS-BATCH]   delete: %s", SanitizeForLog(name).c_str());
            TryCaptureRootToken(accountId, appId,
                CanonicalizeUploadRootToken(accountId, appId, StripRootToken(name), ExtractRootToken(name)));
            ++deleteCount;
        }
        if (f.fieldNum == 6 && f.wireType == PB::Varint) appBuildId = f.varintVal;
    }

    BatchTracker_Begin(accountId, appId, batchId, assignedCN, appBuildId,
                       uploadCount, deleteCount, baseCN);

    PB::Writer body = CloudRpcUtils::BuildBeginBatchResponseBody(batchId, assignedCN);

    LOG("[NS] BeginBatch app=%u batchId=%llu assignedCN=%llu appBuildId=%llu uploads=%d deletes=%d",
        appId, batchId, assignedCN, (unsigned long long)appBuildId, uploadCount, deleteCount);
    return body;
}

// ClientBeginFileUpload
// Tell Steam to PUT the file to our local HTTP server.
RpcResult HandleBeginFileUpload(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    // extract request fields
    uint64_t fileSize = 0, rawFileSize = 0;
    std::string filename;
    std::vector<uint8_t> fileSha;
    uint64_t timestamp = 0;
    uint32_t platformsToSync = 0xFFFFFFFFu;

    for (auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::Varint) fileSize = f.varintVal;
        if (f.fieldNum == 3 && f.wireType == PB::Varint) rawFileSize = f.varintVal;
        if (f.fieldNum == 4 && f.wireType == PB::LengthDelimited)
            fileSha.assign(f.data, f.data + f.dataLen);
        if (f.fieldNum == 5 && f.wireType == PB::Varint) timestamp = f.varintVal;
        if (f.fieldNum == 6 && f.wireType == PB::LengthDelimited)
            filename.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
        if (f.fieldNum == 7 && f.wireType == PB::Varint) platformsToSync = (uint32_t)f.varintVal;
    }

    uint16_t port = HttpServer::GetPort();
    uint32_t accountId = 0;
    if (!RequireAccountId("ClientBeginFileUpload", appId, accountId)) {
        return PB::Writer();
    }
    if (BatchTracker_ActiveId(accountId, appId) == 0) {
        LOG("[NS-UP] BeginFileUpload app=%u REJECTED: no active batch (BeginBatch failed or missing)", appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }
    std::string urlHost = "127.0.0.1:" + std::to_string(port);
    std::string rootToken = ExtractRootToken(filename);
    std::string cleanName = StripRootToken(filename);
    if (cleanName.empty()) {
        LOG("[NS-UP] BeginFileUpload app=%u REJECTED: empty filename after token strip", appId);
        return PB::Writer();
    }
    PrepareBatchCanonicalTokens(accountId, appId);
    rootToken = CanonicalizeUploadRootToken(accountId, appId, cleanName, rootToken);

    std::string urlPath = "/upload/" + std::to_string(accountId) + "/" + std::to_string(appId)
        + "/" + HttpUtil::UrlEncode(cleanName, true);

    TryCaptureRootToken(accountId, appId, rootToken);
    BatchTracker_RecordFilePlatforms(accountId, appId, cleanName, platformsToSync);

    LOG("[NS-UP] BeginFileUpload app=%u file=%s (clean=%s) size=%llu rawSize=%llu platforms=0x%08X -> %s%s",
        appId, filename.c_str(), cleanName.c_str(), fileSize, rawFileSize, platformsToSync, urlHost.c_str(), urlPath.c_str());

    uint64_t blockLen = fileSize > 0 ? fileSize : rawFileSize;

    // build block request submessage (ClientCloudFileUploadBlockDetails)
    PB::Writer blockReq;
    blockReq.WriteString(1, urlHost);                // url_host
    blockReq.WriteString(2, urlPath);                // url_path
    blockReq.WriteVarint(3, 0);                      // use_https = false
    blockReq.WriteVarint(4, 4);                      // http_method = PUT (EHTTPMethod: 4)
    // no request_headers needed for our simple server
    blockReq.WriteVarint(6, 0);                      // block_offset = 0
    blockReq.WriteVarint(7, blockLen);               // block_length

    PB::Writer body;
    body.WriteVarint(1, 0);                          // encrypt_file = false
    body.WriteSubmessage(2, blockReq);               // block_requests (repeated, just 1)

    // hex dump response for debugging upload failures
#ifdef DEBUG_HEX_DUMP
    {
        auto& d = body.Data();
        std::string hex;
        for (size_t i = 0; i < d.size(); i++) {
            char tmp[4]; snprintf(tmp, sizeof(tmp), "%02X ", d[i]);
            hex += tmp;
        }
        LOG("[NS-UP] Response hex (%zu bytes): %s", d.size(), hex.c_str());
        auto& bd = blockReq.Data();
        std::string bhex;
        for (size_t i = 0; i < bd.size(); i++) {
            char tmp[4]; snprintf(tmp, sizeof(tmp), "%02X ", bd[i]);
            bhex += tmp;
        }
        LOG("[NS-UP] BlockReq hex (%zu bytes): %s", bd.size(), bhex.c_str());
    }
#endif

    return body;
}

// ClientCommitFileUpload
// The file has been PUT to our HTTP server. Update local metadata.
RpcResult HandleCommitFileUpload(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    bool transferSucceeded = false;
    std::string filename;

    for (auto& f : reqBody) {
        if (f.fieldNum == 1 && f.wireType == PB::Varint) transferSucceeded = (f.varintVal != 0);
        if (f.fieldNum == 4 && f.wireType == PB::LengthDelimited)
            filename.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
    }

    LOG("[NS-UP] CommitFileUpload app=%u file=%s succeeded=%d",
        appId, filename.c_str(), transferSucceeded);

    std::string cleanName = StripRootToken(filename);

    if (cleanName.empty()) {
        LOG("[NS-UP] CommitFileUpload app=%u REJECTED: empty filename after token strip",
            appId);
        PB::Writer body;
        body.WriteVarint(1, 0);  // file_committed = false
        return body;
    }

    // Reject reserved blob names: internal metadata and any `.cloudredirect`
    // file/segment belong outside the per-app save namespace.
    if (IsReservedBlobFilename(cleanName)) {
        LOG("[NS-UP] CommitFileUpload app=%u REJECTED: '%s' is a reserved /blobs/ name",
            appId, cleanName.c_str());
        // Defer blob cleanup: accountId is not yet known at this point.
        // The second check after RequireAccountId below handles the actual
        // cleanup and rejection.
    }
    
    bool committed = false;
    uint32_t accountId = 0;
    if (!RequireAccountId("ClientCommitFileUpload", appId, accountId)) {
        PB::Writer body;
        body.WriteVarint(1, 0);
        return body;
    }

    if (IsReservedBlobFilename(cleanName)) {
        if (HttpServer::HasBlob(accountId, appId, cleanName)) {
            HttpServer::DeleteBlob(accountId, appId, cleanName);
        }
        PB::Writer body;
        body.WriteVarint(1, 0);  // file_committed = false
        return body;
    }

    std::string rootToken = ExtractRootToken(filename);
    PrepareBatchCanonicalTokens(accountId, appId);
    rootToken = CanonicalizeUploadRootToken(accountId, appId, cleanName, rootToken);

    if (transferSucceeded) {
        if (HttpServer::HasBlob(accountId, appId, cleanName)) {
            // Trust the localhost PUT (Steam server doesn't re-verify SHA either).
            std::vector<uint8_t> blobData;
            committed = HttpServer::ReadBlob(accountId, appId, cleanName, blobData);
            if (!committed) {
                LOG("[NS-UP]   ERROR: %s can't be read back now; not committing it", cleanName.c_str());
                BatchTracker_RecordFailed(accountId, appId, cleanName);
                PB::Writer body;
                body.WriteVarint(1, 0);          // file_committed = false
                return RpcResult(std::move(body), kEResultFail);
            }
            LOG("[NS-UP]   committed: %s (%zu bytes)", cleanName.c_str(), blobData.size());

            // Hash the exact bytes uploaded for the manifest; re-stat'ing the disk
            // file at CompleteBatch can race a write and publish a mismatched SHA.
            std::vector<uint8_t> uploadedSha =
                FileUtil::SHA1(blobData.data(), blobData.size());
            uint64_t uploadedSize = blobData.size();

            // Record mtime so peer's localtime matches our remotetime. When the file
            // isn't in our mirror, round the wall clock instead of flooring.
            uint64_t uploadedTs = 0;
            if (auto e = LocalStorage::GetFileEntry(accountId, appId, cleanName); e && e->timestamp) {
                uploadedTs = e->timestamp;
            } else {
                struct timespec ts_now;
                if (timespec_get(&ts_now, TIME_UTC) == TIME_UTC)
                    uploadedTs = (uint64_t)(ts_now.tv_sec + (ts_now.tv_nsec >= 500000000L ? 1 : 0));
                else
                    uploadedTs = (uint64_t)time(nullptr);
                LOG("[NS-UP]   note: no cached mtime for %s; recording wall-clock ts=%llu",
                    cleanName.c_str(), (unsigned long long)uploadedTs);
            }

            {
                const uint8_t* blobPtr = blobData.empty() ? nullptr : blobData.data();
                uint64_t batchId = BatchTracker_ActiveId(accountId, appId);
                bool isStaged = (batchId != 0);
                bool stored = isStaged
                    ? CloudStorage::StoreBlobStaged(accountId, appId, batchId,
                        cleanName, blobPtr, blobData.size())
                    : CloudStorage::StoreBlob(accountId, appId, cleanName,
                        blobPtr, blobData.size());
                if (!stored) {
                    LOG("[NS-UP]   ERROR: failed to store blob for %s", cleanName.c_str());
                    committed = false;        // the older copy stays: it may still be waiting
                    BatchTracker_RecordFailed(accountId, appId, cleanName);
                } else if (!isStaged) {
                    // Non-batch path: update the manifest with the uploaded bytes'
                    // SHA/size directly (not a disk re-read).
                    CloudStorage::ManifestEntry entry;
                    entry.sha = uploadedSha;
                    entry.timestamp = uploadedTs;
                    entry.size = uploadedSize;
                    CloudStorage::UpdateManifestEntry(accountId, appId, cleanName, std::move(entry));
                }
            }

            if (committed) {
                if (RecordFileToken(accountId, appId, cleanName, rootToken)) {
                    MarkFileTokensDirty(accountId, appId);
                }
                BatchTracker_RecordUpload(accountId, appId, cleanName,
                                          uploadedSha, uploadedSize, uploadedTs);
            }
        } else {
            LOG("[NS-UP]   WARNING: blob not found after PUT for %s (clean=%s)", filename.c_str(), cleanName.c_str());
            BatchTracker_RecordFailed(accountId, appId, cleanName);
        }

    } else {
        // Don't delete blobs on transfer failure -- orphans are cleaned at batch completion.
        LOG("[NS-UP]   transfer failed for %s, skipping blob cleanup (concurrent PUT may have succeeded)",
            cleanName.c_str());
    }

    PB::Writer body;
    body.WriteVarint(1, committed ? 1 : 0);          // file_committed
    // Steam counts the file as synced unless this call fails.
    return RpcResult(std::move(body), committed || !transferSucceeded ? kEResultOK : kEResultFail);
}

// Native over-quota eviction (mirrors YldOnAppExit). Mutates `files`; returns evicted.
// Sorted by root index then path; 0 maxNumFiles = no eviction.
static std::vector<std::string> ApplyNativeOverQuotaEviction(
        uint32_t accountId, uint32_t appId,
        std::unordered_map<std::string, CloudStorage::FileEntry>& files,
        uint64_t quotaBytes, uint32_t maxNumFiles) {
    std::vector<std::string> evicted;
    if (files.empty()) return evicted;

    // No authoritative developer file cap -> don't evict (matches native when the
    // dev set no ufs limit; also the only safe choice when CR can't read PICS,
    // e.g. Linux KvInjector cache-null and no quota propagated via cloud state).
    if (maxNumFiles == 0) {
        LOG("[NS] over-quota eviction app=%u: no authoritative maxnumfiles, skipping", appId);
        return evicted;
    }
    // native also subtracts apireservefiles/apireservebytes; these are 0 for the
    // namespace apps we handle (not present in PICS ufs), so treat as 0. If a
    // future app sets them, add a SteamKvInjector::ReadAppReserves and subtract.
    const uint64_t apiReserveBytes = 0; const uint32_t apiReserveFiles = 0;

    // Determine each file's root set (instances) using the SAME rule matching the
    // changelist uses, so serving and eviction agree.
    std::string steamPath = CloudIntercept::GetSteamPath();
    std::vector<AutoCloudUtil::AutoCloudRuleNative> rules;
    if (!steamPath.empty()) {
        try { rules = AutoCloudScan::GetRules(steamPath, appId, accountId); }
        catch (...) {}
    }
    // Build the ordered, lowercased distinct root list (root index = native's
    // sort key field). Order is the rule order, which is how native indexes roots.
    std::vector<std::string> rootOrder;
    auto rootIndexOf = [&](const std::string& tok) -> int {
        for (size_t i = 0; i < rootOrder.size(); ++i)
            if (rootOrder[i] == tok) return (int)i;
        rootOrder.push_back(tok);
        return (int)rootOrder.size() - 1;
    };

    struct RuleRoot { std::string token, cloudPath, pattern; bool recursive; };
    std::vector<RuleRoot> ruleRoots;
    for (const auto& r : rules) {
        const std::string& raw = !r.cloudRoot.empty() ? r.cloudRoot : r.root;
        if (raw.empty()) continue;
        RuleRoot rr;
        rr.token = "%" + raw + "%";
        std::string p = r.path; for (auto& c : p) if (c == '\\') c = '/';
        while (!p.empty() && p.front() == '/') p.erase(0, 1);
        while (!p.empty() && p.back() == '/') p.pop_back();
        rr.cloudPath = p;
        rr.pattern = r.pattern.empty() ? "*" : r.pattern;
        rr.recursive = r.recursive;
        ruleRoots.push_back(std::move(rr));
        rootIndexOf(AutoCloudUtil::ToLowerAscii(raw));
    }

    auto rootsForFile = [&](const std::string& filename) -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto& rr : ruleRoots) {
            std::string rel;
            if (rr.cloudPath.empty()) rel = filename;
            else {
                std::string pfx = rr.cloudPath + "/";
                if (filename.size() <= pfx.size() ||
                    AutoCloudUtil::ToLowerAscii(filename.substr(0, pfx.size())) !=
                        AutoCloudUtil::ToLowerAscii(pfx)) continue;
                rel = filename.substr(pfx.size());
            }
            if (!rr.recursive && rel.find('/') != std::string::npos) continue;
            std::string leaf = rel; size_t s = leaf.rfind('/');
            if (s != std::string::npos) leaf = leaf.substr(s + 1);
            const std::string& target =
                rr.pattern.find('/') == std::string::npos ? leaf : rel;
            if (!AutoCloudUtil::WildcardMatchInsensitive(rr.pattern, target)) continue;
            if (std::find(out.begin(), out.end(), rr.token) == out.end())
                out.push_back(rr.token);
        }
        return out;
    };

    // Per-file descriptor sorted like native. `instances` = matching rule count;
    // a file matched by 2 rules costs 2 against the budget.
    struct FileInst {
        std::string name;
        int firstRootIdx;     // smallest matching root index (native's sort key)
        uint32_t instances;   // = number of matching rule roots
        uint64_t size;
    };
    std::vector<FileInst> ordered;
    ordered.reserve(files.size());
    for (const auto& [name, fe] : files) {
        std::vector<std::string> roots = rootsForFile(name);
        uint32_t inst = roots.empty() ? 1u : (uint32_t)roots.size();
        int firstIdx = INT_MAX;
        for (const auto& tok : roots) {
            std::string lower = AutoCloudUtil::ToLowerAscii(
                tok.substr(1, tok.size() >= 2 ? tok.size() - 2 : 0)); // strip %%
            for (size_t i = 0; i < rootOrder.size(); ++i)
                if (rootOrder[i] == lower) { firstIdx = (std::min)(firstIdx, (int)i); break; }
        }
        if (firstIdx == INT_MAX) firstIdx = 0;
        ordered.push_back({name, firstIdx, inst, fe.size});
    }
    std::sort(ordered.begin(), ordered.end(), [](const FileInst& a, const FileInst& b) {
        if (a.firstRootIdx != b.firstRootIdx) return a.firstRootIdx < b.firstRootIdx;
        return AutoCloudUtil::ToLowerAscii(a.name) < AutoCloudUtil::ToLowerAscii(b.name);
    });

    // Budget walk: native decrements the file budget by `instances` and the byte
    // budget by size*instances per file; the first file to push either below zero,
    // and all after it, are evicted.
    int64_t fileBudget = (int64_t)maxNumFiles - (int64_t)apiReserveFiles;
    // Clamp to INT64_MAX so a pathological (e.g. cloud-propagated) quota can't
    // wrap the signed cast into a negative budget and evict everything.
    uint64_t rawByteBudget = (quotaBytes > apiReserveBytes)
        ? (quotaBytes - apiReserveBytes) : 0;
    int64_t byteBudget = (rawByteBudget > (uint64_t)INT64_MAX)
        ? INT64_MAX : (int64_t)rawByteBudget;
    bool evicting = false;
    for (const auto& fi : ordered) {
        if (!evicting) {
            byteBudget -= (int64_t)(fi.size * (uint64_t)fi.instances);
            fileBudget -= (int64_t)fi.instances;
            if (byteBudget < 0 || fileBudget < 0) evicting = true;
        }
        if (evicting) {
            LOG("[NS] over-quota eviction app=%u: removing '%s' from cloud (instances=%u, size=%llu, maxnumfiles=%u)",
                appId, fi.name.c_str(), fi.instances,
                (unsigned long long)fi.size, maxNumFiles);
            files.erase(fi.name);
            evicted.push_back(fi.name);
        }
    }
    return evicted;
}

namespace {
// One publish of this device's committed local state onto the current cloud
// state at publishCN: a just-completed upload batch, or a catch-up for an
// earlier one that didn't reach the cloud (cloud build ID kept).
struct PublishJob {
    uint32_t accountId = 0;
    uint32_t appId = 0;
    uint64_t publishCN = 0;
    // Cloud CN the commit was made on. Once another device has published past it,
    // that device's save stands and this commit isn't published any more.
    uint64_t baseCN = 0;
    std::optional<uint64_t> buildId;   // nullopt: keep the cloud state's build ID
    std::shared_ptr<std::unordered_map<std::string, CloudIntercept::UploadFileMeta>> uploadMeta =
        std::make_shared<std::unordered_map<std::string, CloudIntercept::UploadFileMeta>>();
    std::shared_ptr<std::unordered_map<std::string, uint32_t>> filePlatforms =
        std::make_shared<std::unordered_map<std::string, uint32_t>>();
    std::shared_ptr<std::vector<std::string>> uploads = std::make_shared<std::vector<std::string>>();
    std::shared_ptr<std::vector<std::string>> deletes = std::make_shared<std::vector<std::string>>();
    // Uploads the cloud didn't take: sent from the local cache before publishing.
    std::unordered_set<std::string> unsent;
    // Files of an earlier commit that can't be sent any more; the player still has them.
    std::unordered_set<std::string> lost;
    // Steam gave up partway through the batch: these files alone may be half a save,
    // so they are only published together with the next batch.
    bool partial = false;
    // Resumed publish of a commit that didn't reach the cloud (its upload failed,
    // Steam exited, retries ran out): its file list comes from the saved
    // pending-publish file.
    bool catchUp = false;
    // From its saved list: dropped for another device's save, which may not be finished;
    // and whether the manifest snapshot at its CN proves that it was published.
    bool dropped = false;
    bool listRequired = false;   // dropped, and it is noted that Steam needs a full list
    bool snapshotIsProof = false;
    // This device's commits before this one that may have reached the cloud although no answer
    // came: a cloud at that CN with these files wasn't moved there by another device.
    struct Earlier {
        uint64_t cn = 0;
        std::unordered_map<std::string, std::vector<uint8_t>> shaOf;
        std::vector<std::string> deletes;
        std::string sentList;              // see below
    };
    std::vector<Earlier> earlier;
    // Uploads that are left out of the cloud's list because the game may not have more there.
    std::unordered_set<std::string> evicted;
    // When none of its files shows whether a list in the cloud is this commit (it only deletes,
    // or all are left out): the whole list that was sent.
    std::string sentList;
    bool tried = true;       // whether this one may be such a commit later
};

// The file list of a publish that hasn't reached the cloud yet, saved in the
// app's local folder before the publish starts and removed once it lands. A
// resumed publish needs it: the local manifest can't stand in for it (it is not
// rebuilt from the cloud before a batch, so it can be older than the cloud for
// files another device changed), and without the list the resumed publish
// would publish the cloud's old content under the new CN.
static std::string PendingPublishPath(uint32_t accountId, uint32_t appId) {
    return LocalStorage::GetAppPath(accountId, appId) + kPendingPublishFilename;
}

static std::string HexOfBytes(const std::vector<uint8_t>& bytes) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) { out += kHex[b >> 4]; out += kHex[b & 15]; }
    return out;
}

static std::vector<uint8_t> BytesOfHex(const std::string& hex) {
    std::vector<uint8_t> out;
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int hi = val(hex[i]), lo = val(hex[i + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back((uint8_t)((hi << 4) | lo));
    }
    return out;
}

// Held while one of the per-app notes below is read, changed and saved again.
static std::mutex& g_publishFilesMtx = *new std::mutex();

// Caller holds g_publishFilesMtx. nullopt: there is none, or it can't be read (see *read).
static std::optional<Json::Value> ReadJsonObject(const std::string& path, FileRead* read = nullptr) {
    std::string text;
    const FileRead result = Notes::Load(path, text);
    if (read) *read = result;
    if (result != FileRead::Ok) return std::nullopt;
    auto root = Json::Parse(text);
    if (root.type != Json::Type::Object) return std::nullopt;
    return root;
}

// False when it couldn't be saved; what was there before still holds then.
static bool SavePendingPublish(const PublishJob& job) {
    auto root = Json::Object();
    root.objVal["cn"] = Json::Number((double)job.publishCN);
    root.objVal["base"] = Json::Number((double)job.baseCN);
    // Since 2.7.2 a commit's manifest snapshot is only saved once the cloud has it.
    root.objVal["snapshot_is_proof"] = Json::Number(1);
    if (job.partial) root.objVal["partial"] = Json::Number(1);
    if (job.dropped) root.objVal["dropped"] = Json::Number(1);
    if (job.listRequired) root.objVal["list_required"] = Json::Number(1);
    root.objVal["tried"] = Json::Number(job.tried ? 1 : 0);
    auto earlier = Json::Array();
    for (const auto& commit : job.earlier) {
        auto c = Json::Object();
        c.objVal["cn"] = Json::Number((double)commit.cn);
        auto files = Json::Object();
        for (const auto& [name, sha] : commit.shaOf) files.objVal[name] = Json::String(HexOfBytes(sha));
        c.objVal["files"] = std::move(files);
        auto gone = Json::Array();
        for (const auto& name : commit.deletes) gone.arrVal.push_back(Json::String(name));
        c.objVal["deletes"] = std::move(gone);
        c.objVal["sent_list"] = Json::String(commit.sentList);
        earlier.arrVal.push_back(std::move(c));
    }
    root.objVal["earlier"] = std::move(earlier);
    auto uploads = Json::Array();
    for (const auto& name : *job.uploads) {
        auto u = Json::Object();
        u.objVal["name"] = Json::String(name);
        auto meta = job.uploadMeta->find(name);
        if (meta != job.uploadMeta->end()) {
            u.objVal["sha"] = Json::String(HexOfBytes(meta->second.sha));
            u.objVal["size"] = Json::Number((double)meta->second.size);
            u.objVal["timestamp"] = Json::Number((double)meta->second.timestamp);
        }
        auto pt = job.filePlatforms->find(name);
        if (pt != job.filePlatforms->end()) u.objVal["platforms"] = Json::Number(pt->second);
        if (job.unsent.count(name)) u.objVal["unsent"] = Json::Number(1);
        uploads.arrVal.push_back(std::move(u));
    }
    root.objVal["uploads"] = std::move(uploads);
    auto deletes = Json::Array();
    for (const auto& name : *job.deletes) deletes.arrVal.push_back(Json::String(name));
    root.objVal["deletes"] = std::move(deletes);
    auto lost = Json::Array();
    for (const auto& name : job.lost) lost.arrVal.push_back(Json::String(name));
    root.objVal["lost"] = std::move(lost);
    auto evicted = Json::Array();
    for (const auto& name : job.evicted) evicted.arrVal.push_back(Json::String(name));
    root.objVal["evicted"] = std::move(evicted);
    root.objVal["sent_list"] = Json::String(job.sentList);
    std::lock_guard<std::mutex> lock(g_publishFilesMtx);
    if (Notes::SaveOrKeep(PendingPublishPath(job.accountId, job.appId), Json::Stringify(root)))
        return true;
    LOG("[NS] Publish app %u: could not save the pending file list", job.appId);
    return false;
}

// True when these files hold what the commit uploaded, and not what it deleted.
// False when the files of the cloud's list don't show whether it is this commit.
static bool CanTellFromFiles(const PublishJob& job, const std::unordered_set<std::string>& leftOut) {
    return std::any_of(job.uploads->begin(), job.uploads->end(),
                       [&](const std::string& name) { return leftOut.count(name) == 0; });
}
static std::string FingerprintOf(const CloudStorage::CloudAppState& state) {
    std::vector<std::string> files;
    for (const auto& [name, file] : state.files) files.push_back(name + '\n' + HexOfBytes(file.sha) + '\n');
    std::sort(files.begin(), files.end());
    std::string all = "list\n";
    for (const auto& file : files) all += file;
    return HexOfBytes(LocalStorage::SHA1(reinterpret_cast<const uint8_t*>(all.data()), all.size()));
}
template <typename Files>
static bool HoldCommit(const Files& files, const PublishJob& job) {
    for (const auto& name : *job.uploads) {
        if (job.evicted.count(name)) continue;
        const auto meta = job.uploadMeta->find(name);
        const auto it = files.find(name);
        if (meta == job.uploadMeta->end() || it == files.end() ||
            it->second.sha != meta->second.sha) return false;
    }
    return std::none_of(job.deletes->begin(), job.deletes->end(),
                        [&](const std::string& name) { return files.count(name) > 0; });
}

// The saved list, whatever has become of its commit.
static bool LoadPublishNote(uint32_t accountId, uint32_t appId, PublishJob& job) {
    std::optional<Json::Value> root;
    {
        std::lock_guard<std::mutex> lock(g_publishFilesMtx);
        root = ReadJsonObject(PendingPublishPath(accountId, appId));
    }
    if (!root) return false;
    job.accountId = accountId;
    job.appId = appId;
    job.publishCN = (uint64_t)(*root)["cn"].integer();
    if (job.publishCN == 0) return false;
    // Lists saved by earlier versions have no base: a commit's CN is normally one
    // above it, and a catch-up only starts when the cloud is exactly there.
    job.baseCN = root->has("base") ? (uint64_t)(*root)["base"].integer() : job.publishCN - 1;
    job.partial = (*root)["partial"].integer() != 0;
    job.dropped = (*root)["dropped"].integer() != 0;
    job.listRequired = (*root)["list_required"].integer() != 0;
    job.snapshotIsProof = (*root)["snapshot_is_proof"].integer() != 0;
    job.tried = !root->has("tried") || (*root)["tried"].integer() != 0;
    for (const auto& c : (*root)["earlier"].arrVal) {
        PublishJob::Earlier commit;
        commit.cn = (uint64_t)c["cn"].integer();
        for (const auto& [name, sha] : c["files"].objVal) commit.shaOf[name] = BytesOfHex(sha.str());
        for (const auto& name : c["deletes"].arrVal) commit.deletes.push_back(name.str());
        commit.sentList = c["sent_list"].str();
        job.earlier.push_back(std::move(commit));
    }
    for (const auto& u : (*root)["uploads"].arrVal) {
        const std::string name = u["name"].str();
        if (name.empty()) continue;
        job.uploads->push_back(name);
        if (u.has("sha")) {
            CloudIntercept::UploadFileMeta meta;
            meta.sha = BytesOfHex(u["sha"].str());
            meta.size = (uint64_t)u["size"].integer();
            meta.timestamp = (uint64_t)u["timestamp"].integer();
            (*job.uploadMeta)[name] = std::move(meta);
        }
        if (u.has("platforms")) (*job.filePlatforms)[name] = (uint32_t)u["platforms"].integer();
        if (u["unsent"].integer() != 0) job.unsent.insert(name);
    }
    for (const auto& d : (*root)["deletes"].arrVal)
        if (!d.str().empty()) job.deletes->push_back(d.str());
    for (const auto& name : (*root)["lost"].arrVal)
        if (!name.str().empty()) job.lost.insert(name.str());
    for (const auto& name : (*root)["evicted"].arrVal) job.evicted.insert(name.str());
    job.sentList = (*root)["sent_list"].str();
    return true;
}

// The commit that is waiting to reach the cloud, if any. A list can outlive its commit when
// something had the file open as it was to be removed, for as long as Steam ran: then it says
// that the commit was dropped, or the cloud is known to have had it.
static bool LoadPendingPublish(uint32_t accountId, uint32_t appId, PublishJob& job) {
    if (!LoadPublishNote(accountId, appId, job) || job.dropped) return false;
    CloudStorage::Manifest then;
    return !(job.snapshotIsProof &&
             CloudStorage::LoadManifestSnapshot(accountId, appId, job.publishCN, then) == FileRead::Ok &&
             HoldCommit(then, job));
}

// False when that can't be told now: the list or the proof can't be read.
static bool IsPendingPublishKnown(uint32_t accountId, uint32_t appId) {
    if (!Notes::IsKnown(PendingPublishPath(accountId, appId))) return false;
    PublishJob job;
    CloudStorage::Manifest unused;
    return !LoadPublishNote(accountId, appId, job) || !job.snapshotIsProof ||
           CloudStorage::LoadManifestSnapshot(accountId, appId, job.publishCN, unused) !=
               FileRead::Unreadable;
}

// True when a commit of exactly this CN is waiting.
static bool HasPendingPublishFor(uint32_t accountId, uint32_t appId, uint64_t cn) {
    PublishJob waiting;
    return LoadPendingPublish(accountId, appId, waiting) && waiting.publishCN == cn;
}

// Drops the saved list once the cloud holds its CN (or a later one).
static bool ClearPendingPublish(uint32_t accountId, uint32_t appId, uint64_t cloudCN) {
    std::lock_guard<std::mutex> lock(g_publishFilesMtx);
    const std::string path = PendingPublishPath(accountId, appId);
    auto root = ReadJsonObject(path);
    if (root && (uint64_t)(*root)["cn"].integer() > cloudCN) return true;
    return Notes::Remove(path);
}

// Saved per app like the list above.
static std::string OutdatedCopiesPath(uint32_t accountId, uint32_t appId) {
    return LocalStorage::GetAppPath(accountId, appId) + kOutdatedCopiesFilename;
}

// Applies change(OutdatedCopies&), which returns whether to save. *result gets what holds
// then. True when that is on the disk as well.
template <typename Change>
static bool UpdateOutdatedCopies(uint32_t accountId, uint32_t appId, Change change,
                                 OutdatedCopies* result = nullptr) {
    std::lock_guard<std::mutex> lock(g_publishFilesMtx);
    const std::string path = OutdatedCopiesPath(accountId, appId);
    OutdatedCopies outdated;
    FileRead read;
    if (const auto saved = ReadJsonObject(path, &read)) {
        outdated.fullListDue = (*saved)["full_list_due"].integer() != 0;
        outdated.fullListCn = (uint64_t)(*saved)["full_list_cn"].integer();
        outdated.hadThatCn = (*saved)["had_that_cn"].integer() != 0;
        for (const auto& [name, sha] : (*saved)["copies"].objVal) outdated.shaOf[name] = sha.str();
    }
    if (read == FileRead::Unreadable) return false;   // never replace what can't be read
    const bool changed = change(outdated);
    if (result) *result = outdated;
    if (!changed) return Notes::IsSettled(path);
    if (outdated.shaOf.empty() && !outdated.fullListDue) return Notes::Remove(path);
    auto root = Json::Object();
    root.objVal["full_list_due"] = Json::Number(outdated.fullListDue ? 1 : 0);
    if (outdated.fullListCn) root.objVal["full_list_cn"] = Json::Number((double)outdated.fullListCn);
    if (outdated.hadThatCn) root.objVal["had_that_cn"] = Json::Number(1);
    auto copies = Json::Object();
    for (const auto& [name, sha] : outdated.shaOf) copies.objVal[name] = Json::String(sha);
    root.objVal["copies"] = std::move(copies);
    return Notes::Save(path, Json::Stringify(root));
}

// See OutdatedCopies::fullListDue. shaOf: the copies that are outdated from now on.
// True when that is on the disk.
static bool RequireFullList(uint32_t accountId, uint32_t appId,
                            const std::unordered_map<std::string, std::string>& shaOf) {
    const bool saved = UpdateOutdatedCopies(accountId, appId, [&](OutdatedCopies& outdated) {
        for (const auto& [name, sha] : shaOf) outdated.shaOf[name] = sha;
        outdated.fullListCn = 0;
        outdated.hadThatCn = false;
        return outdated.fullListDue = true;
    });
    ForgetSentManifest(accountId, appId);
    return saved;
}

// Files of this device that never reached the cloud and can't be sent any more. shaOf:
// the copies the cloud has of them, if any. True when that is on the disk.
static bool NoteLostFiles(uint32_t accountId, uint32_t appId,
                          const std::unordered_map<std::string, std::string>& shaOf) {
    LOG("[NS] app=%u: some files never reached the cloud and can't be sent any more; Steam "
        "keeps its own (%zu have an older copy there) and uploads them after the next game",
        appId, shaOf.size());
    return RequireFullList(accountId, appId, shaOf);
}

// Forgets the copies the cloud has a different version of by now. True when that is on the disk.
template <typename CloudFiles>
static bool ForgetReplacedCopies(uint32_t accountId, uint32_t appId, const CloudFiles& cloud) {
    return UpdateOutdatedCopies(accountId, appId, [&](OutdatedCopies& outdated) {
        const size_t before = outdated.shaOf.size();
        for (auto it = outdated.shaOf.begin(); it != outdated.shaOf.end();) {
            const auto copy = cloud.find(it->first);
            it = copy == cloud.end() || HexOfBytes(copy->second.sha) == it->second
                ? std::next(it) : outdated.shaOf.erase(it);
        }
        return outdated.shaOf.size() != before;
    });
}

static OutdatedCopies CurrentOutdatedCopies(uint32_t accountId, uint32_t appId,
                                            const CloudStorage::Manifest& cloud) {
    ForgetReplacedCopies(accountId, appId, cloud);
    OutdatedCopies current;
    UpdateOutdatedCopies(accountId, appId, [](OutdatedCopies&) { return false; }, &current);
    return current;
}

static bool IsOutdated(const OutdatedCopies& outdated, const std::string& name,
                       const std::vector<uint8_t>& sha) {
    const auto copy = outdated.shaOf.find(name);
    return copy != outdated.shaOf.end() && copy->second == HexOfBytes(sha);
}

// The files an answer is about to list. Any other version of them that didn't come from
// the cloud is this device's own cached copy, which isn't what the player has either.
static void LeaveOutOutdatedCopies(uint32_t accountId, uint32_t appId,
                                   const OutdatedCopies& outdated, bool fromCloud, bool fullList,
                                   uint64_t clientCN, uint64_t serverCN,
                                   std::vector<LocalStorage::FileEntry>& files) {
    files.erase(std::remove_if(files.begin(), files.end(), [&](const LocalStorage::FileEntry& f) {
        return IsOutdated(outdated, f.filename, f.sha) ||
               ((f.deleted || !fromCloud) && outdated.shaOf.count(f.filename) > 0);
    }), files.end());
    if (!fullList || !outdated.fullListDue) return;
    // It stays due: Steam can end, or fail to get a file, before it has taken the list.
    {
        std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
        g_fullListGiven.insert(MakeAppAccountKey(accountId, appId));
    }
    UpdateOutdatedCopies(accountId, appId, [&](OutdatedCopies& o) {
        o.fullListCn = serverCN;
        o.hadThatCn = clientCN == serverCN;
        return true;
    });
}

// Steam asks again: with this CN it has taken the full list.
static void ConfirmFullList(uint32_t accountId, uint32_t appId, uint64_t clientCN) {
    bool given;                                    // by this process
    {
        std::lock_guard<std::mutex> lock(g_fullManifestSentMutex);
        given = g_fullListGiven.count(MakeAppAccountKey(accountId, appId)) > 0;
    }
    UpdateOutdatedCopies(accountId, appId, [&](OutdatedCopies& o) {
        if (!o.fullListDue || o.fullListCn == 0 || o.fullListCn != clientCN ||
            (o.hadThatCn && !given)) return false;
        o.fullListDue = o.hadThatCn = false;
        o.fullListCn = 0;
        return true;
    });
}

static bool NeedsFullListAgain(uint32_t accountId, uint32_t appId) {
    {
        std::lock_guard<std::mutex> lock(g_conflictMutex);
        if (g_conflictOverwriteAllowed.count(MakeAppAccountKey(accountId, appId))) return false;
    }
    return CurrentOutdatedCopies(accountId, appId, {}).fullListDue;
}

// Remembers which of this device's files the cloud has (ManifestEntry::cloudCn): manifests of
// earlier versions don't say, and an answer can have got lost. deleted: what Steam is told now
// to delete, which was there at Steam's CN.
static void NoteFilesInCloud(uint32_t accountId, uint32_t appId, const CloudStorage::CloudAppState& cloud,
                             uint64_t clientCN, const std::vector<LocalStorage::FileEntry>& told) {
    using Entry = CloudStorage::ManifestEntry;
    const auto apply = [&](CloudStorage::Manifest& manifest) {
        bool changed = false;
        for (auto& [name, mine] : manifest) {
            if (mine.cloudCn != 0 && mine.cloudCn != Entry::kNotRecorded) continue;
            const auto there = cloud.files.find(name);
            if (there == cloud.files.end() || there->second.sha != mine.sha) continue;
            mine.cloudCn = cloud.cn;
            changed = true;
        }
        for (const auto& file : told) {
            const auto mine = file.deleted ? manifest.find(file.filename) : manifest.end();
            if (mine == manifest.end() || mine->second.cloudCn != Entry::kNotRecorded) continue;
            mine->second.cloudCn = clientCN;
            changed = true;
        }
        return changed;
    };
    CloudStorage::Manifest manifest;
    if (CloudStorage::ReadLocalManifest(accountId, appId, manifest) != FileRead::Ok || !apply(manifest)) return;
    auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
    auto lock = LockWhileSteamWaits(*syncMtx);
    if (lock.owns_lock() &&
        CloudStorage::ReadLocalManifest(accountId, appId, manifest) == FileRead::Ok && apply(manifest))
        CloudStorage::SaveManifestLocal(accountId, appId, manifest);
}

// Turns the cloud's file list into what it will be once the waiting commit has landed.
static bool ApplyWaitingCommit(uint32_t accountId, uint32_t appId, uint64_t localCN,
                               CloudStorage::Manifest& files) {
    PublishJob waiting;
    if (!LoadPendingPublish(accountId, appId, waiting) || waiting.publishCN != localCN)
        return false;
    if (!waiting.lost.empty()) {
        std::unordered_map<std::string, std::string> outdated;
        for (const auto& name : waiting.lost) {
            const auto copy = files.find(name);
            if (copy != files.end()) outdated[name] = HexOfBytes(copy->second.sha);
        }
        NoteLostFiles(accountId, appId, outdated);
    }
    for (const auto& name : *waiting.deletes) files.erase(name);
    for (const auto& [name, meta] : *waiting.uploadMeta) {
        auto& entry = files[name];
        entry.sha = meta.sha;
        entry.timestamp = meta.timestamp;
        entry.size = meta.size;
    }
    return true;
}

// The newest CN this device published per app since Steam started: a cloud that
// moved to it was not moved by another device.
static std::mutex& g_ownPublishMtx = *new std::mutex();
static std::unordered_map<uint64_t, uint64_t>& g_ownPublishedCN =
    *new std::unordered_map<uint64_t, uint64_t>();
static void NoteOwnPublish(uint32_t accountId, uint32_t appId, uint64_t cn) {
    std::lock_guard<std::mutex> lock(g_ownPublishMtx);
    auto& newest = g_ownPublishedCN[MakeAppAccountKey(accountId, appId)];
    newest = (std::max)(newest, cn);
}
static uint64_t OwnPublishedCN(uint32_t accountId, uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_ownPublishMtx);
    const auto it = g_ownPublishedCN.find(MakeAppAccountKey(accountId, appId));
    return it == g_ownPublishedCN.end() ? 0 : it->second;
}

// True when the cloud state is this commit, or was built on it: its publish landed
// even if this device never got to note that.
static bool StateHoldsCommit(const CloudStorage::CloudAppState& state, const PublishJob& job) {
    if (state.cn == job.publishCN && !CanTellFromFiles(job, job.evicted))
        return !job.sentList.empty() && job.sentList == FingerprintOf(state);
    return state.cn >= job.publishCN && HoldCommit(state.files, job);
}

// The cloud can have an earlier commit of this device whose answer never came. This one was
// made on that then, not on what was there before.
static void FindEarlierCommit(PublishJob& job, const CloudStorage::CloudAppState& state) {
    if (state.cn <= job.baseCN) return;
    for (const auto& commit : job.earlier) {
        if (commit.cn != state.cn) continue;
        const auto isThere = [&](const auto& file) {
            const auto it = state.files.find(file.first);
            return it != state.files.end() && it->second.sha == file.second;
        };
        if (commit.shaOf.empty() && (commit.sentList.empty() || commit.sentList != FingerprintOf(state))) continue;
        if (!std::all_of(commit.shaOf.begin(), commit.shaOf.end(), isThere) ||
            std::any_of(commit.deletes.begin(), commit.deletes.end(),
                        [&](const std::string& name) { return state.files.count(name) > 0; })) continue;
        LOG("[NS] Publish app %u: the cloud's CN %llu is this device's own earlier save; CN %llu "
            "was made on it", job.appId, (unsigned long long)state.cn,
            (unsigned long long)job.publishCN);
        NoteOwnPublish(job.accountId, job.appId, state.cn);
        job.baseCN = state.cn;
        job.earlier.clear();
        SavePendingPublish(job);
        return;
    }
}

// True when another device has saved since the state this commit was made on.
static bool IsOvertaken(const CloudStorage::CloudAppState& state, const PublishJob& job) {
    return state.cn > (std::max)(job.baseCN, OwnPublishedCN(job.accountId, job.appId)) &&
           !StateHoldsCommit(state, job);
}

// Whether the local cache still holds exactly the version Steam handed over. CantTell:
// something has the copy open just now.
enum class Cached { Yes, No, CantTell };
static Cached CachedCopyIsCommitted(const PublishJob& job, const std::string& name) {
    const auto meta = job.uploadMeta->find(name);
    if (IsReservedBlobFilename(name) || meta == job.uploadMeta->end() || meta->second.sha.empty())
        return Cached::No;
    const auto cached = LocalStorage::GetFileEntry(job.accountId, job.appId, name);
    if (!cached) return Cached::No;
    if (cached->sha.empty()) return Cached::CantTell;
    return cached->sha == meta->second.sha ? Cached::Yes : Cached::No;
}

// Whether everything the cloud didn't take can still be sent from the local cache.
static Cached CanSendFromCache(const PublishJob& job) {
    Cached all = Cached::Yes;
    for (const auto& name : job.unsent) {
        const Cached one = CachedCopyIsCommitted(job, name);
        if (one == Cached::No) return Cached::No;
        if (one == Cached::CantTell) all = Cached::CantTell;
    }
    return all;
}

// Sends the files the cloud didn't take. Blobs are stored under their content's
// hash, so this needs no app lock: a slow provider would hold it for minutes, and
// Steam waits for that lock when a game starts.
static bool SendUnsentFiles(const PublishJob& job) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
    for (const auto& name : job.unsent) {
        std::vector<uint8_t> data;
        const auto meta = job.uploadMeta->find(name);
        if (LocalStorage::ReadFile(job.accountId, job.appId, name, data) != FileRead::Ok ||
            meta == job.uploadMeta->end() ||
            FileUtil::SHA1(data.data(), data.size()) != meta->second.sha) return false;
        files.emplace_back(name, std::move(data));
    }
    // The folder tokens go first. Their upload may have failed along with the files.
    CloudStorage::UploadTokensAgain(job.accountId, job.appId);
    return CloudWorkQueue::DrainQueueForApp(job.accountId, job.appId) &&
           CloudStorage::UploadCasBlobs(job.accountId, job.appId, std::move(files));
}

// A commit still waiting to reach the cloud joins this newer one. Steam counts
// its files as synced and won't hand them over again, so replacing its saved list
// would lose them. Not when another device has saved since the waiting commit was
// made: then that device's version of those files stands.
static void CarryWaitingCommit(PublishJob& job) {
    PublishJob waiting;
    if (!LoadPendingPublish(job.accountId, job.appId, waiting) ||
        waiting.publishCN > job.publishCN) return;
    if (job.baseCN > waiting.baseCN) {
        LOG("[NS] Publish app %u: leaving out the commit still waiting at CN %llu: the cloud "
            "has moved from CN %llu to %llu since", job.appId,
            (unsigned long long)waiting.publishCN, (unsigned long long)waiting.baseCN,
            (unsigned long long)job.baseCN);
        return;
    }
    std::unordered_set<std::string> replaced(job.uploads->begin(), job.uploads->end());
    replaced.insert(job.deletes->begin(), job.deletes->end());
    size_t carried = 0;
    for (const auto& name : *waiting.uploads) {
        if (replaced.count(name)) continue;
        if (waiting.unsent.count(name) && CachedCopyIsCommitted(waiting, name) == Cached::No) {
            waiting.lost.insert(name);
            continue;
        }
        job.uploads->push_back(name);
        if (waiting.unsent.count(name)) job.unsent.insert(name);
        const auto meta = waiting.uploadMeta->find(name);
        if (meta != waiting.uploadMeta->end()) (*job.uploadMeta)[name] = meta->second;
        const auto platforms = waiting.filePlatforms->find(name);
        if (platforms != waiting.filePlatforms->end())
            (*job.filePlatforms)[name] = platforms->second;
        ++carried;
    }
    for (const auto& name : *waiting.deletes) {
        if (replaced.count(name)) continue;
        job.deletes->push_back(name);
        ++carried;
    }
    for (const auto& name : waiting.lost)
        if (!replaced.count(name)) job.lost.insert(name);
    job.earlier = std::move(waiting.earlier);
    if (waiting.tried) {
        PublishJob::Earlier commit;
        commit.cn = waiting.publishCN;
        for (const auto& [name, meta] : *waiting.uploadMeta)
            if (!waiting.evicted.count(name)) commit.shaOf[name] = meta.sha;
        commit.deletes = *waiting.deletes;
        commit.sentList = waiting.sentList;
        job.earlier.push_back(std::move(commit));
        constexpr size_t kKept = 20;
        if (job.earlier.size() > kKept) job.earlier.erase(job.earlier.begin());
    }
    if (carried)
        LOG("[NS] Publish app %u: CN %llu also carries %zu file(s) of CN %llu, which never "
            "reached the cloud", job.appId, (unsigned long long)job.publishCN, carried,
            (unsigned long long)waiting.publishCN);
}

// Takes a dropped commit back on this device. Goes back to the CN this device last shared
// with the cloud, so the game's next upload is checked against the newer cloud save and
// Steam can ask which to keep. Safe to repeat: its list, which says that it was dropped, only
// goes when all the rest is on the disk.
static void TakeBackDroppedCommit(PublishJob job) {
    auto syncMtx = CloudStorage::AcquireAppSyncMutex(job.accountId, job.appId);
    auto lock = CoopYield::LockCooperatively(*syncMtx);
    // The working manifest would put these files into the next publish by itself.
    CloudStorage::Manifest manifest;
    if (CloudStorage::ReadLocalManifest(job.accountId, job.appId, manifest) == FileRead::Unreadable)
        return;
    for (const auto& [name, meta] : *job.uploadMeta) {
        const auto it = manifest.find(name);
        if (it != manifest.end() && it->second.sha == meta.sha) manifest.erase(it);
    }
    bool saved = CloudStorage::SaveManifestLocal(job.accountId, job.appId, manifest);
    // All of the other device's files, not only those changed since the CN Steam is at.
    // Else it would keep this commit's files next to them.
    // Only once: when this is repeated, Steam can have taken it already.
    if (!job.listRequired) {
        job.listRequired = RequireFullList(job.accountId, job.appId);
        saved &= job.listRequired && SavePendingPublish(job);
    }
    saved &= CloudStorage::RemoveManifestSnapshots(job.accountId, job.appId, job.baseCN + 1, job.publishCN);
    if (LocalStorage::GetChangeNumber(job.accountId, job.appId) == job.publishCN)
        LocalStorage::SetChangeNumber(job.accountId, job.appId, job.baseCN);
    saved &= LocalStorage::IsChangeNumberSaved(job.accountId, job.appId);
    // Its upload markers would keep the other device's save from Steam.
    saved &= PendingOpsJournal::RecordUploadBatchEnd(job.accountId, job.appId, job.publishCN);
    if (saved) ClearPendingPublish(job.accountId, job.appId, job.publishCN);
}

// Another device saved after this commit was made, and its save stands. The decision is
// written down before anything else changes: whatever is cut short after that is finished
// later (FinishInterruptedCommit). As long as it can't be written, nothing is decided.
static void ForgetCommit(PublishJob job, uint64_t cloudCN) {
    job.dropped = true;
    if (!SavePendingPublish(job)) return;
    LOG("[NS] app=%u: the cloud is at CN %llu, saved by another device, while this device's CN "
        "%llu was made on CN %llu; keeping the cloud's save", job.appId,
        (unsigned long long)cloudCN, (unsigned long long)job.publishCN,
        (unsigned long long)job.baseCN);
    TakeBackDroppedCommit(job);
}

// Keeps files that only this device has as a "Not uploaded yet" save snapshot. False
// when that failed but can work later.
static bool SnapshotUnpublishedCommit(const PublishJob& job) {
    if (job.uploads->empty() && job.deletes->empty()) return true;
    try {
        SaveSnapshots::OfflineBatch offline;
        offline.cn = job.publishCN;
        offline.uploads = *job.uploads;
        offline.deletes = *job.deletes;
        for (const auto& [name, meta] : *job.uploadMeta) {
            SaveSnapshots::FileRef ref;
            ref.sha = meta.sha;
            ref.size = meta.size;
            ref.timestamp = meta.timestamp;
            offline.uploadMeta.emplace(name, std::move(ref));
        }
        auto snapMtx = SaveSnapshots::AppMutex(job.accountId, job.appId);
        std::lock_guard<std::mutex> snapLock(*snapMtx);
        return SaveSnapshots::CaptureCommittedOffline(job.accountId, job.appId, offline);
    } catch (const std::exception& e) {
        LOG("[NS] CompleteBatch(pub) app %u: save snapshot threw: %s", job.appId, e.what());
    } catch (...) {
        LOG("[NS] CompleteBatch(pub) app %u: save snapshot threw", job.appId);
    }
    return false;
}

// The cloud holds the commit now. Steam's later deltas start from the snapshot of the
// local manifest at its CN: a file in there that the cloud lacks would be reported as
// deleted, and Steam would delete the player's copy. evicted: files of this commit that
// went beyond the game's quota. True when all of this is on the disk, so that the commit's
// list isn't needed any more; else NotePublishedLater() does the rest. Caller holds the app
// sync mutex.
static bool AlignManifestWithPublished(const PublishJob& job,
                                       const CloudStorage::CloudAppState& published,
                                       const std::vector<std::string>& evicted = {}) {
    const uint32_t accountId = job.accountId;
    const uint32_t appId = job.appId;
    // Up to 2.7.1, commits that only got there as part of this one have such snapshots too.
    // When another device has built on this commit already, so has this commit itself.
    const bool exact = published.cn == job.publishCN;
    CloudStorage::Manifest manifest;
    if (CloudStorage::ReadLocalManifest(accountId, appId, manifest) == FileRead::Unreadable)
        return false;

    // Else the manifest has the files of a newer commit already.
    const bool newest = LocalStorage::GetChangeNumber(accountId, appId) == job.publishCN;
    bool lost = false;
    std::unordered_map<std::string, std::string> outdated;
    const auto setTo = [&](const std::string& name, const CloudStorage::FileEntry& there) {
        auto& entry = manifest[name];
        if (entry.sha != there.sha) entry = {there.sha, there.timestamp, there.size};
    };
    // The player's version of this file isn't there.
    const auto noteLost = [&](const std::string& name) {
        lost = true;
        const auto there = published.files.find(name);
        if (there == published.files.end()) return;
        outdated[name] = HexOfBytes(there->second.sha);
        setTo(name, there->second);
    };
    for (const auto& name : job.lost) noteLost(name);
    for (const auto& name : *job.uploads) {
        const auto meta = job.uploadMeta->find(name);
        if (!exact || meta == job.uploadMeta->end() ||
            std::find(evicted.begin(), evicted.end(), name) != evicted.end()) continue;
        const auto there = published.files.find(name);
        if (there == published.files.end() || there->second.sha != meta->second.sha)
            noteLost(name);
        else if (newest)
            setTo(name, there->second);
    }
    for (auto it = manifest.begin(); it != manifest.end();) {
        const auto there = published.files.find(it->first);
        if (there == published.files.end()) {
            it = manifest.erase(it);
            continue;
        }
        if (it->second.sha == there->second.sha) it->second.cloudCn = published.cn;
        ++it;
    }
    // First of all: it proves that the commit was published (LoadPendingPublish), and the rest
    // follows from it. Without that, this device's next save would seem to be made before
    // another device's.
    if (exact && newest &&
        !CloudStorage::SaveManifestSnapshot(accountId, appId, job.publishCN, manifest)) return false;
    // Files that are left out aren't deleted, but a delta from an earlier CN would say so.
    bool saved = CloudStorage::RemoveManifestSnapshots(accountId, appId, evicted.empty() ? job.baseCN + 1 : 1,
                                                       exact ? job.publishCN - 1 : job.publishCN);
    saved &= ForgetReplacedCopies(accountId, appId, published.files);   // some are uploaded now
    if (lost) saved &= NoteLostFiles(accountId, appId, outdated);
    if (exact) {
        saved &= CloudStorage::SaveManifestLocal(accountId, appId, manifest);
        // Else this commit would look like another device's from the next start on.
        saved &= LocalStorage::IsChangeNumberSaved(accountId, appId);
    }
    return saved;
}

// For a commit that is known to be published, when that couldn't be noted completely: something
// had one of the files open, or Steam ended. Needs no cloud.
static void NotePublishedLater(const PublishJob& job) {
    const uint32_t accountId = job.accountId;
    const uint32_t appId = job.appId;
    auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
    auto lock = CoopYield::LockCooperatively(*syncMtx);
    CloudStorage::Manifest then;
    if (CloudStorage::LoadManifestSnapshot(accountId, appId, job.publishCN, then) != FileRead::Ok) return;
    bool saved = true;
    const uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);
    if (localCN <= job.publishCN) {                // else a newer commit has noted its own
        if (localCN < job.publishCN) LocalStorage::SetChangeNumber(accountId, appId, job.publishCN);
        saved &= LocalStorage::IsChangeNumberSaved(accountId, appId);
        saved &= CloudStorage::RemoveManifestSnapshots(accountId, appId, job.baseCN + 1, job.publishCN - 1);
        saved &= ForgetReplacedCopies(accountId, appId, then);
        if (!job.lost.empty()) {
            std::unordered_map<std::string, std::string> outdated;
            for (const auto& name : job.lost) {
                const auto there = then.find(name);
                if (there != then.end()) outdated[name] = HexOfBytes(there->second.sha);
            }
            saved &= NoteLostFiles(accountId, appId, outdated);
        }
        saved &= CloudStorage::SaveManifestLocal(accountId, appId, then);
    }
    saved &= PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, job.publishCN);
    if (saved) ClearPendingPublish(accountId, appId, job.publishCN);
}

// Delay step between publish attempts, and how long an app waits before another
// catch-up: a cloud that keeps refusing is not retried on every changelist, but a
// Steam session that lasts for weeks (a Deck sleeps rather than restarts) still
// gets more than one try. Atomic only so tests can shorten them.
static std::atomic<int> g_publishRetryDelayMs{2000};
static std::atomic<int> g_catchUpIntervalMs{10 * 60 * 1000};

enum class PublishOutcome {
    Published,   // the cloud holds publishCN: published by this call, or found there
    Failed,      // didn't work out; the commit keeps waiting
    Overtaken,   // another device saved since the commit was made
};

// Runs on a background thread. When this call itself published, *outBase gets the
// cloud state it replaced, *outPublished the state it uploaded (both for save
// snapshots), and *outDidPublish is true. When overtaken, *outBase gets the other
// device's state. *outNoted: published, and this device has noted all that follows from it.
PublishOutcome RunPublish(PublishJob& job, bool* outNoted,
                          CloudStorage::CloudAppState* outBase = nullptr,
                          CloudStorage::CloudAppState* outPublished = nullptr,
                          bool* outDidPublish = nullptr) {
    *outNoted = false;
    if (outDidPublish) *outDidPublish = false;
    const uint32_t accountId = job.accountId;
    const uint32_t appId = job.appId;
    const uint64_t publishCN = job.publishCN;
    const auto alreadyThere = [&](const CloudStorage::CloudAppState& state) {
        *outNoted = AlignManifestWithPublished(job, state, {job.evicted.begin(), job.evicted.end()});
        NoteOwnPublish(accountId, appId, publishCN);
        const bool ended = PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, publishCN);
        if (state.cn == publishCN) *outNoted &= ended;       // else there is no proof for later
        return PublishOutcome::Published;
    };
    bool filesSent = job.unsent.empty();
    constexpr int kMaxAttempts = 4;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (attempt > 1) {
            if (CloudStorage::IsShuttingDown()) {
                LOG("[NS] CompleteBatch(pub) app %u: shutdown detected, aborting publish retries",
                    appId);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(
                g_publishRetryDelayMs.load(std::memory_order_relaxed) * (attempt - 1)));
        }
        if (!filesSent || job.partial) {
            // Look first: files are only sent for a commit that still stands, and
            // whether it does must not depend on being able to send them.
            auto seen = CloudStorage::FetchCloudState(accountId, appId);
            const bool cloudHasState = seen.status == CloudStorage::StateFetchStatus::Ok;
            if (cloudHasState) FindEarlierCommit(job, seen.state);
            if (cloudHasState && IsOvertaken(seen.state, job)) {
                if (outBase) *outBase = std::move(seen.state);
                return PublishOutcome::Overtaken;
            }
            const bool there = cloudHasState && StateHoldsCommit(seen.state, job);
            if (job.partial && !there) return PublishOutcome::Failed;   // waits for the next batch
            const Cached sendable = there ? Cached::Yes : CanSendFromCache(job);
            if (sendable == Cached::CantTell) {
                LOG("[NS] CompleteBatch(pub): publish %d/%d for app %u: a file to be sent can't be "
                    "read now", attempt, kMaxAttempts, appId);
                continue;
            }
            if (sendable == Cached::No) {
                LOG("[NS] CompleteBatch(pub) app %u: some files of CN %llu changed or left the "
                    "cache since their upload failed; not publishing (the next upload will)",
                    appId, (unsigned long long)publishCN);
                return PublishOutcome::Failed;
            }
            filesSent = there ||
                        ((cloudHasState ||
                          seen.status == CloudStorage::StateFetchStatus::NotFound) &&
                         SendUnsentFiles(job));
            if (!filesSent) {
                LOG("[NS] CompleteBatch(pub): publish %d/%d for app %u: sending the files failed",
                    attempt, kMaxAttempts, appId);
                continue;
            }
        }
        auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
        std::lock_guard<std::mutex> lock(*syncMtx);
        auto result = CloudStorage::FetchCloudState(accountId, appId);
        // NotFound = new app (no cloud state yet); proceed with empty base.
        if (result.status != CloudStorage::StateFetchStatus::Ok &&
            result.status != CloudStorage::StateFetchStatus::NotFound) {
            LOG("[NS] CompleteBatch(pub): publish %d/%d skipped for app %u: cloud fetch failed",
                attempt, kMaxAttempts, appId);
            continue;
        }
        CloudStorage::CloudAppState publishState = std::move(result.state);
        if (result.status == CloudStorage::StateFetchStatus::NotFound) {
            // Fresh app: start from an empty, CN-0 base; uploads layer on below.
            publishState = CloudStorage::CloudAppState{};
            LOG("[NS] CompleteBatch(pub) app %u: no cloud state yet (NotFound); "
                "publishing initial state for batch CN %llu",
                appId, (unsigned long long)publishCN);
        }
        // Never replace what another device saved since the commit was made.
        FindEarlierCommit(job, publishState);
        if (IsOvertaken(publishState, job)) {
            if (outBase) *outBase = std::move(publishState);
            return PublishOutcome::Overtaken;
        }
        // An older state than the commit was made on is another provider's, or a copy
        // from another time: nothing tells which save is newer, so don't decide here.
        if (job.catchUp && result.status == CloudStorage::StateFetchStatus::Ok &&
            publishState.cn < job.baseCN) {
            LOG("[NS] CompleteBatch(pub) app %u: the cloud is at CN %llu, but CN %llu was made on "
                "CN %llu; leaving it for the next upload", appId,
                (unsigned long long)publishState.cn, (unsigned long long)publishCN,
                (unsigned long long)job.baseCN);
            return PublishOutcome::Failed;
        }
        if (publishState.cn >= publishCN) {
            LOG("[NS] CompleteBatch(pub): publish aborted for app %u: cloud CN %llu >= batch CN %llu",
                appId, publishState.cn, publishCN);
            return alreadyThere(publishState);
        }
        // GC deletes this state's unreferenced blobs once we publish; a save
        // snapshot keeps them (it may be another device's progress).
        CloudStorage::CloudAppState attemptBase = publishState;

        // Apply the batch as a delta; rebuilding from local cache truncates
        // thin manifests.
        uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);

        CloudIntercept::BatchMergeInputs mergeIn;
        mergeIn.cloudCn = publishState.cn;
        mergeIn.localCn = localCN;
        if (publishState.cn < localCN) {
            CloudStorage::Manifest local;
            if (CloudStorage::ReadLocalManifest(accountId, appId, local) == FileRead::Unreadable)
                continue;                         // without its files they would be left out
            for (const auto& [name, me] : local) {
                if (me.cloudCn && me.cloudCn <= publishState.cn) continue;   // deleted there since
                CloudIntercept::BatchFileMeta bm;
                bm.sha = me.sha;
                bm.timestamp = me.timestamp;
                bm.size = me.size;
                mergeIn.localManifest[name] = std::move(bm);
            }
        }
        mergeIn.deletes = *job.deletes;
        mergeIn.filePlatforms = *job.filePlatforms;
        bool allKnown = true;
        for (const auto& filename : *job.uploads) {
            if (IsReservedBlobFilename(filename)) continue;
            CloudIntercept::BatchFileMeta bm;
            auto metaIt = job.uploadMeta->find(filename);
            if (metaIt != job.uploadMeta->end()) {
                bm.sha = metaIt->second.sha;
                bm.timestamp = metaIt->second.timestamp;
                bm.size = metaIt->second.size;
            } else {
                auto entry = LocalStorage::GetFileEntry(accountId, appId, filename);
                if (!entry.has_value()) continue;
                allKnown &= !entry->sha.empty();
                bm.sha = entry->sha;
                bm.timestamp = entry->timestamp;
                bm.size = entry->rawSize;
            }
            mergeIn.uploads.push_back(filename);
            mergeIn.uploadMeta[filename] = std::move(bm);
        }
        if (!allKnown) continue;                  // one of them can't be read now

        size_t cloudBefore = publishState.files.size();
        publishState.files = CloudIntercept::MergeBatchIntoPublishState(
            std::move(publishState.files), mergeIn);
        LOG("[NS] CompleteBatch(pub) app %u: merged batch delta onto cloud state "
            "(cloud CN %llu, local CN %llu; %zu cloud file(s) in, %zu published)",
            appId, (unsigned long long)publishState.cn,
            (unsigned long long)localCN, cloudBefore, publishState.files.size());

        // Capture PICS quota into cloud state for cross-machine propagation.
        {
            uint64_t q = 0; uint32_t f = 0;
            if (publishState.quota.maxNumFiles == 0 &&
                SteamKvInjector::ReadAppQuota(appId, q, f) && f > 0 && q > 0 &&
                f != kFallbackMaxFiles) {
                publishState.quota.quotaBytes = q;
                publishState.quota.maxNumFiles = f;
                publishState.quota.fetchedAtUnix = static_cast<uint64_t>(time(nullptr));
                publishState.quota.lastSeenBuildId = publishState.appBuildId;
                LOG("[NS] CompleteBatch(pub) app=%u: captured PICS quota=%llu files=%u",
                    appId, (unsigned long long)q, f);
            }
        }

        // Native over-quota eviction before publishing.
        uint64_t evictBytes = publishState.quota.quotaBytes;
        uint32_t evictFiles = publishState.quota.maxNumFiles;
        {
            uint64_t liveBytes = 0; uint32_t liveFiles = 0;
            if (SteamKvInjector::ReadAppQuota(appId, liveBytes, liveFiles) &&
                liveFiles > 0) {
                evictBytes = liveBytes;
                evictFiles = liveFiles;
            }
        }
        auto evicted = ApplyNativeOverQuotaEviction(accountId, appId,
                                                    publishState.files,
                                                    evictBytes, evictFiles);
        if (!evicted.empty())
            LOG("[NS] CompleteBatch(pub) app=%u: evicting %zu over-quota file(s)",
                appId, evicted.size());

        publishState.cn = publishCN;
        if (job.buildId) publishState.appBuildId = *job.buildId;
        // From now on it can be there without an answer: written down first.
        std::unordered_set<std::string> leftOut;
        for (const auto& name : evicted)
            if (job.uploadMeta->count(name)) leftOut.insert(name);
        std::string sentList = CanTellFromFiles(job, leftOut) ? "" : FingerprintOf(publishState);
        if (!job.tried || leftOut != job.evicted || sentList != job.sentList) {
            const bool triedBefore = std::exchange(job.tried, true);
            job.evicted.swap(leftOut);
            job.sentList.swap(sentList);
            // Unless there is no list of it anyway: then now is the only chance.
            if (!SavePendingPublish(job) && HasPendingPublishFor(accountId, appId, publishCN)) {
                job.tried = triedBefore;
                job.evicted.swap(leftOut);
                job.sentList.swap(sentList);
                LOG("[NS] CompleteBatch(pub): publish %d/%d for app %u: can't write down that it is "
                    "tried", attempt, kMaxAttempts, appId);
                continue;
            }
        }
        CloudStorage::CloudAppState attemptPublished;
        if (CloudStorage::PublishCloudState(accountId, appId, publishState,
                                            /*lockOnly=*/false, &attemptPublished,
                                            /*mergedOntoCN=*/attemptBase.cn)) {
            LOG("[NS] CompleteBatch(pub): publish %d/%d succeeded for app %u at CN=%llu",
                attempt, kMaxAttempts, appId, (unsigned long long)publishCN);
            if (outBase) *outBase = std::move(attemptBase);
            if (outDidPublish) *outDidPublish = true;
            for (const auto& name : evicted)
                CloudStorage::DeleteBlobStaged(accountId, appId, name);
            // Without the evicted files, too: else a later delta from here reports them as
            // deleted, and Steam deletes the player's copies.
            *outNoted = AlignManifestWithPublished(job, attemptPublished, evicted);
            if (outPublished) *outPublished = std::move(attemptPublished);
            NoteOwnPublish(accountId, appId, publishCN);
            *outNoted &= PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, publishCN);
            return PublishOutcome::Published;
        }
        LOG("[NS] CompleteBatch(pub): publish %d/%d failed for app %u",
            attempt, kMaxAttempts, appId);
    }

    // Nothing reached the cloud: downgrade to UploadPending, not clear.
    // RecordUploadBatchEnd here would drop the marker and let stale cloud
    // state overwrite unpublished saves.
    PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);
    LOG("[NS] CompleteBatch(pub): all publish attempts exhausted for app %u "
        "-- upload left pending", appId);
    return PublishOutcome::Failed;
}

// When each app's last catch-up started (see g_catchUpIntervalMs).
std::mutex& g_catchUpMtx = *new std::mutex();
std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>& g_catchUpStarted =
    *new std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>();

// Detached publish behind a pending-publish barrier, so the next BeginBatch,
// changelist and session release wait for it.
void StartPublish(PublishJob job) {
    if (!job.catchUp) {   // a new commit doesn't wait out an older one's retry interval
        std::lock_guard<std::mutex> lock(g_catchUpMtx);
        g_catchUpStarted.erase(MakeAppAccountKey(job.accountId, job.appId));
    }
    std::promise<void> publishPromise;
    CloudStorage::SetPendingPublish(job.accountId, job.appId,
                                    publishPromise.get_future().share());
    std::thread([job = std::move(job), publishPromise = std::move(publishPromise)]() mutable {
        CloudStorage::InflightSyncScope pubGuard;
        if (!pubGuard.entered) {
            publishPromise.set_value();
            return;
        }
        CloudStorage::CloudAppState snapBase, snapPublished;
        bool didPublish = false, noted = false;
        auto outcome = PublishOutcome::Failed;
        try {
            {
                CloudProviderPriority::CriticalScope saves;   // publishing a save goes before everything
                outcome = RunPublish(job, &noted, &snapBase, &snapPublished, &didPublish);
            }
            // Before the barrier opens: Steam then downloads the other device's files over
            // the cached ones. Only dropped once a snapshot has them, which a shutdown can
            // cut short; the next changelist or batch gets back to it then.
            if (outcome == PublishOutcome::Overtaken && SnapshotUnpublishedCommit(job) &&
                !CloudStorage::IsShuttingDown())
                ForgetCommit(job, snapBase.cn);
            // Else the next launch finds the commit in the cloud, and notes the rest then.
            if (outcome == PublishOutcome::Published && noted)
                ClearPendingPublish(job.accountId, job.appId, job.publishCN);
        } catch (const std::exception& e) {
            LOG("[NS] CompleteBatch(pub) app %u: publish threw: %s; the commit keeps waiting",
                job.appId, e.what());   // out of memory, say: Steam must survive that
        } catch (...) {
            LOG("[NS] CompleteBatch(pub) app %u: publish threw; the commit keeps waiting", job.appId);
        }
        // Resolve the barrier BEFORE GC — session release must not wait on housekeeping.
        publishPromise.set_value();
        // Snapshots and blob GC below are housekeeping: they wait for everything else.
        CloudProviderPriority::LowScope housekeeping;
        if (outcome == PublishOutcome::Failed) SnapshotUnpublishedCommit(job);   // only here so far
        if (outcome != PublishOutcome::Published) return;
        // Save snapshots, then GC (best-effort housekeeping), after the barrier.
        // One lock for both, so GC never deletes blobs a capture still needs.
        try {
            auto snapMtx = SaveSnapshots::AppMutex(job.accountId, job.appId);
            std::lock_guard<std::mutex> snapLock(*snapMtx);
            if (didPublish && !SaveSnapshots::CaptureAfterPublish(job.accountId, job.appId,
                                                                  snapBase, snapPublished))
                return;       // the replaced save is only in the cloud: leave its blobs there
            CloudStorage::GarbageCollectBlobs(job.accountId, job.appId);
        } catch (const std::exception& e) {
            LOG("[NS] CompleteBatch(pub) app %u: housekeeping threw: %s", job.appId, e.what());
        } catch (...) {
            LOG("[NS] CompleteBatch(pub) app %u: housekeeping threw", job.appId);
        }
    }).detach();
}

// Whatever a crash, a full disk or a file in use has left half done.
static void FinishInterruptedCommit(uint32_t accountId, uint32_t appId) {
    PublishJob waiting;
    {
        std::lock_guard<std::mutex> starting(g_batchStartingMutex);
        if (CloudStorage::IsPublishPending(accountId, appId)) return;   // it may be going back
        // Once its list is saved, a commit counts: Steam has the files at that CN.
        if (LoadPendingPublish(accountId, appId, waiting)) {
            if (waiting.publishCN > LocalStorage::GetChangeNumber(accountId, appId))
                LocalStorage::SetChangeNumber(accountId, appId, waiting.publishCN);
            return;
        }
        waiting = PublishJob();
        if (!LoadPublishNote(accountId, appId, waiting)) return;
    }
    if (waiting.dropped) TakeBackDroppedCommit(waiting);
    else NotePublishedLater(waiting);
}

// The last CN this device had in common with the cloud: a waiting commit isn't. Steam
// knows it when other devices' saves were downloaded since (that leaves the local CN).
static uint64_t LastSharedCN(uint32_t accountId, uint32_t appId) {
    const uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);
    PublishJob waiting;
    if (LoadPendingPublish(accountId, appId, waiting) && waiting.publishCN == localCN)
        return (std::max)(waiting.baseCN, OwnPublishedCN(accountId, appId));
    return (std::max)(localCN, SteamCN(MakeAppAccountKey(accountId, appId)));
}

// Called with a definite cloud CN before relying on the local one. When the cloud has
// moved past the CN a waiting commit was made on, a background publish settles it: it
// is dropped if another device saved, or marked done if its own publish had landed.
// Steam's thread waits for that only within its budget.
static WaitingCommit SettleWaitingCommit(uint32_t accountId, uint32_t appId, uint64_t cloudCN,
                                         bool batchStarts) {
    uint64_t localCN = 0;
    {
        std::lock_guard<std::mutex> starting(g_batchStartingMutex);
        // In this order: a publish that ends in between has cleared the list by then.
        const bool running = CloudStorage::IsPublishPending(accountId, appId);
        localCN = LocalStorage::GetChangeNumber(accountId, appId);
        PublishJob waiting;
        if (!LoadPendingPublish(accountId, appId, waiting) || waiting.publishCN != localCN ||
            cloudCN <= (std::max)(waiting.baseCN, OwnPublishedCN(accountId, appId)))
            return {localCN, false};
        // A batch in progress publishes the commit with its own files and settles it then.
        if (!batchStarts && (g_batchStarting.count(MakeAppAccountKey(accountId, appId)) ||
                             BatchTracker_ActiveId(accountId, appId) != 0))
            return {localCN, true};
        if (!running) {
            waiting.catchUp = true;
            StartPublish(std::move(waiting));
        }
    }
    const bool ended = CloudStorage::WaitForPendingPublish(accountId, appId);
    return {LocalStorage::GetChangeNumber(accountId, appId),
            !ended || HasPendingPublishFor(accountId, appId, localCN)};
}

} // namespace

#ifdef CLOUDREDIRECT_TESTING
void SetPublishTimingForTesting(int retryDelayMs, int catchUpIntervalMs) {
    g_publishRetryDelayMs.store(retryDelayMs);
    g_catchUpIntervalMs.store(catchUpIntervalMs);
}
#endif

// Called from GetAppFileChangelist once any earlier publish for the app has
// settled. A local CN ahead of the cloud CN means a commit that didn't reach the
// cloud (its upload failed, or Steam exited first); publish it now instead of
// waiting for the game's next upload.
void MaybeStartCatchUpPublish(uint32_t accountId, uint32_t appId,
                              uint64_t localCN, uint64_t cloudCN) {
    if (accountId == 0 || localCN <= cloudCN) return;
    const uint64_t key = MakeAppAccountKey(accountId, appId);
    // Held until the publish barrier is up: BeginBatch registers here first and then
    // waits for running publishes, so either it sees this one or this one sees it. An
    // upload batch publishes the waiting commit together with its own files.
    std::lock_guard<std::mutex> starting(g_batchStartingMutex);
    if (g_batchStarting.count(key) || BatchTracker_ActiveId(accountId, appId) != 0 ||
        CloudStorage::IsPublishPending(accountId, appId)) return;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(g_catchUpMtx);
        const auto last = g_catchUpStarted.find(key);
        if (last != g_catchUpStarted.end() &&
            now - last->second < std::chrono::milliseconds(g_catchUpIntervalMs.load())) return;
    }
    PublishJob job;
    if (!LoadPendingPublish(accountId, appId, job) || job.publishCN != localCN) {
        // Without the commit's file list, publishing would put the cloud's old
        // content under the new CN (Steam would then think it was synced).
        LOG("[NS] CatchUp app=%u: cloud CN %llu is behind local CN %llu, but the cut-off "
            "publish's file list wasn't saved; not publishing (the next upload will)",
            appId, (unsigned long long)cloudCN, (unsigned long long)localCN);
        return;
    }
    if (job.partial) return;            // waits for the batch that completes it
    // A later upload was cut off: first it must become the waiting commit (NoteCutOffUpload), or
    // it would find this one in the cloud and take it for another device's.
    if (!PendingOpsJournal::IsReadable(accountId, appId)) return;
    const auto cutOff = PendingOpsJournal::InterruptedUpload(accountId, appId);
    if (cutOff && cutOff->cn > job.publishCN) return;
    // Only onto the state the commit was made on, or a cloud that has none. Past it,
    // another device saved (SettleWaitingCommit); an older one is another provider's.
    if (cloudCN != 0 && cloudCN != job.baseCN) return;
    {
        std::lock_guard<std::mutex> lk(g_catchUpMtx);
        g_catchUpStarted[key] = now;
    }
    job.catchUp = true;
    LOG("[NS] CatchUp app=%u: cloud CN %llu is behind local CN %llu (an earlier %s); "
        "publishing its %zu upload(s), %zu delete(s) now",
        appId, (unsigned long long)cloudCN, (unsigned long long)localCN,
        job.unsent.empty() ? "publish was cut off" : "upload failed",
        job.uploads->size(), job.deletes->size());
    StartPublish(std::move(job));
}

void InstallCatchUpPublishOnFetch() {
    CloudStorage::SetStateLoadedHook([](uint32_t accountId, uint32_t appId, uint64_t cloudCN) {
        // A publish in flight fetches the state itself: that's not a cut-off one.
        if (accountId == 0 || CloudStorage::IsPublishPending(accountId, appId)) return;
        const uint64_t localCN = LocalStorage::GetChangeNumber(accountId, appId);
        if (localCN > cloudCN) MaybeStartCatchUpPublish(accountId, appId, localCN, cloudCN);
    });
}

// Commits a batch's files on this device: local manifest and CN as Steam has them.
static void CommitBatchLocally(
        uint32_t accountId, uint32_t appId, uint64_t cn,
        const std::vector<std::string>& uploads, const std::vector<std::string>& deletes,
        const std::unordered_map<std::string, UploadFileMeta>& uploadMeta) {
    // Cooperative acquire: hard lock_guard would block BMainLoop past the 15s watchdog.
    auto syncMtx = CloudStorage::AcquireAppSyncMutex(accountId, appId);
    auto lock = CoopYield::LockCooperatively(*syncMtx);
    LocalStorage::SetChangeNumber(accountId, appId, cn);
    CloudStorage::Manifest localManifest;
    if (CloudStorage::ReadLocalManifest(accountId, appId, localManifest) == FileRead::Unreadable) {
        LOG("[NS] CompleteBatch app=%u: local CN advanced to %llu; the manifest can't be read now",
            appId, (unsigned long long)cn);
        return;                        // BeginBatch could, so this shouldn't happen
    }
    for (const auto& filename : deletes)
        localManifest.erase(filename);
    for (const auto& filename : uploads) {
        if (IsReservedBlobFilename(filename)) continue;
        CloudStorage::ManifestEntry me;
        auto metaIt = uploadMeta.find(filename);
        if (metaIt != uploadMeta.end()) {
            me.sha = metaIt->second.sha;
            me.timestamp = metaIt->second.timestamp;
            me.size = metaIt->second.size;
        } else {
            auto entry = LocalStorage::GetFileEntry(accountId, appId, filename);
            if (!entry.has_value()) continue;
            me.sha = entry->sha;
            me.timestamp = entry->timestamp;
            me.size = entry->rawSize;
        }
        me.cloudCn = 0;
        localManifest[filename] = std::move(me);
    }
    CloudStorage::SaveManifestLocal(accountId, appId, localManifest);
    // With a cloud, once the commit is there (AlignManifestWithPublished): Steam's deltas
    // must not start from files that another device's save may still replace.
    if (!CloudStorage::IsCloudActive() && !CloudStorage::IsSignedOut())
        CloudStorage::SaveManifestSnapshot(accountId, appId, cn);
    LOG("[NS] CompleteBatch app=%u: local CN advanced to %llu + manifest saved",
        appId, (unsigned long long)cn);
}

// The publish of a batch: owns copies of its metadata.
static PublishJob JobForBatch(uint32_t accountId, uint32_t appId, const UploadBatchState& batch) {
    PublishJob job;
    job.accountId = accountId;
    job.appId = appId;
    job.publishCN = batch.assignedCN;
    // BeginBatch can be answered from a cloud state fetched just before this device's
    // own last publish.
    job.baseCN = (std::max)(batch.baseCN, OwnPublishedCN(accountId, appId));
    job.buildId = batch.appBuildId;
    *job.uploadMeta = batch.uploadMeta;
    *job.filePlatforms = batch.filePlatforms;
    job.uploads->assign(batch.uploads.begin(), batch.uploads.end());
    job.deletes->assign(batch.deletes.begin(), batch.deletes.end());
    job.lost = batch.failed;
    job.tried = CloudStorage::IsCloudActive();
    return job;
}

// Saves the list that lets this device finish the commit later, in this session or
// another. False when it couldn't be finished then: no cloud set up, a cached copy that
// isn't what Steam handed over, or a list that can't be written.
static bool SaveWaitingCommit(PublishJob& job) {
    if (!CloudStorage::IsCloudActive() && !CloudStorage::IsSignedOut()) return false;
    CarryWaitingCommit(job);
    return CanSendFromCache(job) != Cached::No && SavePendingPublish(job);
}

// These files didn't reach the cloud, and this device can't send them later. Unless they are
// published after all, that is.
static void NoteLostUploads(uint32_t accountId, uint32_t appId, const UploadBatchState& batch) {
    if (!CloudStorage::IsCloudActive() && !CloudStorage::IsSignedOut()) return;   // no cloud set up
    // BeginBatch has noted which versions the cloud has of them.
    const auto manifest = CloudStorage::LoadLocalManifest(accountId, appId);
    std::unordered_map<std::string, std::string> outdated;
    for (const auto* names : {&batch.uploads, &batch.failed}) {
        for (const auto& name : *names) {
            const auto there = manifest.find(name);
            if (there != manifest.end()) outdated[name] = HexOfBytes(there->second.sha);
        }
    }
    NoteLostFiles(accountId, appId, outdated);
    PendingOpsJournal::KeepUploadEntry(accountId, appId);   // see NoteCutOffUpload
    // Steam now has a CN that the cloud never had. This is the last one they shared.
    if (LocalStorage::GetChangeNumber(accountId, appId) < batch.baseCN)
        LocalStorage::SetChangeNumber(accountId, appId, batch.baseCN);
}

// Steam has handed over files that no list tells of: it couldn't be written, because the disk
// was full for example, or Steam was killed right then. Steam can count them as synced. Only
// the journal says which files it was about, and the cached copies what they were. They become
// a waiting commit after all. cloud: the files there, if that is known.
// batchStarts: called for the next batch, which carries them. False when that can't be done now:
// the cloud's older files must not be offered then.
static bool NoteCutOffUpload(uint32_t accountId, uint32_t appId,
                             const CloudStorage::Manifest* cloud, bool batchStarts) {
    if (!CloudStorage::IsCloudActive() && !CloudStorage::IsSignedOut()) return true;   // no cloud set up
    const auto upload = PendingOpsJournal::InterruptedUpload(accountId, appId);
    if (!upload || upload->cn == 0) return true;
    PublishJob older;
    {
        std::lock_guard<std::mutex> starting(g_batchStartingMutex);
        if ((!batchStarts && g_batchStarting.count(MakeAppAccountKey(accountId, appId))) ||
            BatchTracker_ActiveId(accountId, appId) != 0 ||
            CloudStorage::IsPublishPending(accountId, appId)) return true;        // still going on
        if (LoadPublishNote(accountId, appId, older) && older.publishCN >= upload->cn) return true;
    }
    CloudStorage::Manifest manifest, then;
    const FileRead published = CloudStorage::LoadManifestSnapshot(accountId, appId, upload->cn, then);
    if (published == FileRead::Unreadable) return false;
    if (CloudStorage::ReadLocalManifest(accountId, appId, manifest) == FileRead::Unreadable) return false;
    PublishJob job;
    job.accountId = accountId;
    job.appId = appId;
    job.publishCN = upload->cn;
    job.baseCN = upload->baseCn;
    // Steam only has its number when it handed over everything.
    job.partial = SteamCN(MakeAppAccountKey(accountId, appId)) != upload->cn;
    const std::unordered_set<std::string> announced(upload->uploads.begin(), upload->uploads.end());
    bool complete = false;
    const auto copies = LocalStorage::GetFileList(accountId, appId, &complete);
    if (!complete) return false;
    if (published == FileRead::Ok) {
        // It may have been published, and only its end couldn't be noted. 2.7.1 can have left
        // such a file of another commit.
        bool holds = announced.empty();
        for (const auto& copy : copies) {
            const auto there = announced.count(copy.filename) ? then.find(copy.filename) : then.end();
            if (there == then.end()) continue;     // over quota
            holds = there->second.sha == copy.sha;
            if (!holds) break;
        }
        for (const auto& name : upload->deletes) holds &= then.count(name) == 0;
        if (holds) {
            PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, upload->cn);
            return true;
        }
    }
    for (const auto& copy : copies) {
        const std::string& name = copy.filename;
        // Other copies can be of saves that were deleted on another device since.
        if (IsReservedBlobFilename(name) || !announced.count(name)) continue;
        const auto known = manifest.find(name);
        // Known to have been in the cloud still when the upload started. (Before that, another
        // version can have replaced it.)
        if (known != manifest.end() && known->second.sha == copy.sha && known->second.cloudCn != 0 &&
            known->second.cloudCn != CloudStorage::ManifestEntry::kNotRecorded &&
            known->second.cloudCn >= upload->baseCn) continue;
        const auto waits = older.uploadMeta->find(name);
        if (waits != older.uploadMeta->end() && waits->second.sha == copy.sha) continue;
        if (cloud) {
            const auto there = cloud->find(name);
            if (there != cloud->end() && there->second.sha == copy.sha) continue;
        }
        job.uploads->push_back(name);
        job.unsent.insert(name);
        auto& meta = (*job.uploadMeta)[name];
        meta.sha = copy.sha;
        meta.size = copy.rawSize;
        meta.timestamp = copy.timestamp;
    }
    for (const auto& name : upload->deletes)
        if (!cloud || cloud->count(name) || older.uploadMeta->count(name)) job.deletes->push_back(name);
    if (!job.uploads->empty() || !job.deletes->empty()) {
        LOG("[NS] app=%u: an upload (CN %llu, made on CN %llu) ended without a list; its %zu "
            "upload(s), %zu delete(s) are waiting now%s", appId, (unsigned long long)job.publishCN,
            (unsigned long long)job.baseCN, job.uploads->size(), job.deletes->size(),
            job.partial ? ", for the next batch" : "");
        if (!SaveWaitingCommit(job)) return false;
        CommitBatchLocally(accountId, appId, job.publishCN, *job.uploads, *job.deletes, *job.uploadMeta);
    }
    PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, upload->cn);
    return true;
}

// Steam reported the batch as failed, but it may already count the files it handed
// over as synced and not send them again. A complete set is published after all; a
// partial one waits for the next batch, because alone it could be half a save.
static void KeepFailedBatch(uint32_t accountId, uint32_t appId, const UploadBatchState& batch) {
    if (batch.uploads.empty() && batch.deletes.empty()) {
        if (!batch.failed.empty()) NoteLostUploads(accountId, appId, batch);
        // Nothing was handed over: Steam still has it all to send, and the cached copies are older.
        else PendingOpsJournal::RecordUploadBatchEnd(accountId, appId, batch.assignedCN);
        return;
    }
    PersistDirtyFileTokens(accountId, appId);
    PublishJob job = JobForBatch(accountId, appId, batch);
    job.unsent.insert(batch.uploads.begin(), batch.uploads.end());
    job.partial = (int)batch.uploads.size() != batch.declaredUploads ||
                  (int)batch.deletes.size() != batch.declaredDeletes;
    if (!SaveWaitingCommit(job)) {
        NoteLostUploads(accountId, appId, batch);
        return;
    }
    CommitBatchLocally(accountId, appId, batch.assignedCN, {batch.uploads.begin(), batch.uploads.end()},
                       {batch.deletes.begin(), batch.deletes.end()}, batch.uploadMeta);
    LOG("[NS] CompleteBatch app=%u: keeping the %zu upload(s), %zu delete(s) Steam did hand over%s",
        appId, batch.uploads.size(), batch.deletes.size(),
        job.partial ? " for the next batch" : "; they are all of them, so publishing them");
    if (!job.partial && CloudStorage::IsCloudActive()) StartPublish(std::move(job));
}

// CompleteAppUploadBatchBlocking
RpcResult HandleCompleteBatch(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    auto completeInfo = CloudRpcUtils::ParseCompleteBatchRequest(reqBody);

    // Times each step ([T+Nms] in the log) -- runs on Steam's BMainLoop thread, so a
    // total near the 15s watchdog pinpoints what stalled.
    auto t0 = std::chrono::steady_clock::now();
    auto elapsedMs = [t0]() -> long long {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    };

    // Increment CN once per batch; cloud publish detached.
    // Every exit below that leaves the files off the cloud answers with a failure.
    // Don't count on Steam to upload them again, though: it marks each file synced
    // when it hands it over and ignores this call's result (seen in the code of
    // Steam 1794424036 and 1797451042). A batch the cloud didn't take is kept on
    // this device and finished in the background.
    uint32_t accountId = 0;
    if (!RequireAccountId("CompleteAppUploadBatchBlocking", appId, accountId)) {
        return RpcResult(PB::Writer(), kEResultFail);
    }

    UploadBatchState batch = BatchTracker_Get(accountId, appId, completeInfo.batchId);
    if (batch.batchId == 0) {
        LOG("[NS] CompleteBatch app=%u requested batch %llu but no active batch exists",
            appId, (unsigned long long)completeInfo.batchId);
        PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);
        ClearBatchCanonicalTokens(accountId, appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }
    if (completeInfo.hasResult && completeInfo.result != 1) {
        LOG("[NS] CompleteBatch app=%u batch=%llu FAILED: Steam reported result=%u (expected 1=OK)",
            appId, (unsigned long long)batch.batchId, completeInfo.result);
        LOG("[NS] CompleteBatch DIAG app=%u: declared %d upload(s) + %d delete(s) at BeginBatch; "
            "CR completed %zu upload(s) + %zu delete(s)",
            appId, batch.declaredUploads, batch.declaredDeletes,
            batch.uploads.size(), batch.deletes.size());
        if (!batch.uploads.empty()) {
            for (const auto& f : batch.uploads)
                LOG("[NS] CompleteBatch DIAG   upload completed: %s (%llu bytes)",
                    f.c_str(), batch.uploadMeta.count(f) ? (unsigned long long)batch.uploadMeta.at(f).size : 0ULL);
        }
        if (!batch.deletes.empty()) {
            for (const auto& f : batch.deletes)
                LOG("[NS] CompleteBatch DIAG   delete completed: %s", f.c_str());
        }
        LOG("[NS] CompleteBatch DIAG app=%u: raw CompleteBatch protobuf fields:", appId);
        for (const auto& field : reqBody)
            LOG("[NS] CompleteBatch DIAG   field=%u wireType=%u varint=%llu dataLen=%u",
                field.fieldNum, field.wireType, (unsigned long long)field.varintVal, field.dataLen);
        if ((int)batch.uploads.size() == batch.declaredUploads &&
            (int)batch.deletes.size() == batch.declaredDeletes) {
            LOG("[NS] CompleteBatch DIAG app=%u: *** ALL OPS COMPLETED ON CR SIDE but Steam says failure - "
                "possible: Steam HTTP timeout despite CR receiving data, or proto field mismatch ***", appId);
        }
        PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);
        KeepFailedBatch(accountId, appId, batch);
        BatchTracker_Clear(accountId, appId, batch.batchId);
        ClearBatchCanonicalTokens(accountId, appId);
        ClearFileTokensDirty(accountId, appId);
        return PB::Writer();
    }

    PersistDirtyFileTokens(accountId, appId);
    // Heap-allocate uploads/deletes: the promote thread runs concurrently while
    // PumpUntil yields the coroutine. A yield can invalidate the coroutine stack,
    // so any data the promote thread touches must live on the heap.
    auto uploads = std::make_shared<std::vector<std::string>>(
        batch.uploads.begin(), batch.uploads.end());
    auto deletes = std::make_shared<std::vector<std::string>>(
        batch.deletes.begin(), batch.deletes.end());

    // Native runs upload+complete as a yielding job; doing it synchronously here
    // blocked BMainLoop past the 15s watchdog on large saves. Detach it instead.
    uint64_t newCN = batch.assignedCN;

    // Defer slow cloud publish to background; local CN is advanced synchronously.
    // Session release waits on the publish barrier.
    uint64_t workerBatchId = batch.batchId;

    // Synchronous on Steam's thread: promote + local CN advance.

    // Inflight-sync scope: drains before provider teardown (UAF guard).
    CloudStorage::InflightSyncScope guard;
    if (!guard.entered) {
        LOG("[NS] CompleteBatch app=%u: inflight-sync scope refused entry (shutting down?)", appId);
        PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);
        BatchTracker_Clear(accountId, appId, batch.batchId);
        ClearBatchCanonicalTokens(accountId, appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }

    // Promote on background thread, PumpUntil it finishes (mirrors native YldUploadFiles).
    auto tPromote = std::chrono::steady_clock::now();
    // Heap-allocate sync state: if Steam's job watchdog destroys the coroutine
    // during a yield, anything on the fiber stack becomes UAF.
    auto promoteDone = std::make_shared<std::atomic<bool>>(false);
    auto promoteOk = std::make_shared<bool>(false);
    std::thread promoteThread(
        [accountId, appId, workerBatchId, uploads, deletes,
         promoteOk, promoteDone]() {
            CloudProviderPriority::CriticalScope saves;   // uploading a save goes before everything
            *promoteOk = CloudStorage::PromoteStagedBatchForCommit(
                accountId, appId, workerBatchId, *uploads, *deletes);
            promoteDone->store(true, std::memory_order_release);
        });
    // Cooperative wait: pumps BMainLoop via the guarded job-coroutine yield until the
    // promote thread signals completion. Degrades to a plain spin off Steam.
    CoopYield::PumpUntil([promoteDone]() {
        return promoteDone->load(std::memory_order_acquire);
    });
    promoteThread.join();
    auto promoteMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tPromote).count();
    LOG("[NS] CompleteBatch app=%u: promote done in %lldms (ok=%d)",
        appId, (long long)promoteMs, *promoteOk ? 1 : 0);
    // Steam made this on the full list it needed, so it has taken that. From now on it has this CN.
    UpdateOutdatedCopies(accountId, appId, [&](OutdatedCopies& o) {
        if (!o.fullListDue || o.fullListCn == 0 || o.fullListCn != batch.baseCN) return false;
        o.fullListCn = newCN;
        o.hadThatCn = false;
        return true;
    });
    PublishJob job = JobForBatch(accountId, appId, batch);
    if (!*promoteOk) job.unsent.insert(uploads->begin(), uploads->end());
    // On disk before the local CN moves: a commit without its list would be forgotten,
    // and Steam offered the cloud's older files.
    const bool saved = SaveWaitingCommit(job);
    if (!saved) NoteLostUploads(accountId, appId, batch);
    if (!*promoteOk && !saved) {
        LOG("[NS] CompleteBatch app=%u: staged promotion failed and the files can't be sent "
            "later either; leaving CN unchanged", appId);
        PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);
        BatchTracker_Clear(accountId, appId, batch.batchId);
        ClearBatchCanonicalTokens(accountId, appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }

    // Advance the local CN/manifest: the blobs are durable, or are sent from the cache
    // until they are. Steam has the files at this CN either way. An older commit whose list
    // couldn't be replaced stays the one that is waiting, until this one is in the cloud.
    if (saved || !HasPendingPublishFor(accountId, appId, LocalStorage::GetChangeNumber(accountId, appId)))
        CommitBatchLocally(accountId, appId, newCN, *uploads, *deletes, batch.uploadMeta);

    // Deferred to background thread: cloud state publish. RunPublish holds the logic
    // shared with the catch-up publish (MaybeStartCatchUpPublish).
    if (CloudStorage::IsCloudActive()) StartPublish(std::move(job));
    else PendingOpsJournal::RecordUploadBatchInterrupted(accountId, appId);

    BatchTracker_Clear(accountId, appId, batch.batchId);
    ClearBatchCanonicalTokens(accountId, appId);
    if (!*promoteOk) {
        LOG("[NS] CompleteBatch app=%u CN=%llu: the cloud didn't take the files; kept on this "
            "device and sent from here once it does (returned to Steam in %lldms)",
            appId, (unsigned long long)newCN, elapsedMs());
        return RpcResult(PB::Writer(), kEResultFail);
    }
    LOG("[NS] CompleteBatch app=%u CN=%llu returned to Steam in %lldms "
        "(publish deferred, barrier at session release)",
        appId, (unsigned long long)newCN, elapsedMs());

    PB::Writer body;
    return body;
}

// ClientFileDownload
// Tell Steam to GET the file from our local HTTP server.
RpcResult HandleFileDownload(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    std::string filename;
    for (auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::LengthDelimited)
            filename.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
    }

    uint32_t accountId = 0;
    if (!RequireAccountId("ClientFileDownload", appId, accountId)) {
        return PB::Writer();
    }
    uint16_t port = HttpServer::GetPort();
    std::string urlHost = "127.0.0.1:" + std::to_string(port);
    std::string cleanName = StripRootToken(filename);
    if (cleanName.empty()) {
        LOG("[NS-DL] FileDownload app=%u REJECTED: empty filename after token strip", appId);
        return PB::Writer();
    }
    ForgetToldFile(MakeAppAccountKey(accountId, appId), cleanName);
    std::string urlPath = "/download/" + std::to_string(accountId) + "/" + std::to_string(appId)
        + "/" + HttpUtil::UrlEncode(cleanName, true);

    uint64_t fileSize = 0;    uint64_t timestamp = 0;
    std::vector<uint8_t> sha;

    // A version still waiting to reach the cloud is newer than the one there, and it is
    // the one the changelist lists (ApplyWaitingCommit).
    if (!IsPendingPublishKnown(accountId, appId) ||
        !LocalStorage::IsChangeNumberKnown(accountId, appId)) {
        LOG("[NS-DL] FileDownload app=%u: can't tell now whether a newer version is waiting", appId);
        return RpcResult(PB::Writer(), kEResultFail);
    }
    PublishJob waiting;
    if (LoadPendingPublish(accountId, appId, waiting) &&
        waiting.publishCN == LocalStorage::GetChangeNumber(accountId, appId)) {
        const auto meta = waiting.uploadMeta->find(cleanName);
        if (meta != waiting.uploadMeta->end()) {
            fileSize = meta->second.size;
            timestamp = meta->second.timestamp;
            sha = meta->second.sha;
        }
    }

    // Use the SHA from cloud state -- the record the changelist served Steam. The
    // local manifest cache is stale on a device that hasn't downloaded the newer
    // version, so serving its SHA would point at a blob that no longer exists.
    if (sha.empty()) {
        auto cloud = CloudStorage::FetchCloudStateForServe(accountId, appId,
                                                           CloudStorage::kDownloadStateMaxAgeMs);
        if (cloud.status == CloudStorage::StateFetchStatus::Ok) {
            auto cit = cloud.state.files.find(cleanName);
            if (cit != cloud.state.files.end() && !cit->second.sha.empty()) {
                fileSize = cit->second.size;
                timestamp = cit->second.timestamp;
                sha = cit->second.sha;
            }
        }
    }

    // Fallbacks only when cloud state is unavailable (offline / not-yet-published
    // local upload). The stored local copy first: it is what the changelist
    // offered Steam when the cloud fetch was inconclusive (LocalStorage file
    // list), so the answer matches it. The local manifest can be older than that
    // copy (a download wrote newer bytes without advancing the manifest).
    if (sha.empty()) {
        auto entry = LocalStorage::GetFileEntry(accountId, appId, cleanName);
        if (entry) {
            fileSize = entry->rawSize;
            timestamp = entry->timestamp;
            sha = entry->sha;
        }
    }
    if (sha.empty()) {
        auto manifest = CloudStorage::LoadLocalManifest(accountId, appId);
        auto it = manifest.find(cleanName);
        if (it != manifest.end()) {
            fileSize = it->second.size;
            timestamp = it->second.timestamp;
            sha = it->second.sha;
        }
    }
    // The download must serve exactly this version (see RememberPromisedSha).
    CloudStorage::RememberPromisedSha(accountId, appId, cleanName, sha);
    // Last resort: blob size on disk (no SHA available).
    if (sha.empty())
        fileSize = HttpServer::GetBlobSize(accountId, appId, cleanName);

    LOG("[NS-DL] FileDownload app=%u file=%s (clean=%s) size=%llu -> %s%s",
        appId, filename.c_str(), cleanName.c_str(), fileSize, urlHost.c_str(), urlPath.c_str());

    uint32_t clampedSize = ClampFileSizeToUint32(fileSize,
                                                 "FileDownload_Response.file_size",
                                                 appId, filename);
    PB::Writer body;
    body.WriteVarint(1, appId);                      // appid
    body.WriteVarint(2, clampedSize);                // file_size (compressed = same)
    body.WriteVarint(3, clampedSize);                // raw_file_size
    if (!sha.empty())
        body.WriteBytes(4, sha.data(), sha.size());  // sha_file
    body.WriteVarint(5, timestamp);                  // time_stamp
    body.WriteVarint(6, 0);                          // is_explicit_delete = false
    body.WriteString(7, urlHost);                    // url_host
    body.WriteString(8, urlPath);                    // url_path
    body.WriteVarint(9, 0);                          // use_https = false
    // no request_headers (field 10)
    body.WriteVarint(11, 0);                         // encrypted = false

    return body;
}

// ClientDeleteFile
RpcResult HandleDeleteFile(uint32_t appId, const std::vector<PB::Field>& reqBody) {
    std::string filename;
    for (auto& f : reqBody) {
        if (f.fieldNum == 2 && f.wireType == PB::LengthDelimited)
            filename.assign(reinterpret_cast<const char*>(f.data), f.dataLen);
    }

    std::string cleanName = StripRootToken(filename);
    LOG("[NS] DeleteFile app=%u file=%s (clean=%s)", appId, filename.c_str(), cleanName.c_str());

    if (cleanName.empty()) {
        LOG("[NS] DeleteFile app=%u REJECTED: empty filename", appId);
        return PB::Writer();
    }

    if (IsReservedBlobFilename(cleanName)) {
        LOG("[NS] DeleteFile app=%u ignored for reserved /blobs/ name %s", appId, cleanName.c_str());
        return PB::Writer();
    }

    uint32_t accountId = 0;
    if (!RequireAccountId("ClientDeleteFile", appId, accountId)) {
        return PB::Writer();
    }

    HttpServer::DeleteBlob(accountId, appId, cleanName);
    uint64_t batchId = BatchTracker_ActiveId(accountId, appId);
    bool deleted = batchId == 0
        ? CloudStorage::DeleteBlob(accountId, appId, cleanName)
        : CloudStorage::DeleteBlobStaged(accountId, appId, cleanName);

    if (RemoveFileToken(accountId, appId, cleanName)) {
        MarkFileTokensDirty(accountId, appId);
    }
    if (deleted) BatchTracker_RecordDelete(accountId, appId, cleanName);
    
    // Staged batches publish a full manifest at CompleteBatch, so only live
    // deletes update committed manifest state immediately.
    if (batchId == 0) {
        CloudStorage::RemoveManifestEntry(accountId, appId, cleanName);
    }

    PB::Writer body; // empty response
    return body;
}

} // namespace CloudIntercept
