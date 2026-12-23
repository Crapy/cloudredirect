#pragma once
// Local save snapshots: a per-(account, app) history of committed save states.
//
// Layout under <cloudRoot>snapshots/<accountId>/<appId>/:
//   objects/<sha[0:2]>/<sha1hex>   file content, addressed by the same SHA-1 the
//                                  manifest uses (shared by every snapshot)
//   index/<id>.json                one snapshot: file map + metadata
//
// Kept outside storage/ so a snapshot is never mistaken for a save file.
// Nothing here talks to Steam; snapshot_ops.cpp wires it to the cloud state.

#include "app_state.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace SaveSnapshots {

enum class Kind {
    Auto,       // "auto": the state this device published (or committed offline)
    Cloud,      // "cloud": a cloud state this device replaced (often another device's)
    Manual,     // "manual": taken by the user; never pruned automatically
    PreRestore, // "pre-restore": taken before a restore; never pruned automatically
};
const char* KindName(Kind k);          // "auto", "cloud", "manual", "pre-restore"
bool ParseKind(const std::string& s, Kind& out);

struct FileRef {
    std::vector<uint8_t> sha;          // 20-byte SHA-1
    uint64_t size = 0;
    uint64_t timestamp = 0;
    uint32_t persistState = 0;
    uint32_t platformsToSync = 0xFFFFFFFFu;
    std::string rootToken;             // from file_tokens.cloudredirect, may be empty
};
using FileMap = std::unordered_map<std::string, FileRef>;

struct Snapshot {
    std::string id;
    uint64_t createdUnix = 0;
    uint64_t cn = 0;
    Kind kind = Kind::Auto;
    std::string label;
    std::string machine;
    FileMap files;
    std::vector<std::string> rootTokens;

    uint64_t TotalSize() const;
};

// Busy: this device has the content, but something has the file open just now.
enum class Fetch { Ok, Missing, Error, Busy };
// Supplies one file's bytes during a capture. The store re-checks the SHA.
using ContentSource = std::function<Fetch(const std::string& name, const FileRef& ref,
                                          std::vector<uint8_t>& out)>;

struct CaptureRequest {
    Kind kind = Kind::Auto;
    uint64_t cn = 0;
    std::string label;
    std::string machine;
    FileMap files;
    std::vector<std::string> rootTokens;
    bool allowMissing = false;     // drop files the source reports Missing
    bool allowUnreadable = false;  // ... and those it can't read
    bool skipIfSameAsNewest = true; // no new snapshot when the newest has the same files
};

struct CaptureResult {
    bool ok = false;
    bool skippedDuplicate = false; // ok, but nothing written: newest already matches
    std::string id;
    std::string error;
    // Failed for now, but can work later: on writing it (a full disk, for example), or
    // because something has one of the files open.
    bool notNow = false;
    std::vector<std::string> droppedMissing;
};

// keepAuto < 0 selects the default (30). Clamped to [0, 1000]; 0 disables
// automatic captures (manual snapshots and restore still work).
void Init(const std::string& cloudRoot, int keepAuto);
bool IsInitialized();
int KeepAuto();
constexpr int kDefaultKeep = 30;
constexpr int kMaxKeep = 1000;

// In-process serialization of capture, prune, sweep and GC for one app.
std::shared_ptr<std::mutex> AppMutex(uint32_t accountId, uint32_t appId);

// All-or-nothing: objects first, index last. Caller holds AppMutex.
CaptureResult Capture(uint32_t accountId, uint32_t appId,
                      const CaptureRequest& req, const ContentSource& source);

std::vector<Snapshot> List(uint32_t accountId, uint32_t appId); // newest first
struct AppSummary {
    uint32_t appId = 0;
    size_t count = 0;
    uint64_t latestCreated = 0;
    uint64_t diskBytes = 0;
};
std::vector<AppSummary> ListApps(uint32_t accountId);
uint64_t DiskBytes(uint32_t accountId, uint32_t appId);

// Validates the id, every file name and every SHA.
bool Load(uint32_t accountId, uint32_t appId, const std::string& id, Snapshot& out);
// True if an index file exists for id, readable or not.
bool Exists(uint32_t accountId, uint32_t appId, const std::string& id);
// Reads one object and checks it hashes to sha.
bool ReadObject(uint32_t accountId, uint32_t appId, const std::vector<uint8_t>& sha,
                std::vector<uint8_t>& out);
bool HasObject(uint32_t accountId, uint32_t appId, const std::vector<uint8_t>& sha);
bool HasSnapshotOf(uint32_t accountId, uint32_t appId, const FileMap& files); // auto + cloud
bool Delete(uint32_t accountId, uint32_t appId, const std::string& id);
// Drops auto/cloud snapshots beyond `keep` (newest kept), then sweeps.
void PruneAuto(uint32_t accountId, uint32_t appId, int keep);
// Removes objects no snapshot references (and stale .part files), once they are
// older than the grace period. Skipped entirely if any index fails to parse.
void SweepObjects(uint32_t accountId, uint32_t appId);

bool IsValidId(const std::string& id);
bool IsSafeSaveName(const std::string& name);
bool SameFiles(const FileMap& a, const FileMap& b); // same names and SHAs

std::string ShaToHex(const std::vector<uint8_t>& sha);
bool HexToSha(const std::string& hex, std::vector<uint8_t>& out);

#ifdef CLOUDREDIRECT_TESTING
void SetSweepGraceSecondsForTesting(int seconds);
#endif

// ---- Orchestration (snapshot_ops.cpp) -------------------------------------

// After a successful publish (detached publish thread, caller holds AppMutex):
// captures `base` (the cloud state replaced) as Cloud when it has no snapshot yet,
// then `published` as Auto, then prunes. False when `base` could not be kept: its content
// is only in the cloud then.
bool CaptureAfterPublish(uint32_t accountId, uint32_t appId,
                         const CloudStorage::CloudAppState& base,
                         const CloudStorage::CloudAppState& published);

// When every publish attempt failed (offline): the newest snapshot's files with
// this batch applied, content from the local cache. Caller holds AppMutex.
struct OfflineBatch {
    uint64_t cn = 0;
    std::vector<std::string> uploads;
    std::vector<std::string> deletes;
    std::unordered_map<std::string, FileRef> uploadMeta; // sha/size/timestamp per upload
};
// False when it can't be written now. Files whose content can't be had are left out.
bool CaptureCommittedOffline(uint32_t accountId, uint32_t appId, const OfflineBatch& batch);

// Cloud state as a snapshot; content from the store, the cache, then the cloud.
CaptureResult CaptureCloudState(uint32_t accountId, uint32_t appId,
                                const CloudStorage::CloudAppState& state, Kind kind,
                                const std::string& label, bool allowMissing,
                                bool skipIfSameAsNewest);
// Every save file in the local cache, as it is now.
CaptureResult CaptureLocalCache(uint32_t accountId, uint32_t appId, Kind kind,
                                const std::string& label, bool skipIfSameAsNewest);

struct RestoreOptions {
    bool dryRun = false;
};
struct RestoreResult {
    bool ok = false;
    std::string error;
    std::string errorCode;   // snapshot_not_found, snapshot_corrupt, cloud_unavailable,
                             // pre_restore_failed, publish_failed, ...
    bool dryRun = false;
    bool localOnly = false;
    uint64_t newCn = 0;
    uint64_t prevCloudCn = 0;
    uint64_t prevLocalCn = 0;
    size_t files = 0;
    size_t added = 0;
    size_t changed = 0;
    size_t removed = 0;
    std::vector<std::string> preRestoreIds;
    std::vector<std::string> warnings;
    bool sessionActiveElsewhere = false;
};
// Steam must be closed (the CLI enforces it). CloudStorage, LocalStorage,
// LocalMetadataStore and PendingOpsJournal must be initialized for the app.
RestoreResult Restore(uint32_t accountId, uint32_t appId, const std::string& id,
                      const RestoreOptions& opts);

} // namespace SaveSnapshots
