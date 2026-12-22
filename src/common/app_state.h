#pragma once
// Per-app cloud state: CN + manifest + session in one atomic JSON file (state.cloudredirect).

#include "cloud_provider.h"
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace CloudStorage {

// Mirrors CCloud_AppFileInfo proto fields.
struct FileEntry {
    std::vector<uint8_t> sha;       // SHA-1 (20 bytes) -- proto field 2: sha_file
    uint64_t timestamp = 0;         // Canonical timestamp -- proto field 3: time_stamp
    uint64_t size = 0;              // Raw file size -- proto field 4: raw_file_size
    uint32_t persistState = 0;      // 0=Persisted, 1=Forgotten, 2=Deleted -- proto field 5
    uint32_t platformsToSync = 0xFFFFFFFFu; // Platform bitmask -- proto field 6
    uint32_t rootIndex = 0;         // Path prefix index -- proto field 7
    uint32_t machineIndex = 0;      // Machine name index -- proto field 8
};

struct SessionLock {
    uint64_t clientId = 0;
    std::string machineName;
    uint64_t timeLastUpdated = 0;   // Unix timestamp
    std::string operation;          // "active", "uploading", "suspended", or empty
};

// PICS ufs quota cached for KV injection. Zero = not yet fetched or PICS returned 0.
struct AppQuotaConfig {
    uint64_t quotaBytes = 0;        // ufs.quota (bytes)
    uint32_t maxNumFiles = 0;       // ufs.maxnumfiles (file count)
    uint64_t fetchedAtUnix = 0;     // Unix timestamp of last successful fetch
    uint64_t lastSeenBuildId = 0;   // appBuildId at time of fetch; mismatch = stale
};

// Both > 0 means usable; zero = PICS failure marker, use fallback.
inline bool QuotaConfigIsUsable(const AppQuotaConfig& q) {
    return q.quotaBytes > 0 && q.maxNumFiles > 0;
}

// Complete cloud-side state for one app+account pair.
struct CloudAppState {
    uint32_t version = 2;           // Format version (1 = pre-quota, 2 = with quota)
    uint64_t cn = 0;                // Change number
    uint64_t appBuildId = 0;        // Last uploaded app build ID (app_buildid_hwm)
    AppQuotaConfig quota;           // Developer's cloud quota config from PICS
    SessionLock session;
    std::vector<std::string> machines; // Machine name array (indexed by FileEntry.machineIndex)
    std::unordered_map<std::string, FileEntry> files;

    bool hasActiveSession() const;
};

// Result of fetching state from cloud provider.
enum class StateFetchStatus {
    Ok,
    NotFound,       // State file does not exist on provider (new app or pre-migration)
    FetchFailed,
    ParseFailed,
    Timeout,        // Bounded fetch exceeded its deadline (provider slow); caller should
                    // serve local/last-known state and let the background fetch finish.
};

struct StateFetchResult {
    StateFetchStatus status = StateFetchStatus::FetchFailed;
    CloudAppState state;
};

void AppState_Init(ICloudProvider* provider);
void AppState_Shutdown();

// Handles migration from old cn.cloudredirect + manifest.cloudredirect.
// Always performs a live provider fetch. Read-modify-write callers (any fetch
// that precedes a PublishCloudState) must use this, not the cached serve
// accessor, to avoid clobbering a concurrent cross-machine update with a stale base.
StateFetchResult FetchCloudState(uint32_t accountId, uint32_t appId);

// Lightweight CN-only probe: downloads just the CN metadata file without parsing
// the full manifest. Used by the repeat-call cache to check if cloud changed.
uint64_t FetchCloudCN(uint32_t accountId, uint32_t appId);

// Time-bounded live fetch (worker + deadline); timeout warms serve cache for next call.
StateFetchResult FetchCloudStateBounded(uint32_t accountId, uint32_t appId,
                                        int deadlineMs);

// Serve-path cache accessor: returns cached state if fresh + no foreign session, else live fetch.
// Not for read-modify-write callers.
// maxCacheAgeMs: staleness ceiling for reusing the cache. The 3 s default covers
// a download burst right after the GetChangelist that warmed it while bounding
// cross-machine staleness.
StateFetchResult FetchCloudStateForServe(uint32_t accountId, uint32_t appId,
                                         int64_t maxCacheAgeMs = 3000);

// How old a cached cloud state a file download may reuse. A download only needs
// the file's SHA, Steam's changelist check refreshes the cache with a live fetch,
// and under a tight provider quota a fresh fetch per file costs minutes. Uploads
// (BeginBatch) keep the 3 s default: they need the newest CN.
inline constexpr int64_t kDownloadStateMaxAgeMs = 60000;

// Report this client's own Steam id so the serve cache treats only foreign-client
// sessions as contention. See g_ownClientId in app_state.cpp.
void NoteOwnClientId(uint64_t clientId);

// Publish cloud state. Refuses to regress CN (re-checks provider).
// lockOnly=true skips blob verify/heal (session-release publish only).
// outPublished (optional) receives the state actually uploaded, after
// verify/heal dropped any entry whose blob is not durable.
// mergedOntoCN (optional): the cloud CN the state was built on. Refuses when the
// cloud has moved past it since, so another device's save isn't replaced unseen.
bool PublishCloudState(uint32_t accountId, uint32_t appId,
                       const CloudAppState& state, bool lockOnly = false,
                       CloudAppState* outPublished = nullptr,
                       std::optional<uint64_t> mergedOntoCN = std::nullopt);

std::string SerializeState(const CloudAppState& state);
bool DeserializeState(const std::string& json, CloudAppState& outState);

// Release the session lock in the cloud state (called on ExitSyncDone).
// Blocks until any pending async publish completes before releasing.
void ReleaseCloudSession(uint32_t accountId, uint32_t appId, uint64_t clientId);

// Deferred cloud-publish barrier; waited on by session release + next BeginBatch.
void SetPendingPublish(uint32_t accountId, uint32_t appId,
                       std::shared_future<void> fut);
// Returns false only when the calling thread's Steam-wait budget
// (CloudProviderBudget) ran out first; the publish is then still running.
bool WaitForPendingPublish(uint32_t accountId, uint32_t appId);

// The newest cloud state this process has fetched for the app, however old (no
// network). False when none was fetched this session. For deciding what Steam
// may be told when a fresh fetch doesn't fit in the time Steam can wait.
bool PeekLastKnownCloudState(uint32_t accountId, uint32_t appId, CloudAppState* out,
                             int64_t* ageMs);

// True while a publish for the app is still running (its barrier not yet released).
bool IsPublishPending(uint32_t accountId, uint32_t appId);

// Called after any successful cloud state fetch with the cloud CN, from the
// fetching thread. Lets the RPC layer resume a publish that was cut off.
using StateLoadedHook = void (*)(uint32_t accountId, uint32_t appId, uint64_t cloudCN);
void SetStateLoadedHook(StateLoadedHook hook);

CloudAppState MigrateFromLegacy(uint64_t cn,
                                 const std::unordered_map<std::string, FileEntry>& legacyFiles);

} // namespace CloudStorage
