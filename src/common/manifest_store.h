#pragma once
#include "cloud_provider.h"
#include "local_storage.h"
#include <mutex>
#include <unordered_map>
#include <unordered_set>

// Manifest lifecycle: cloud fetch/save, local load/build, repair, per-entry updates.
// All public methods are thread-safe.

namespace CloudStorage {

// Per-file metadata stored in manifest.cloudredirect
struct ManifestEntry {
    std::vector<uint8_t> sha;  // 20-byte SHA1
    uint64_t timestamp = 0;
    uint64_t size = 0;
    // The change number at which the cloud is known to have had it. When a later cloud state
    // is without the file, it was deleted there. 0: this device has saved it, and it isn't
    // known to have reached the cloud.
    static constexpr uint64_t kNotRecorded = UINT64_MAX;
    uint64_t cloudCn = kNotRecorded;
};

// Full manifest: filename -> metadata
using Manifest = std::unordered_map<std::string, ManifestEntry>;

enum class ManifestRepairStatus {
    Complete,
    Repaired,
    Incomplete,
};

// manifest.cloudredirect is a blob, not a typed RPC; must distinguish success/not-found/fetch-error/parse-error.
enum class ManifestFetchStatus {
    Ok,            // Downloaded and parsed successfully (manifest may still be empty if cloud genuinely has 0 files)
    NotFound,      // Manifest blob does not exist on the provider (confirmed absent, not a network error)
    FetchFailed,   // Download/network error -- transient, retry later
    ParseFailed,   // Downloaded but JSON was invalid/corrupt
};

struct ManifestFetchResult {
    ManifestFetchStatus status = ManifestFetchStatus::FetchFailed;
    Manifest manifest;
};

// Initialize the manifest store with the active provider and local root.
void ManifestStore_Init(const std::string& localRoot,
                        ICloudProvider* provider);

// Fetch manifest from cloud. Returns status + manifest; Ok with empty manifest means cloud has 0 files.
ManifestFetchResult FetchCloudManifest(uint32_t accountId, uint32_t appId);

// Save manifest to local cache and upload to cloud (async).
bool SaveManifest(uint32_t accountId, uint32_t appId, const Manifest& manifest);

// Save manifest to local cache only; do not upload to cloud. False: not on the disk yet,
// but it counts in this process (see notes.h).
bool SaveManifestLocal(uint32_t accountId, uint32_t appId, const Manifest& manifest);

// Commit barrier: drain work, rebuild manifest, publish before CN advance.
bool PublishFullManifestForCommit(uint32_t accountId, uint32_t appId);

// Commit barrier fast-path: applies the tracked batch delta onto the current
// manifest and publishes the result before CN advances.
bool PublishManifestDeltaForCommit(uint32_t accountId, uint32_t appId,
                                   const std::vector<std::string>& uploads,
                                   const std::vector<std::string>& deletes);

// Load manifest from local cache (no cloud fetch). Unreadable: there may be one. Whoever is
// about to save a changed one must not start from an empty one then.
FileRead ReadLocalManifest(uint32_t accountId, uint32_t appId, Manifest& outManifest);
Manifest LoadLocalManifest(uint32_t accountId, uint32_t appId);
bool TryLoadLocalManifest(uint32_t accountId, uint32_t appId, Manifest& outManifest);

// Build manifest from current local blob cache. *complete: false when some can't be read now.
Manifest BuildManifestFromLocalBlobs(uint32_t accountId, uint32_t appId, bool* complete = nullptr);

// Repair a cloud manifest against a complete provider blob listing.
ManifestRepairStatus RepairCloudManifest(uint32_t accountId, uint32_t appId,
                                          Manifest& manifest,
                                          bool pruneAbsentRemote = false,
                                          bool persistRepair = true);

// Update a single entry in the manifest (after blob upload).
bool UpdateManifestEntry(uint32_t accountId, uint32_t appId,
                         const std::string& filename, ManifestEntry entry);

// Remove an entry from the manifest (after blob delete).
bool RemoveManifestEntry(uint32_t accountId, uint32_t appId,
                         const std::string& filename);

// Manifest snapshots for the Steam-faithful delta changelist.

struct ManifestDelta {
    struct FileChange {
        std::string filename;
        std::vector<uint8_t> sha;
        uint64_t timestamp = 0;
        uint64_t size = 0;
        bool deleted = false;
    };
    std::vector<FileChange> files;
    uint64_t serverCN = 0;
};

// Save a point-in-time snapshot of the current manifest at the given CN.
// Prunes snapshots older than the most recent 100.
void SaveManifestSnapshot(uint32_t accountId, uint32_t appId, uint64_t cn);
// The same with these files. True when it is on the disk.
bool SaveManifestSnapshot(uint32_t accountId, uint32_t appId, uint64_t cn, const Manifest& manifest);

// Removes the snapshots of these CNs. Steam gets a full list then instead of a delta
// if it is at one of them. True once they are gone.
bool RemoveManifestSnapshots(uint32_t accountId, uint32_t appId, uint64_t from, uint64_t to);

// The manifest snapshot of a CN.
FileRead LoadManifestSnapshot(uint32_t accountId, uint32_t appId, uint64_t cn, Manifest& out);
bool ManifestSnapshotExists(uint32_t accountId, uint32_t appId, uint64_t cn);

// Compute file delta between clientCN and serverCN manifest snapshots.
ManifestDelta ComputeManifestDelta(uint32_t accountId, uint32_t appId,
                                    uint64_t clientCN, uint64_t serverCN,
                                    const Manifest& serverManifest = {});

} // namespace CloudStorage
