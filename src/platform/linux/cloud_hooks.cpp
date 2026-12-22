#include "cloud_hooks.h"
#include "cloud_intercept.h"
#include "stats_hooks.h"
#include "gamesplayed_hook.h"
#include "live_playtime.h"

#include "stats_store.h"
#include "stats_handlers.h"
#include "metadata_sync.h"
#include "rpc_handlers.h"
#include "app_state.h"
#include "local_storage.h"
#include "pending_ops_journal.h"
#include "save_snapshots.h"
#include "cloud_storage.h"
#include "cloud_provider.h"
#include "cloud_provider_base.h" // g_uploadInFlightCapBytes
#include "http_server.h"
#include "protobuf.h"
#include "json.h"
#include "log.h"
#include "xdg.h"
#include "linux64_profile.h"

#include <cstring>
#include <climits>
#include <fstream>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <unistd.h>
#include <chrono>
#include <condition_variable>

// Verified SysV AMD64 transport signatures for the Linux64 profiles.
using BYieldingSend_t     = int(*)(void* pThis, const char* method, void* req, void* resp, int* flags);
using NotificationDirect_t = int(*)(void* pThis, const char* method, void* body, int* flags);
using SyncSend2_t         = int(*)(void* pThis, const char* method, void* buf, unsigned int bufLen, void* resp, int* flags);

static std::atomic<BYieldingSend_t>      g_origBYieldingSend{nullptr};
static std::atomic<NotificationDirect_t> g_origNotificationDirect{nullptr};
static std::atomic<SyncSend2_t>          g_origSyncSend2{nullptr};

static std::atomic<bool> g_initialized{false};
static std::atomic<bool> g_enabled{false};
static std::atomic<bool> g_shuttingDown{false};
static std::atomic<int>  g_hookRefCount{0};
static std::atomic<bool> g_statsSyncEnabled{true}; // set false by config before any stats init
static std::atomic<bool> g_seedRequested{false};

static uint32_t PrepareSendAccount(void* cmInterface);
static uint32_t PrepareTransportAccount(void* transport);
static std::mutex& AccountMutex() {
    static auto* mutex = new std::mutex;
    return *mutex;
}

// Tracked (not detached) playtime poller; joined at shutdown to avoid UAF on torn-down statics.
static std::thread g_cloudPollerThread;
static std::mutex g_pollerExitMtx;
static std::condition_variable g_pollerExitCv;
static std::atomic<bool> g_pollerExited{false};

// SeedApps does per-app cloud I/O; run it off the init thread so a fresh install's
// hundreds of legacy-migration pulls don't block Steam's userdata load. Tracked +
// joined like the poller so a wedged curl can't run freed statics at shutdown.
static std::thread g_seedThread;
static std::mutex g_seedExitMtx;
static std::condition_variable g_seedExitCv;
static std::atomic<bool> g_seedExited{false};

struct HookGuard {
    HookGuard() { g_hookRefCount.fetch_add(1, std::memory_order_acquire); }
    ~HookGuard() { g_hookRefCount.fetch_sub(1, std::memory_order_release); }
};

extern "C" void CR_SetCrashContext(const char* hook, const char* method, uint32_t appId);
extern "C" void CR_ClearCrashContext();

class CrashContextScope {
public:
    CrashContextScope(const char* hook, const char* method, uint32_t appId) {
        CR_SetCrashContext(hook, method, appId);
    }

    ~CrashContextScope() {
        CR_ClearCrashContext();
    }
};

// CProtoBufMsg vtable layout on Linux64 (google::protobuf::MessageLite):
//   slot[5]  (+40): Clear()
//   slot[9]  (+72): ByteSizeLong() -> size_t
//   slot[10] (+80): GetCachedSize() -> int
//
// Standalone functions validated against the exact Linux64 build profile:
//   SerializeToArray(msg, buffer) -> uint8_t* (end pointer)
//   ParseFromArray(msg, data, len) -> bool (adapted to int for StatsHooks)

using SerializeToArray_t = void*(*)(void* msg, void* buffer);
using ParseFromArray_t   = int(*)(void* msg, const void* data, int len);

static SerializeToArray_t g_serializeToArray = nullptr;
static ParseFromArray_t   g_parseFromArray   = nullptr;
using NativeParseFromArray_t = bool(*)(void*, const void*, int);
static NativeParseFromArray_t g_nativeParseFromArray = nullptr;
static int ParseFromArray64(void* message, const void* bytes, int length) {
    return g_nativeParseFromArray && g_nativeParseFromArray(message, bytes, length) ? 1 : 0;
}

bool CloudHooks::ResolveProtobufHelpers(void* steamclientBase, size_t steamclientSize) {
    if (!Linux64::ValidateBuild(reinterpret_cast<uintptr_t>(steamclientBase), steamclientSize)) return false;
    static const unsigned char serializePrefix[] = {0x48,0x83,0xec,0x18,0x48,0x8b,0x07};
    static const unsigned char parsePrefix[] = {0x41,0x55,0x41,0x54,0x55,0x48,0x63,0xea,0x48,0x85,0xed};
    const auto* profile = Linux64::Active();
    if (!profile || !Linux64::Match(profile->protobufSerialize, serializePrefix, sizeof(serializePrefix)) ||
        !Linux64::Match(profile->protobufParse, parsePrefix, sizeof(parsePrefix))) return false;
    g_serializeToArray = reinterpret_cast<SerializeToArray_t>(Linux64::Resolve(profile->protobufSerialize));
    g_nativeParseFromArray = reinterpret_cast<NativeParseFromArray_t>(Linux64::Resolve(profile->protobufParse));
    g_parseFromArray = &ParseFromArray64;
    LOG("[Hook] Validated Linux64 protobuf serializer/parser and size_t ByteSizeLong ABI");
    return g_serializeToArray && g_nativeParseFromArray;

}

static std::vector<uint8_t> SerializeMessage(void* msg) {
    if (!msg || !g_serializeToArray) return {};

    // Slot 9 returns size_t; slot 10 is the cached int size. Verified in
    // Steam's own serialization caller (docs/linux64-bindings.md).
    void** vtable = nullptr;
    void* byteSize = nullptr;
    if (!Linux64::Read(msg, &vtable, sizeof(vtable)) || !vtable ||
        !Linux64::Read(vtable + 9, &byteSize, sizeof(byteSize)) || !byteSize) return {};
    const auto address = reinterpret_cast<uintptr_t>(byteSize);
    if (address < Linux64::Base() || !Linux64::Resolve(address - Linux64::Base())) return {};
    using ByteSizeFn = size_t(*)(void*);
    size_t size = reinterpret_cast<ByteSizeFn>(byteSize)(msg);
    if (size == 0 || size > 64 * 1024 * 1024) return {};

    std::vector<uint8_t> buf(size);
    if (g_serializeToArray(msg, buf.data()) != buf.data() + buf.size()) return {};
    return buf;
}

static bool ParseIntoMessage(void* msg, const uint8_t* data, size_t len) {
    if (!msg || !g_parseFromArray || !data || len == 0) return false;
    if (len > (size_t)INT_MAX) return false;
    void** vtable = nullptr;
    void* clear = nullptr;
    if (!Linux64::Read(msg, &vtable, sizeof(vtable)) || !vtable ||
        !Linux64::Read(vtable + 5, &clear, sizeof(clear)) || !clear) return false;
    const auto address = reinterpret_cast<uintptr_t>(clear);
    if (address < Linux64::Base() || !Linux64::Resolve(address - Linux64::Base())) return false;
    return g_parseFromArray(msg, data, (int)len) != 0;
}

// Serialize a protobuf body object into a thread-local buffer for the
// GamesPlayed observer (runs on Steam's network thread).
static const uint8_t* SerializeBodyTL(void* bodyObj, size_t* outLen) {
    static thread_local std::vector<uint8_t> tlBuf;
    tlBuf = SerializeMessage(bodyObj);
    if (outLen) *outLen = tlBuf.size();
    return tlBuf.empty() ? nullptr : tlBuf.data();
}

bool CloudHooks::InstallGamesPlayedObserver(uintptr_t steamclientBase, size_t steamclientSize) {
    if (!g_serializeToArray) {
        LOG("[GamesPlayed] serializer not resolved -- playtime tracking disabled");
        return false;
    }

    // Always install -- runs before config sets the toggles; per-message paths
    // already check the live toggle (matches Windows).
    GamesPlayedHook::SetSerializer(&SerializeBodyTL);
    GamesPlayedHook::SetAccountContext(&PrepareSendAccount);
    if (!LivePlaytime::Resolve(steamclientBase, steamclientSize, g_parseFromArray) ||
        !LivePlaytime::InstallUserCapture()) return false;
    if (!GamesPlayedHook::Install(steamclientBase, steamclientSize)) {
        LivePlaytime::RemoveUserCapture();
        return false;
    }
    return true;
}

static std::optional<CloudIntercept::RpcResult> DispatchCloudRpc(
    const char* method, uint32_t appId, const std::vector<PB::Field>& reqBody, uint32_t accountId) {
    using namespace CloudIntercept;
    if (!accountId) return std::nullopt;
    // Linux installs no CoopYield scheduler hook. This scope contains only our
    // handlers, never an original Steam call that can suspend a Steam fiber.
    AccountScope accountScope(accountId);
    // Steam's thread waits for the answer: bound the cloud work it waits on.
    if (CloudProviderBudget::Active())   // another RPC's budget is still open on this thread
        LOG("[Hook] %s app=%u starts inside another Steam-wait budget (%lld ms left)",
            method, appId, CloudProviderBudget::RemainingMs());
    CloudProviderBudget::Scope steamWaits(CloudProviderBudget::kSteamWait);
    if (strcmp(method, RPC_GET_CHANGELIST) == 0)    return HandleGetChangelist(appId, reqBody);
    if (strcmp(method, RPC_LAUNCH_INTENT) == 0)     return HandleLaunchIntent(appId, reqBody);
    if (strcmp(method, RPC_SUSPEND_SESSION) == 0)   return HandleSuspendSession(appId, reqBody);
    if (strcmp(method, RPC_RESUME_SESSION) == 0)    return HandleResumeSession(appId, reqBody);
    if (strcmp(method, RPC_QUOTA_USAGE) == 0)       return HandleQuotaUsage(appId, reqBody);
    if (strcmp(method, RPC_BEGIN_BATCH) == 0)       return HandleBeginBatch(appId, reqBody);
    if (strcmp(method, RPC_BEGIN_UPLOAD) == 0)      return HandleBeginFileUpload(appId, reqBody);
    if (strcmp(method, RPC_COMMIT_UPLOAD) == 0)     return HandleCommitFileUpload(appId, reqBody);
    if (strcmp(method, RPC_COMPLETE_BATCH) == 0)    return HandleCompleteBatch(appId, reqBody);
    if (strcmp(method, RPC_FILE_DOWNLOAD) == 0)     return HandleFileDownload(appId, reqBody);
    if (strcmp(method, RPC_DELETE_FILE) == 0)       return HandleDeleteFile(appId, reqBody);
    return std::nullopt;
}

static std::atomic<bool> g_initFailed{false};

static void EnsureInitialized() {
    if (g_initialized.load(std::memory_order_acquire)) return;
    if (g_initFailed.load(std::memory_order_acquire)) return;

    static std::once_flag s_initFlag;
    std::call_once(s_initFlag, []() {
        // Initialize the intercept layer (parses SLSsteam config, loginusers.vdf)
        CloudIntercept::InitLinux();

        std::string cloudRedirectRoot = XdgConfigHome() + "/CloudRedirect/";
        std::string storageRoot = cloudRedirectRoot + "storage";

        // Initialize CloudStorage with cloud provider from config.json
        std::unique_ptr<ICloudProvider> provider;
        int snapshotKeep = -1;   // save snapshots per game; -1 = default
        std::string configPath = cloudRedirectRoot + "config.json";
        std::ifstream configFile(configPath);
        if (configFile) {
            std::string configStr((std::istreambuf_iterator<char>(configFile)), {});
            configFile.close();
            auto cfg = Json::Parse(configStr);
            std::string providerName = cfg["provider"].str();

            // Master kill-switch: stats_sync_enabled=false disables achievements
            // and playtime in one go. Individual toggles below can further refine
            // when the master is on (default). schema_fetch is retired (always off).
            if (cfg["stats_sync_enabled"].type == Json::Type::Bool &&
                !cfg["stats_sync_enabled"].boolean()) {
                MetadataSync::syncAchievements = false;
                MetadataSync::syncPlaytime = false;
            } else {
                // Native stats/playtime sync gates. Absent -> keep default.
                if (cfg["sync_achievements"].type == Json::Type::Bool)
                    MetadataSync::syncAchievements = cfg["sync_achievements"].boolean();
                if (cfg["sync_playtime"].type == Json::Type::Bool)
                    MetadataSync::syncPlaytime = cfg["sync_playtime"].boolean();
            }

            // Concurrency cap, not a speed knob (see g_uploadInFlightCapBytes).
            // Clamp 24..64 MB; out-of-range/absent keeps the 24 MB default.
            if (cfg["upload_inflight_mb"].type == Json::Type::Number) {
                int mb = static_cast<int>(cfg["upload_inflight_mb"].integer());
                if (mb >= 24 && mb <= 64)
                    g_uploadInFlightCapBytes.store((uint64_t)mb << 20,
                        std::memory_order_relaxed);
            }
            // Automatic save snapshots kept per game (0 = off). Clamped by Init.
            if (cfg["snapshot_keep"].type == Json::Type::Number)
                snapshotKeep = static_cast<int>(cfg["snapshot_keep"].integer());
            // Cache whether ANY stats feature is on -- hot path checks this.
            g_statsSyncEnabled.store(
                MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
                MetadataSync::syncPlaytime.load(std::memory_order_relaxed),
                std::memory_order_release);

            LOG("[Stats] Sync gates: achievements=%d, playtime=%d",
                MetadataSync::syncAchievements.load() ? 1 : 0,
                MetadataSync::syncPlaytime.load() ? 1 : 0);

            if (!providerName.empty() && providerName != "local") {
                provider = CreateCloudProvider(providerName);
                if (provider) {
                    std::string initPath;
                    if (providerName == "folder") {
                        initPath = cfg["sync_path"].str();
                        LOG("[Linux] Cloud provider 'folder': destination %s",
                            initPath.empty() ? "(unset)" : initPath.c_str());
                    } else {
                        initPath = ResolveProviderTokenPath(
                            cloudRedirectRoot, configStr, providerName);
                        LOG("[Linux] Cloud provider '%s': resolving credentials at %s",
                            providerName.c_str(), initPath.c_str());
                    }

                    if (!initPath.empty() && provider->Init(initPath)) {
                        LOG("[Linux] Cloud provider '%s' initialized (path: %s)",
                            provider->Name(), initPath.c_str());
                        if (!provider->IsAuthenticated()) {
                            LOG("[Linux] WARNING: %s configured but not authenticated -- local-only until signed in",
                                provider->Name());
                            provider.reset();
                        }
                    } else {
                        LOG("[Linux] WARNING: Cloud provider '%s' init FAILED (path: '%s') -- "
                            "falling back to local-only. Check the path exists and is readable.",
                            providerName.c_str(), initPath.c_str());
                        provider.reset();
                    }
                } else {
                    LOG("[Linux] WARNING: Unknown cloud provider '%s', falling back to local-only",
                        providerName.c_str());
                }
                CloudStorage::SetSignedOut(!provider);
            }
        } else {
            LOG("[Linux] No config.json at %s -- local-only mode", configPath.c_str());
        }

        CloudStorage::Init(cloudRedirectRoot, std::move(provider));

        LocalStorage::Init(storageRoot);
        LocalMetadataStore::Init(storageRoot);
        PendingOpsJournal::Init(storageRoot);
        SaveSnapshots::Init(cloudRedirectRoot, snapshotKeep);
        LOG("[Linux] Save snapshots: keeping %d automatic snapshot(s) per game",
            SaveSnapshots::KeepAuto());
        HttpServer::Start(storageRoot, CloudIntercept::GetAccountId());

        // Publish a save whose publish was cut off as soon as a fetch sees the cloud behind.
        CloudIntercept::InstallCatchUpPublishOnFetch();

        // Stats/achievement/playtime subsystem; skipped entirely when disabled.
        if (g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        // Stats sync as one account-wide blob at <accountId>/0/stats.json (appId ->
        // stats JSON), not one blob per app (a Drive round-trip per app at startup).
        StatsStore::SetCloudProvider(
            // pullAll: one download of the account blob, split into per-app entries.
            [](uint32_t accountId, std::unordered_map<uint32_t, std::string>& out) -> bool {
                CloudProviderPriority::LowScope statsCanWait;   // never ahead of saves
                if (accountId == 0) return false;
                std::vector<uint8_t> data;
                auto fetch = CloudStorage::FetchCloudMetadataStatus(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", data);
                if (fetch == CloudStorage::MetadataFetch::Error)
                    return false; // transient failure -> keep the existing cloud cache
                if (fetch == CloudStorage::MetadataFetch::Missing || data.empty())
                    return true;  // no account blob yet -> empty (not a failure)
                Json::Value root = Json::Parse(
                    std::string(reinterpret_cast<const char*>(data.data()), data.size()));
                if (root.type != Json::Type::Object) return true;
                for (const auto& [appIdStr, appVal] : root.objVal) {
                    uint32_t appId = (uint32_t)strtoul(appIdStr.c_str(), nullptr, 10);
                    if (appId == 0) continue;
                    out[appId] = Json::Stringify(appVal);
                }
                return true;
            },
            // pushAll: RMW-merge our snapshot onto the live blob (don't clobber
            // another device) and upload once; skip if nothing changed.
            [](uint32_t accountId, const std::unordered_map<uint32_t, std::string>& all, const std::unordered_set<uint32_t>& resetApps) {
                CloudProviderPriority::LowScope statsCanWait;   // never ahead of saves
                // Detached worker: register with the in-flight drain so
                // CloudStorage::Shutdown waits for the provider read below before
                // tearing g_provider down (UAF guard).
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return;
                if (accountId == 0) return;

                Json::Value root = Json::Object();
                std::vector<uint8_t> cur;
                const auto fetch = CloudStorage::FetchCloudMetadataStatus(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", cur);
                if (fetch == CloudStorage::MetadataFetch::Error) {
                    // A failed read (rate limited, offline, shutting down) is not an
                    // empty blob: merging into {} and uploading would drop other
                    // devices' entries. Keep these changes for the next push.
                    LOG("[Stats] Account blob read failed; keeping changes for the next push");
                    StatsStore::RequeueAccountPush(accountId, resetApps);
                    return;
                }
                if (fetch == CloudStorage::MetadataFetch::Ok && !cur.empty()) {
                    Json::Value parsed = Json::Parse(
                        std::string(reinterpret_cast<const char*>(cur.data()), cur.size()));
                    if (parsed.type == Json::Type::Object) root = std::move(parsed);
                }

                bool changed = false;
                for (const auto& [appId, json] : all) {
                    if (appId == 0) continue;
                    std::string key = std::to_string(appId);
                    std::string mergedEntry;
                    if (resetApps.count(appId)) {
                        mergedEntry = json;
                    } else {
                        std::string baseEntry = root.has(key)
                            ? Json::Stringify(root.objVal[key]) : std::string();
                        mergedEntry = StatsStore::MergeAppStatsJson(baseEntry, json);
                    }
                    Json::Value appVal = Json::Parse(mergedEntry);
                    if (!root.has(key) || !Json::DeepEqual(root.objVal[key], appVal)) {
                        root.objVal[key] = std::move(appVal);
                        changed = true;
                    }
                }
                if (!changed) return;

                std::string merged = Json::Stringify(root);
                CloudStorage::UploadCloudMetadataTextAsync(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", merged);
            },
            // pullLegacy: read one app's old per-app blob for migration into the account blob.
            [](uint32_t accountId, uint32_t appId) -> std::string {
                CloudProviderPriority::LowScope statsCanWait;   // never ahead of saves
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return std::string();
                if (accountId == 0) return std::string();
                std::vector<uint8_t> data;
                if (CloudStorage::DownloadCloudMetadataWithLegacyFallback(
                        accountId, appId, "stats.json", nullptr, data) && !data.empty())
                    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
                return std::string();
            },
            // pullLegacyPlaytime: read one app's first-format Playtime/<appId>.bin from cloud.
            [](uint32_t accountId, uint32_t appId) -> std::string {
                CloudProviderPriority::LowScope statsCanWait;   // never ahead of saves
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return std::string();
                if (accountId == 0) return std::string();
                std::vector<uint8_t> data;
                if (CloudStorage::DownloadLegacyPlaytimeBlob(accountId, appId, data))
                    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
                return std::string();
            });
        // Track playtime/stats for namespace (lua) apps only -- real owned games
        // must never have their playtime recorded or synced.
        StatsHandlers::SetNamespacePredicate(
            [](uint32_t appId) { return CloudIntercept::IsNamespaceApp(appId); });
        StatsStore::SetNamespacePredicate(
            [](uint32_t appId) { return CloudIntercept::IsNamespaceApp(appId); });
        StatsStore::SetAccountIdProvider(
            []() -> uint32_t { return CloudIntercept::GetCurrentAccountId(); });
        StatsStore::Init(cloudRedirectRoot, CloudIntercept::GetSteamPath());
        StatsHandlers::Init();
        StatsHandlers::ResetForAccountSwitch(CloudIntercept::GetCurrentAccountId());
        // Seed managed apps on a background thread: SeedApps does a cloud read per
        // app, which on the init thread would block Steam's userdata load. The store
        // is g_mutex-serialized so a launch racing the seed is safe.
        if (MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
            MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) {
            g_seedThread = std::thread([] {
                if (!g_shuttingDown.load(std::memory_order_acquire))
                    StatsStore::SeedApps(CloudIntercept::GetNamespaceApps());
                {
                    std::lock_guard<std::mutex> lk(g_seedExitMtx);
                    g_seedExited.store(true, std::memory_order_release);
                }
                g_seedExitCv.notify_all();
            });
        }

        // Re-pull cloud every 60s for cross-device playtime. Tracked thread (joined at shutdown).
        g_cloudPollerThread = std::thread([] {
            for (;;) {
                for (int i = 0; i < 60 && !g_shuttingDown.load(std::memory_order_acquire) &&
                     !g_seedRequested.load(std::memory_order_acquire); ++i)
                    sleep(1);
                if (g_shuttingDown.load(std::memory_order_acquire)) break;
                if (g_seedRequested.exchange(false, std::memory_order_acq_rel)) {
                    StatsStore::SeedApps(CloudIntercept::GetNamespaceApps());
                    continue;
                }
                // Pure playtime feature: skip the cloud pull + live push when off.
                if (!MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) continue;
                const auto account = CloudIntercept::GetCurrentAccountId();
                auto changed = StatsStore::RefreshFromCloud(CloudIntercept::GetNamespaceApps());
                if (!changed.empty()) {
                    PB::Writer body = StatsHandlers::BuildLastPlayedNotificationBody(changed, account);
                    if (body.Size() > 0)
                        LivePlaytime::Queue(body.Data(), account);
                }
            }
            // LAST action: signal shutdown that a join is now instantaneous.
            {
                std::lock_guard<std::mutex> lk(g_pollerExitMtx);
                g_pollerExited.store(true, std::memory_order_release);
            }
            g_pollerExitCv.notify_all();
        });
        StatsHooks::SetProtobufHelpers(
            [](void* msg) { return SerializeMessage(msg); },
            [](void* msg, const uint8_t* data, size_t len) {
                return ParseIntoMessage(msg, data, len);
            });
        } else {
            LOG("[Stats] Stats sync disabled -- skipping StatsStore/StatsHandlers/poller init");
        }

        g_initialized.store(true, std::memory_order_release);
        
        LOG("[Linux] Storage initialized: root=%s, accountId=%u, namespaceApps=%zu",
            storageRoot.c_str(), CloudIntercept::GetAccountId(),
            CloudIntercept::GetNamespaceApps().size());

        // Manifest system fetches CN/manifest on-demand; no bulk startup sync.
        if (CloudStorage::IsCloudActive()) {
            LOG("[StartupSync] Cloud active; metadata will be fetched on-demand per app");
        }
    });
}

static uint32_t PrepareNativeUser(void* user) {
    if (!g_enabled.load(std::memory_order_acquire) || g_shuttingDown.load(std::memory_order_acquire)) return 0;
    const auto account = CloudIntercept::GetNativeAccountId(user);
    if (!account) return 0;
    std::lock_guard<std::mutex> lock(AccountMutex());
    if (g_shuttingDown.load(std::memory_order_acquire)) return 0;
    if (!g_initialized.load(std::memory_order_acquire)) {
        // Native identity wins over loginusers.vdf before workers start.
        CloudIntercept::SetAccountId(account);
        EnsureInitialized();
    } else if (CloudIntercept::GetCurrentAccountId() != account) {
        LivePlaytime::InvalidateUser(account);
        if (g_statsSyncEnabled.load(std::memory_order_acquire))
            StatsHandlers::ResetForAccountSwitch(account);
        CloudIntercept::SetAccountId(account);
        HttpServer::SetAccountId(account);
        g_seedRequested.store(true, std::memory_order_release);
    }
    return g_initialized.load(std::memory_order_acquire) ? account : 0;
}

static uint32_t PrepareSendAccount(void* cmInterface) {
    const auto address = reinterpret_cast<uintptr_t>(cmInterface);
    // Verified CCMInterface subobject in CUser; GetNativeAccountId checks RTTI
    // and the native getter before accepting the containing object.
    return address >= 0x50 ? PrepareNativeUser(reinterpret_cast<void*>(address - 0x50)) : 0;
}

static uint32_t PrepareTransportAccount(void* transport) {
    void* user = nullptr;
    const auto* profile = Linux64::Active();
    if (!profile || !transport || !Linux64::Read(static_cast<uint8_t*>(transport) + 8, &user, sizeof(user)) ||
        !user || reinterpret_cast<uintptr_t>(user) + profile->userTransportOffset !=
            reinterpret_cast<uintptr_t>(transport)) return 0;
    return PrepareNativeUser(user);
}

void CloudHooks::SetOriginals(void* origSlot5, void* origSlot7, void* origSlot8) {
    g_origBYieldingSend.store(reinterpret_cast<BYieldingSend_t>(origSlot5), std::memory_order_release);
    g_origNotificationDirect.store(reinterpret_cast<NotificationDirect_t>(origSlot7), std::memory_order_release);
    g_origSyncSend2.store(reinterpret_cast<SyncSend2_t>(origSlot8), std::memory_order_release);
}

static bool IsCloudRpc(const char* methodName) {
    return methodName && strncmp(methodName, "Cloud.", 6) == 0;
}

// Hook: BYieldingSendMessageAndGetReply (slot 5)
//
// SysV AMD64: int(void* this, const char* method, void* req, void* resp, int* flags)
// This is the primary synchronous RPC path.

extern "C" int hook_BYieldingSend(void* pThis, const char* methodName, void* request, void* response, int* flags)
{
    HookGuard guard;
    if (!g_enabled.load(std::memory_order_acquire) || g_shuttingDown.load(std::memory_order_acquire)) {
        auto fn = g_origBYieldingSend.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, request, response, flags) : 0;
    }
    CrashContextScope crashContext("BYieldingSend:entry", methodName, 0);
    auto origFn = g_origBYieldingSend.load(std::memory_order_acquire);
    
    // Spin-wait for originals (installed before hooks in correct order).
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origBYieldingSend.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;

    const auto nativeAccount = PrepareTransportAccount(pThis);
    if (!nativeAccount) return origFn(pThis, methodName, request, response, flags);

    // Drain queued stats work on the network thread (no-op when stats disabled).
    if (g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        LivePlaytime::DrainOnNetThread();
    }

    // Native stats / playtime service methods (Player.*) ride this same path.
    // Skipped entirely when stats sync is disabled -- no init, no interception.
    if (g_statsSyncEnabled.load(std::memory_order_relaxed) &&
        methodName && g_serializeToArray && g_parseFromArray) {
        if (strcmp(methodName, StatsHandlers::RPC_GET_USER_STATS) == 0) {
            if (StatsHooks::TryHandleGetUserStats(methodName, request, response, flags, nativeAccount))
                return 1;
            return origFn(pThis, methodName, request, response, flags);
        }
        if (strcmp(methodName, StatsHandlers::RPC_GET_LAST_PLAYED) == 0) {
            int result = origFn(pThis, methodName, request, response, flags);
            if (result)
                StatsHooks::MergeLastPlayedTimes(methodName, request, response, nativeAccount);
            return result;
        }
    }

    if (!IsCloudRpc(methodName) || !g_serializeToArray || !g_parseFromArray)
        return origFn(pThis, methodName, request, response, flags);

    // Extract raw protobuf bytes
    auto reqBytes = SerializeMessage(request);
    if (reqBytes.empty()) {
        return origFn(pThis, methodName, request, response, flags);
    }

    auto reqFields = PB::Parse(reqBytes.data(), reqBytes.size());
    uint32_t appId = CloudRpcUtils::ExtractAppId(methodName, reqFields);
    if (appId == 0) {
        return origFn(pThis, methodName, request, response, flags);
    }
    CR_SetCrashContext("BYieldingSend:app", methodName, appId);

    if (!CloudIntercept::IsNamespaceApp(appId)) {
        return origFn(pThis, methodName, request, response, flags);
    }
    CR_SetCrashContext("BYieldingSend:namespace", methodName, appId);

    // FileDownload: call original first (yields), then patch response with our URL.
    if (strcmp(methodName, CloudIntercept::RPC_FILE_DOWNLOAD) == 0) {
        LOG("[Hook] FileDownload app=%u: calling original first", appId);
        int origResult = origFn(pThis, methodName, request, response, flags);
        LOG("[Hook] FileDownload app=%u: original returned %d, patching", appId, origResult);

        auto dispatched = DispatchCloudRpc(methodName, appId, reqFields, nativeAccount);
        if (!dispatched.has_value()) {
            return origResult;
        }
        auto& result = *dispatched;

        if (response && result.body.Size() > 0) {
            if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
                LOG("[Hook] FileDownload: ParseFromArray failed, keeping original");
                return origResult;
            }
        }
        if (flags) {
            flags[2] = 1;
            flags[3] = result.eresult;
        }
        LOG("[Hook] FileDownload app=%u: patched (eresult=%d, %zu bytes)",
            appId, result.eresult, result.body.Size());
        return 1;
    }

    uint32_t accountId = nativeAccount;
    if (accountId == 0) {
        return origFn(pThis, methodName, request, response, flags);
    }

    LocalStorage::InitApp(accountId, appId);
    CR_SetCrashContext("BYieldingSend:metadata-init", methodName, appId);
    LocalMetadataStore::InitApp(accountId, appId);

    CR_SetCrashContext("BYieldingSend:dispatch", methodName, appId);
    auto dispatched = DispatchCloudRpc(methodName, appId, reqFields, nativeAccount);
    if (!dispatched.has_value()) {
        return origFn(pThis, methodName, request, response, flags);
    }
    auto& result = *dispatched;

    LOG("[Hook] INTERCEPT BYieldingSend %s app=%u -> %zu bytes, eresult=%d",
        methodName, appId, result.body.Size(), result.eresult);

#ifdef DEBUG_HEX_DUMP
    {
        auto& d = result.body.Data();
        std::string hex;
        for (size_t i = 0; i < d.size() && i < 64; i++) {
            char tmp[4]; snprintf(tmp, sizeof(tmp), "%02X ", d[i]);
            hex += tmp;
        }
        LOG("[Hook]   response hex: %s", hex.c_str());
    }
#endif

    // Parse response bytes into the response protobuf object
    if (response && result.body.Size() > 0) {
        CR_SetCrashContext("BYieldingSend:parse-response", methodName, appId);
        if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
            LOG("[Hook] BYieldingSend %s: ParseFromArray failed for response! Falling through.",
                methodName);
            return origFn(pThis, methodName, request, response, flags);
        }
        LOG("[Hook]   ParseFromArray succeeded");
    }

    // Flags layout: [0]=routing, [1]=mode, [2]=transport_success, [3]=eresult
    if (flags) {
        flags[2] = 1;  // transport success
        flags[3] = result.eresult;
    }

    LOG("[Hook]   returning success for %s app=%u", methodName, appId);
    return 1;  // success
}

// Hook: NotificationDirect (slot 7)
//
// Suppress cloud notifications for namespace apps.

static uint32_t CheckNotificationNamespaceApp(const char* methodName, void* body) {
    if (!body || !g_serializeToArray) return 0;

    auto bodyBytes = SerializeMessage(body);
    if (bodyBytes.empty()) {
        LOG("[Hook-Notif] %s: body serialization empty", methodName);
        return 0;
    }

    auto fields = PB::Parse(bodyBytes.data(), bodyBytes.size());
    // For Cloud notifications, appId is field 1
    auto* appField = PB::FindField(fields, 1);
    if (!appField) {
        LOG("[Hook-Notif] %s: no field 1 (appId) in body", methodName);
        return 0;
    }

    uint32_t appId = (uint32_t)appField->varintVal;
    if (CloudIntercept::IsNamespaceApp(appId)) {
        return appId;
    }
    return 0;
}

extern "C" int hook_NotificationDirect(void* pThis, const char* methodName, void* body, int* flags)
{
    HookGuard guard;
    if (!g_enabled.load(std::memory_order_acquire) || g_shuttingDown.load(std::memory_order_acquire)) {
        auto fn = g_origNotificationDirect.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, body, flags) : 0;
    }
    CrashContextScope crashContext("NotificationDirect:entry", methodName, 0);
    auto origFn = g_origNotificationDirect.load(std::memory_order_acquire);
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origNotificationDirect.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;

    // Only intercept Cloud.* notifications
    if (!IsCloudRpc(methodName)) {
        return origFn(pThis, methodName, body, flags);
    }

    const auto nativeAccount = PrepareTransportAccount(pThis);
    if (!nativeAccount) return origFn(pThis, methodName, body, flags);

    uint32_t appId = CheckNotificationNamespaceApp(methodName, body);
    CR_SetCrashContext("NotificationDirect:checked", methodName, appId);
    if (appId == 0) {
        // Not a namespace app - pass through to Steam servers
        LOG("[Hook-Notif] %s: not namespace, passing through", methodName);
        return origFn(pThis, methodName, body, flags);
    }

    // ExitSyncDone: let Steam process it (updates remotecache.vdf CN).
    if (strcmp(methodName, CloudIntercept::RPC_EXIT_SYNC) == 0) {
        CR_SetCrashContext("NotificationDirect:exit-sync", methodName, appId);
        auto bodyBytes = SerializeMessage(body);
        auto fields = PB::Parse(bodyBytes.data(), bodyBytes.size());
        uint64_t clientId = 0;
        bool uploadsCompleted = false;
        bool uploadsRequired = false;
        if (auto* f = PB::FindField(fields, 2)) clientId = f->varintVal;
        if (auto* f = PB::FindField(fields, 3)) uploadsCompleted = f->varintVal != 0;
        if (auto* f = PB::FindField(fields, 4)) uploadsRequired = f->varintVal != 0;
        uint32_t accountId = nativeAccount;
        if (accountId != 0) {
            PendingOpsJournal::RecordExitSyncState(accountId, appId,
                uploadsCompleted, uploadsRequired, clientId);
            // Native-faithful: ExitSyncDone is fire-and-forget (notification, no
            // response). Dispatch session release off Steam's thread.
            std::thread([accountId, appId, clientId] {
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return;  // shutting down, skip session release
                CloudStorage::ReleaseCloudSession(accountId, appId, clientId);
            }).detach();
        }
        LOG("[Hook-Notif] %s app=%u: letting Steam process internally", methodName, appId);
        return origFn(pThis, methodName, body, flags);
    }

    // ConflictResolution: parse chose_local_files so HandleLaunchIntent
    // knows whether to skip pre-restore (user chose "keep local files").
    if (strcmp(methodName, CloudIntercept::RPC_CONFLICT) == 0) {
        auto bodyBytes = SerializeMessage(body);
        auto fields = PB::Parse(bodyBytes.data(), bodyBytes.size());
        bool choseLocal = false;
        if (auto* f = PB::FindField(fields, 2)) choseLocal = f->varintVal != 0;
        CloudIntercept::AccountScope accountScope(nativeAccount);
        CloudIntercept::RecordConflictResolution(appId, choseLocal);
    }

    // Suppress other Cloud notifications for namespace apps
    LOG("[Hook-Notif] SUPPRESSED %s app=%u (notification not sent to server)", methodName, appId);
    return 1;
}

// Hook: SyncSend2 (slot 8)
//
// SysV AMD64: int(void* this, const char* method, void* buf, uint32_t bufLen, void* resp, int* flags)
// Buffer-based variant -- raw protobuf bytes are directly available.

extern "C" int hook_SyncSend2(void* pThis, const char* methodName, void* buf, unsigned int bufLen, void* response, int* flags)
{
    HookGuard guard;
    if (!g_enabled.load(std::memory_order_acquire) || g_shuttingDown.load(std::memory_order_acquire)) {
        auto fn = g_origSyncSend2.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, buf, bufLen, response, flags) : 0;
    }
    CrashContextScope crashContext("SyncSend2:entry", methodName, 0);
    auto origFn = g_origSyncSend2.load(std::memory_order_acquire);
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origSyncSend2.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;
    
    if (!IsCloudRpc(methodName))
        return origFn(pThis, methodName, buf, bufLen, response, flags);

    if (!buf || bufLen == 0)
        return origFn(pThis, methodName, buf, bufLen, response, flags);

    const auto nativeAccount = PrepareTransportAccount(pThis);
    if (!nativeAccount) return origFn(pThis, methodName, buf, bufLen, response, flags);

    auto reqFields = PB::Parse(static_cast<const uint8_t*>(buf), bufLen);
    uint32_t appId = CloudRpcUtils::ExtractAppId(methodName, reqFields);

    if (appId == 0) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    CR_SetCrashContext("SyncSend2:app", methodName, appId);

    if (!CloudIntercept::IsNamespaceApp(appId)) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    CR_SetCrashContext("SyncSend2:namespace", methodName, appId);

    uint32_t accountId = nativeAccount;
    if (accountId == 0) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }

    LocalStorage::InitApp(accountId, appId);
    CR_SetCrashContext("SyncSend2:metadata-init", methodName, appId);
    LocalMetadataStore::InitApp(accountId, appId);

    CR_SetCrashContext("SyncSend2:dispatch", methodName, appId);
    auto dispatched = DispatchCloudRpc(methodName, appId, reqFields, nativeAccount);
    if (!dispatched.has_value()) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    auto& result = *dispatched;

    LOG("[Hook] INTERCEPT SyncSend2 %s app=%u -> %zu bytes, eresult=%d",
        methodName, appId, result.body.Size(), result.eresult);

    if (response && result.body.Size() > 0 && g_parseFromArray) {
        CR_SetCrashContext("SyncSend2:parse-response", methodName, appId);
        if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
            LOG("[Hook] SyncSend2 %s: ParseFromArray failed", methodName);
            return origFn(pThis, methodName, buf, bufLen, response, flags);
        }
    }

    // Flags layout (from IDA): [0]=routing, [1]=mode, [2]=transport_success, [3]=eresult
    if (flags) {
        flags[2] = 1;  // transport success
        flags[3] = result.eresult;
    }

    return 1;
}

// Hook: IsCloudEnabledForApp (CUserRemoteStorage vtable slot 24)
// SysV AMD64: bool(void* this, unsigned int appId)
// Returns true for namespace apps so cloud toggle stays enabled.

using IsCloudEnabledForApp_t = bool(*)(void* pThis, unsigned int appId);
static std::atomic<IsCloudEnabledForApp_t> g_origIsCloudEnabledForApp{nullptr};

void CloudHooks::SetOriginalIsCloudEnabled(void* orig) {
    g_origIsCloudEnabledForApp.store(reinterpret_cast<IsCloudEnabledForApp_t>(orig), std::memory_order_release);
}

extern "C" bool hook_IsCloudEnabledForApp(void* pThis, unsigned int appId)
{
    HookGuard guard;
    if (!g_enabled.load(std::memory_order_acquire) || g_shuttingDown.load(std::memory_order_acquire)) {
        auto fn = g_origIsCloudEnabledForApp.load(std::memory_order_acquire);
        return fn ? fn(pThis, appId) : true;
    }
    CrashContextScope crashContext("IsCloudEnabledForApp:entry", "IsCloudEnabledForApp", appId);
    if (CloudIntercept::IsNamespaceApp(appId)) {
        LOG("[Hook] IsCloudEnabledForApp(%u) -> true (namespace app)", appId);
        return true;
    }

    auto origFn = g_origIsCloudEnabledForApp.load(std::memory_order_acquire);
    if (origFn) {
        return origFn(pThis, appId);
    }
    return true;
}

void CloudHooks::BeginShutdown() {
    g_enabled.store(false, std::memory_order_release);
    g_shuttingDown.store(true, std::memory_order_release);
    // Stop the stats seed between per-app cloud requests, so the joins below
    // wait for at most one request rather than the rest of the app list, and
    // stop provider retries so that request skips any rate-limit backoff.
    StatsStore::RequestStop();
    CloudProviderStop::Request();
    GamesPlayedHook::Remove();
    if (g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        LivePlaytime::DrainOnNetThread();
    }
    LivePlaytime::RemoveUserCapture();
    while (g_hookRefCount.load(std::memory_order_acquire) > 0)
        usleep(10000);

    // Network operations have transport timeouts and the seed stops between
    // requests. Never detach a worker that can still access library state
    // while that state is being destroyed.
    if (g_cloudPollerThread.joinable()) g_cloudPollerThread.join();
    if (g_seedThread.joinable()) g_seedThread.join();
    if (g_initialized.load() && g_statsSyncEnabled.load()) StatsHandlers::Shutdown();
}

void CloudHooks::SetEnabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
}
