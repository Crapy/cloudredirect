#pragma once
#include "cloud_provider.h"
#include "cloud_work_queue.h"
#include "local_storage.h"
#include "local_metadata_store.h"
#include "manifest_store.h"
#include "token_store.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <unordered_set>

namespace CloudStorage {

struct CloudAppState; // defined in app_state.h

void Init(const std::string& localRoot, std::unique_ptr<ICloudProvider> provider);
void Shutdown();
bool IsCloudActive();
// A cloud is set up, but can't be used until the player signs in again. The platform
// says so when it doesn't even create the provider.
bool IsSignedOut();
void SetSignedOut(bool signedOut);

bool StoreBlob(uint32_t accountId, uint32_t appId,
               const std::string& filename,
               const uint8_t* data, size_t len);

bool StoreBlobStaged(uint32_t accountId, uint32_t appId, uint64_t batchId,
                     const std::string& filename,
                     const uint8_t* data, size_t len);

// Cloud-first when active; returns empty if not found.
// Sets *found=true if the blob exists (even if 0 bytes).
// expectedShaHex: the version to serve (e.g. the one promised to Steam); when
// set, the cloud state isn't consulted. Served from the local cache if it
// matches, else from the provider by that SHA.
// The SHA a ClientFileDownload answer promised Steam for a file. Steam fetches
// the URL right after and accepts only those bytes, so the download serves
// exactly that version (cache, else provider by SHA) instead of re-deciding it.
// A published cloud state lists only blobs confirmed durable when it was
// published (VerifyAndHealManifestForPublish), and blobs it references are never
// collected. Recording them lets the next publish skip re-listing the app's
// whole blob tree (a search per folder) and check only what's new.
void RecordBlobsOfPublishedState(uint32_t accountId, uint32_t appId,
                                 const std::vector<std::vector<uint8_t>>& shas);

void RememberPromisedSha(uint32_t accountId, uint32_t appId, const std::string& filename,
                         const std::vector<uint8_t>& sha);
std::string PromisedShaHex(uint32_t accountId, uint32_t appId, const std::string& filename);

std::vector<uint8_t> RetrieveBlob(uint32_t accountId, uint32_t appId,
                                   const std::string& filename,
                                   bool* found = nullptr,
                                   const std::string& expectedShaHex = {});

// Download one CAS blob by content hash for a save snapshot. The content is
// SHA-checked and never written to the local cache. Missing means the blob is
// confirmed absent (complete listing + definite CheckExists); Error is anything
// else (network, no provider, mismatched content).
enum class BlobFetch { Ok, Missing, Error };
BlobFetch DownloadBlobBySha(uint32_t accountId, uint32_t appId,
                            const std::string& filename,
                            const std::vector<uint8_t>& sha,
                            std::vector<uint8_t>& out);

// Upload save content to its CAS paths (blobs/<name>/<sha>), skipping blobs
// that already exist, and record the hashes as durable for the publish verifier.
bool UploadCasBlobs(uint32_t accountId, uint32_t appId,
                    std::vector<std::pair<std::string, std::vector<uint8_t>>> files);

bool DeleteBlob(uint32_t accountId, uint32_t appId,
                const std::string& filename);
bool DeleteBlobStaged(uint32_t accountId, uint32_t appId,
                      const std::string& filename);

// CN must not advance unless this succeeds.
bool PromoteStagedBatchForCommit(uint32_t accountId, uint32_t appId,
                                 uint64_t batchId,
                                 const std::vector<std::string>& uploads,
                                 const std::vector<std::string>& deletes);

// Verify CAS blobs are durable before publishing; heals or drops phantoms.
// Returns false only when blob listing is unavailable.
bool VerifyAndHealManifestForPublish(uint32_t accountId, uint32_t appId,
                                     CloudAppState& state);

std::vector<uint64_t> ListStagedBatchIds(uint32_t accountId, uint32_t appId);
bool RemoveStagedBatch(uint32_t accountId, uint32_t appId, uint64_t batchId);

ICloudProvider::ExistsStatus CheckBlobExists(uint32_t accountId, uint32_t appId,
                                             const std::string& filename);

// Local-only mode returns true with an empty set.
bool ListRemoteBlobNames(uint32_t accountId, uint32_t appId,
                         std::unordered_set<std::string>& outNames);

bool HasLocalBlob(uint32_t accountId, uint32_t appId,
                   const std::string& filename);

// GC: delete unreferenced blobs. Returns count deleted, or -1 on error.
int GarbageCollectBlobs(uint32_t accountId, uint32_t appId);
#ifdef CLOUDREDIRECT_TESTING
void SetOrphanMinAgeForTesting(int seconds);
#endif

bool SyncFromCloud(uint32_t accountId, uint32_t appId);
std::vector<uint32_t> SyncAllFromCloud(uint32_t accountId);

// Pauses background uploads so foreground SyncFromCloud doesn't queue behind sweeps.
struct ForegroundSyncScope {
    ForegroundSyncScope();
    ~ForegroundSyncScope();
    ForegroundSyncScope(const ForegroundSyncScope&)            = delete;
    ForegroundSyncScope& operator=(const ForegroundSyncScope&) = delete;
};

void NotifyAuthFailure(const std::string& providerName);

// True once ShutdownProvider is called; checked between retry iterations.
bool IsShuttingDown();

// Internal: shared with manifest_store.cpp and token_store.cpp.
struct InflightSyncScope {
    bool entered = false;
    InflightSyncScope();
    ~InflightSyncScope();
    explicit operator bool() const { return entered; }
    InflightSyncScope(const InflightSyncScope&) = delete;
    InflightSyncScope& operator=(const InflightSyncScope&) = delete;
};
std::string CloudMetadataPath(uint32_t accountId, uint32_t appId, const std::string& name);
bool DownloadCloudMetadataWithLegacyFallback(uint32_t accountId, uint32_t appId,
    const char* canonicalName, const char* legacyName,
    std::vector<uint8_t>& outData, bool* outUsedLegacy = nullptr);
enum class MetadataFetch { Ok, Missing, Error };
MetadataFetch FetchCloudMetadataStatus(uint32_t accountId, uint32_t appId,
    const char* canonicalName, std::vector<uint8_t>& outData);
// Download the first-format per-app playtime blob (account-scope
// <acct>/0/blobs/Playtime/<appId>.bin). False if absent/unavailable. Migration-only.
bool DownloadLegacyPlaytimeBlob(uint32_t accountId, uint32_t appId,
    std::vector<uint8_t>& outData);
bool UploadCloudMetadataText(uint32_t accountId, uint32_t appId,
    const char* name, const std::string& content);
// Queued (thread-safe) variant: serializes on the cloud work queue.
void UploadCloudMetadataTextAsync(uint32_t accountId, uint32_t appId,
    const char* name, const std::string& content);
void RemoveCloudMetadataIfPresent(uint32_t accountId, uint32_t appId, const char* name);
void RemoveLegacyCloudMetadataIfCanonicalExists(uint32_t accountId, uint32_t appId,
    const char* canonicalName, const char* legacyName);
std::string CanonicalizeInternalMetadataName(std::string_view filename);
bool ParseCloudBlobPath(const std::string& cloudPath,
    uint32_t& accountId, uint32_t& appId, std::string& filename);
std::shared_ptr<std::mutex> AcquireAppSyncMutex(uint32_t accountId, uint32_t appId);

} // namespace CloudStorage
