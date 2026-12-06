#pragma once
#include "cloud_provider_base.h"
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <chrono>
#include <optional>

// Google Drive provider.
// Inherits shared OAuth2/WinHTTP infrastructure from CloudProviderBase.
//
// Paths are flat: "{accountId}/{appId}/blobs/{filename}", etc.
// Mapped to Drive folder hierarchy: CloudRedirect/{accountId}/{appId}/...

class GoogleDriveProvider : public CloudProviderBase {
public:
    // CloudRedirect signs in with the OAuth client of clasp (Google's Apps
    // Script CLI). Its per-user quotas, charged per call type at Google's
    // published costs (a search is 100, a download 200), both counted over a
    // rolling minute: about 21 requests a minute (measured 2026-12-06, same as
    // before), and "Total Query Cost" units, which went from about 1000 a minute
    // (early Dec 2026) to about 1700 (2026-12-06: 1705 accepted in a minute,
    // the next call rejected). Pace below both from the start.
    static constexpr uint32_t kClaspRequestSpacingMs = 2800;   // ~21 a minute
    // A budget refilling R units a minute and holding at most B spends at most
    // B + R in any minute: 1100 + 300 = 1400, under ~1700 however calls bunch up.
    static constexpr double kClaspUnitsPerMinute = 1100;
    static constexpr double kClaspUnitsBurst = 300;
    // Floor and per-call recovery of the shared-quota rate (see OnQuotaRejected).
    // Half the normal rate: two devices at the floor still stay under the quota,
    // and one cloud-state fetch (a search and a download, 300) fits in a minute.
    static constexpr double kMinUnitsPerMinute = 550;
    static constexpr double kUnitsRecoveryPerCall = 5;
    uint64_t PacingDelayMs(int calls) const override;
    GoogleDriveProvider() { SetMinSpacing(kClaspRequestSpacingMs); }

    const char* Name() const override { return "Google Drive"; }

    // Loads the Drive ids remembered by the previous session (see below).
    bool Init(const std::string& configPath) override;
    void Shutdown() override;

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override;
    bool UploadBatch(const std::vector<UploadItem>& items) override;
    bool Download(const std::string& path, std::vector<uint8_t>& outData) override;
    bool Remove(const std::string& path) override;
    ExistsStatus CheckExists(const std::string& path) override;
    std::vector<FileInfo> List(const std::string& prefix) override;
    bool ListSubfoldersChecked(const std::string& prefix,
                               std::vector<std::string>& outFolders) override;
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                     bool* outComplete = nullptr) override;
    std::vector<SearchHit> SearchByName(const std::string& filename,
                                        bool* outSupported = nullptr) override;

    // Diagnostics: sends one kind of request ("search": a folder lookup by name,
    // "get": a metadata read of fileId) once a second, bypassing the shared
    // pacing, until the provider rejects one or maxCalls are sent. Returns JSON
    // with how many were accepted. Run with nothing else using the account.
    std::string ProbeQuota(const std::string& kind, const std::string& fileId, int maxCalls);

protected:
    // CloudProviderBase hooks
    const char* LogTag() const override { return "[GDrive]"; }
    const char* ProviderTag() const override { return "[GDriveProvider]"; }
    const char* ApiHost() const override { return "www.googleapis.com"; }
    bool ThrottleQuery(const std::string& method, const std::string& path) override;
    // The quota is per Google account, shared by every device signed in to it,
    // and each device budgets on its own: a rejection halves this device's rate
    // (not below kMinUnitsPerMinute) and each accepted call raises it a little,
    // so busy devices settle on sharing the quota and one device alone climbs
    // back to m_unitsCeiling.
    void OnQuotaRejected() override;
    void OnRequestAccepted() override;
    // Google's published quota-unit cost of one Drive call.
    static uint32_t QueryCost(const std::string& method, const std::string& path);
    // Creates a content-addressed blob CheckExists just reported missing, with
    // no further searches (see UploadBatch).
    bool UploadNewBlob(const std::string& path, const uint8_t* data, size_t len);
    // Units budget refilling at m_unitsPerMinute up to m_unitsBurst (0 rate: no
    // budget). Starts with one search's worth: the previous Steam session, or the
    // other device on the same account, may have spent the last minute's units.
    double m_unitsPerMinute = kClaspUnitsPerMinute;   // current rate (guarded by m_unitsMtx)
    double m_unitsCeiling = kClaspUnitsPerMinute;     // rate when not sharing
    double m_unitsBurst = kClaspUnitsBurst;
    mutable std::mutex m_unitsMtx;
    double m_units = 100;
    uint64_t m_unitsTick = 0;
    std::atomic<int> m_unitUrgentWaiters{0};   // Steam-facing calls waiting for units
    std::atomic<int> m_unitCriticalWaiters{0}; // save calls waiting for units
    std::atomic<int> m_unitWaiters{0};         // all non-low calls waiting for units
    const char* TokenEndpointHost() const override { return "oauth2.googleapis.com"; }
    const char* TokenEndpointPath() const override { return "/token"; }
    const char* AuthFailureName() const override { return "Google Drive"; }
    std::string BuildRefreshBody(const std::string& refreshToken) const override;
    bool IsRateLimited(int status, const std::string& body) const override;

private:
    // Google Drive folder/file ID cache
    std::unordered_map<std::string, std::string> m_folders;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_missingFolders; // negative cache with TTL
    std::unordered_map<std::string, std::string> m_files;
    std::recursive_mutex m_folderMtx;
    std::recursive_mutex m_folderCreateMtx;  // serializes find-or-create to prevent duplicate folders
    // One Drive lookup per folder at a time. Threads that miss the cache together
    // would otherwise each queue their own lookup of the same folder, and under a
    // tight request quota those duplicates go out one by one for minutes. The
    // first thread looks it up; the rest wait for it and read the cache.
protected:
    // Drive folder/file ids found by earlier sessions, kept next to the token
    // file. Each id costs a search to find again, and clasp's quota allows ~10
    // searches a minute, so without this every Steam start spends its first
    // minutes re-finding the same folders. Tied to the signed-in account by a
    // fingerprint of its refresh token; a stale id is dropped on its first 404.
    std::string m_idCachePath;
    // Folder ids from the previous session, not yet checked in this one. Each is
    // checked once before first use (same name, same parent, not trashed: a
    // merged duplicate folder is renamed, so it fails) and only then trusted.
    std::unordered_map<std::string, std::string> m_rememberedFolders;
    // Folders this session created. Not remembered: if another device created
    // the same folder at the same moment, the older one wins and this one gets
    // merged away, so only folders found by search (the winners) are kept.
    std::unordered_set<std::string> m_createdFolderIds;
    enum class RememberedCheck { Verified, NotUsable, Unknown };
    RememberedCheck UseRememberedFolder(const std::string& name, const std::string& parentId,
                                        std::string* outId);
    std::atomic<uint64_t> m_idCacheSavedMs{0};
    std::atomic<size_t> m_idCacheSavedEntries{0};
    uint64_t RefreshTokenFingerprint();
    void LoadIdCache();
    void SaveIdCache();
    void MaybeSaveIdCache();

private:
    std::mutex m_lookupGatesMtx;
    std::unordered_map<std::string, std::shared_ptr<std::timed_mutex>> m_lookupGates;
    std::shared_ptr<std::timed_mutex> LookupGate(const std::string& key);

    enum class LookupStatus { Missing, Exists, Error };
    enum class UploadStatus { Success, MissingTarget, Error };

    // Folder management (Drive is ID-based, not path-based)
    std::string EscapeQuery(const std::string& s) const;
    std::string BuildChildCacheKey(const std::string& parentId, const std::string& name) const;
    void CacheFolderChild(const std::string& parentId, const std::string& name,
                          const std::string& id);
    void CacheFileChild(const std::string& parentId, const std::string& name,
                        const std::string& id);
    void InvalidateFolderChild(const std::string& parentId, const std::string& name);
    void InvalidateFileChild(const std::string& parentId, const std::string& name);
    void InvalidateFilesInFolder(const std::string& folderId);
    std::string GetCachedFileId(const std::string& name, const std::string& folderId);
    void InvalidateFolderById(const std::string& folderId);
    LookupStatus FindDriveFolderStatus(const std::string& name, const std::string& parentId,
                                       std::string* outId = nullptr);
    LookupStatus LookupRootFolder(std::string* outId = nullptr);
    LookupStatus LookupAccountFolder(uint32_t accountId, std::string* outId = nullptr);
    LookupStatus LookupAppFolder(uint32_t accountId, uint32_t appId,
                                 std::string* outId = nullptr);
    std::string FindDriveFolder(const std::string& name, const std::string& parentId);
    std::string CreateDriveFolder(const std::string& name, const std::string& parentId);
    std::string GetRootFolder();
    std::string GetAccountFolder(uint32_t accountId);
    std::string GetAppFolder(uint32_t accountId, uint32_t appId);
    LookupStatus ResolveSubfolders(const std::string& parentId, const std::string& relDir,
                                   std::string* outId, bool create);

    // File operations
    struct DriveFileInfo {
        std::string id;
        std::string name;
        int64_t modifiedTime = 0;
        int64_t size = 0;
        bool isFolder = false;
    };

    struct RemoteFile {
        std::string id;
        std::string relativePath;
        int64_t modifiedTime = 0;
        int64_t size = 0;
    };

    struct DuplicateFileIdsResult {
        std::vector<std::string> ids;
        bool ok = false;
    };

    std::vector<DriveFileInfo> ListFolder(const std::string& folderId, bool* ok = nullptr);
    bool ListRecursive(const std::string& folderId, const std::string& prefix,
                       std::vector<RemoteFile>& out,
                       bool* outComplete = nullptr, int depth = 0);
    std::optional<std::vector<uint8_t>> DownloadFileById(const std::string& fileId,
                                                         int* outStatus = nullptr);
    LookupStatus FindFileInFolderStatus(const std::string& name, const std::string& folderId,
                                        std::string* outId = nullptr);
    DuplicateFileIdsResult FindDuplicateFileIdsInFolder(const std::string& name,
                                                        const std::string& folderId);
    std::string FindFileInFolder(const std::string& name, const std::string& folderId);
    UploadStatus UploadOrUpdate(const std::string& name, const std::string& folderId,
                                const uint8_t* data, size_t len, int64_t timestamp,
                                const std::string& existingId = {});
    UploadStatus ResumableUpload(const std::string& name, const std::string& folderId,
                                 const uint8_t* data, size_t len,
                                 const std::string& metaJson,
                                 const std::string& existingId);
    bool MoveFileToFolder(const std::string& fileId, const std::string& oldParentId,
                          const std::string& newParentId);
    bool RenameDriveItem(const std::string& itemId, const std::string& newName);
    void MergeDuplicateFolder(const std::string& keepId, const std::string& dupId,
                              const std::string& folderName, const std::string& parentId);
    bool DeleteById(const std::string& fileId);
    LookupStatus ResolvePath(uint32_t accountId, uint32_t appId, const std::string& filename,
                             std::string& outParentId, std::string& outLeafName,
                             bool create);
    bool DoDriveDelete(uint32_t accountId, uint32_t appId, const std::string& filename);
};
