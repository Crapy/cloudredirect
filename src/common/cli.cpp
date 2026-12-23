// CLI mode implementation for cloud_redirect
// Enables the DLL/so to be invoked directly for provider management

#include "cli.h"
#include "legacy_metadata_cleanup.h"
#include "cloud_storage.h"
#include "app_state.h"
#include "local_storage.h"
#include "pending_ops_journal.h"
#include "cloud_provider.h"
#include "file_util.h"
#include "json.h"
#include "log.h"
#include "save_snapshots.h"
#include "google_drive_provider.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <unordered_set>

#ifdef _WIN32
#include <Windows.h>
#include <Shlobj.h>
#include <TlHelp32.h>
#else
#include <unistd.h>
#include <pwd.h>
#include "xdg.h"
#endif

namespace CloudRedirectCli {

// A CLI can dlclose the native library immediately after RunCli returns. Stop
// workers while all static state is still alive, including exceptional exits.
// Normal paths retain their original explicit shutdown point through Finish().
class CloudStorageCliGuard {
public:
    CloudStorageCliGuard() = default;
    CloudStorageCliGuard(const CloudStorageCliGuard&) = delete;
    CloudStorageCliGuard& operator=(const CloudStorageCliGuard&) = delete;
    ~CloudStorageCliGuard() noexcept {
        try { Finish(); }
        catch (...) { std::fputs("CloudRedirect CLI cleanup failed.\n", stderr); }
    }
    void Finish() {
        if (!active_) return;
        active_ = false;
        CloudStorage::Shutdown();
    }
private:
    bool active_ = true;
};

static std::string GetConfigDir() {
#ifdef _WIN32
    wchar_t* appDataPath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appDataPath))) {
        int len = WideCharToMultiByte(CP_UTF8, 0, appDataPath, -1, nullptr, 0, nullptr, nullptr);
        std::string result(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, appDataPath, -1, result.data(), len, nullptr, nullptr);
        CoTaskMemFree(appDataPath);
        return result + "\\CloudRedirect\\";
    }
    return "";
#else
    return XdgConfigHome() + "/CloudRedirect/";
#endif
}

static std::string GetTokenPath(const std::string& provider) {
    std::string configDir = GetConfigDir();
    if (configDir.empty()) return "";

    std::string configJson;
    std::string configPath = configDir + "config.json";
    FILE* f = fopen(configPath.c_str(), "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long len = ftell(f);
        if (len >= 0) {
            rewind(f);
            configJson.resize((size_t)len);
            size_t read = fread(configJson.data(), 1, (size_t)len, f);
            configJson.resize(read);
        }
        fclose(f);
    }

    return ResolveProviderTokenPath(configDir, configJson, provider);
}

static std::string NormalizeCloudRoot(std::string cloudRoot) {
    if (cloudRoot.empty()) return cloudRoot;
#ifdef _WIN32
    if (cloudRoot.back() != '\\' && cloudRoot.back() != '/') cloudRoot += '\\';
#else
    if (cloudRoot.back() != '/') cloudRoot += '/';
#endif
    return cloudRoot;
}

static std::string JsonEscape(const std::string& s) {
    std::ostringstream out;
    for (char c : s) {
        switch (c) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default: out << c;
        }
    }
    return out.str();
}

static std::string JsonObject(const std::vector<std::pair<std::string, std::string>>& fields) {
    std::ostringstream out;
    out << "{";
    bool first = true;
    for (const auto& [key, value] : fields) {
        if (!first) out << ",";
        out << "\"" << key << "\":" << value;
        first = false;
    }
    out << "}";
    return out.str();
}

// initializer_list overload so existing call sites using brace lists keep
// working; forwards to the vector implementation.
static std::string JsonObject(std::initializer_list<std::pair<std::string, std::string>> fields) {
    return JsonObject(std::vector<std::pair<std::string, std::string>>(fields));
}

static std::string JsonString(const std::string& s) {
    return "\"" + JsonEscape(s) + "\"";
}

static std::string JsonBool(bool b) {
    return b ? "true" : "false";
}

static std::string JsonInt(int64_t n) {
    return std::to_string(n);
}

static std::string JsonError(const std::string& message) {
    return JsonObject({{"success", JsonBool(false)}, {"error", JsonString(message)}});
}

static std::string JsonSuccess() {
    return JsonObject({{"success", JsonBool(true)}});
}

std::string CmdAuthStatus(const std::string& provider) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonObject({
            {"authenticated", JsonBool(false)},
            {"error", JsonString("Failed to initialize provider")}
        });
    }
    
    bool authenticated = prov->IsAuthenticated();
    prov->Shutdown();
    
    return JsonObject({
        {"authenticated", JsonBool(authenticated)},
        {"token_path", JsonString(tokenPath)}
    });
}

std::string CmdListRemoteApps(const std::string& provider, const std::string& accountId) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    // List app folders first, then per-app stats (avoids heavy recursive listing).
    std::string prefix = accountId + "/";
    std::vector<std::string> appIds;
    if (!prov->ListSubfoldersChecked(prefix, appIds)) {
        prov->Shutdown();
        return JsonError("Failed to list apps for account " + accountId);
    }
    std::map<std::string, std::pair<int, uint64_t>> appStats; // appId -> (count, totalSize)
    for (const auto& appId : appIds) {
        if (appId.empty()) continue;

        std::vector<ICloudProvider::FileInfo> files;
        if (!prov->ListChecked(prefix + appId + "/", files)) {
            prov->Shutdown();
            return JsonError("Failed to list remote app " + appId);
        }

        auto& stats = appStats[appId];
        for (const auto& f : files) {
            stats.first++;
            stats.second += f.size;
        }
    }
    prov->Shutdown();
    
    // Build JSON array
    std::ostringstream apps;
    apps << "[";
    bool first = true;
    for (const auto& [appId, stats] : appStats) {
        if (!first) apps << ",";
        apps << JsonObject({
            {"app_id", JsonString(appId)},
            {"file_count", JsonInt(stats.first)},
            {"total_size", JsonInt(static_cast<int64_t>(stats.second))}
        });
        first = false;
    }
    apps << "]";
    
    return JsonObject({
        {"success", JsonBool(true)},
        {"apps", apps.str()}
    });
}

std::string CmdListRemoteAppIds(const std::string& provider, const std::string& accountId) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }
    
    std::string prefix = accountId + "/";
    std::vector<std::string> folders;
    if (!prov->ListSubfoldersChecked(prefix, folders)) {
        prov->Shutdown();
        return JsonError("Failed to list apps for account " + accountId);
    }
    prov->Shutdown();
    
    // Build JSON array of app IDs
    std::ostringstream ids;
    ids << "[";
    bool first = true;
    for (const auto& name : folders) {
        if (!first) ids << ",";
        ids << JsonString(name);
        first = false;
    }
    ids << "]";
    
    return JsonObject({
        {"success", JsonBool(true)},
        {"app_ids", ids.str()}
    });
}

std::string CmdListRemoteAppFiles(const std::string& provider, const std::string& accountId, const std::string& appId) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string prefix = accountId + "/" + appId + "/";
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    if (!prov->ListChecked(prefix, files, &complete)) {
        prov->Shutdown();
        return JsonObject({
            {"success", JsonBool(false)},
            {"complete", JsonBool(false)},
            {"error", JsonString("Failed to list remote app files")},
            {"files", "[]"}
        });
    }
    prov->Shutdown();

    std::ostringstream out;
    out << "[";
    bool first = true;
    for (const auto& f : files) {
        if (!first) out << ",";
        out << JsonObject({
            {"path", JsonString(f.path)},
            {"size", JsonInt(static_cast<int64_t>(f.size))},
            {"modified_time", JsonInt(static_cast<int64_t>(f.modifiedTime))}
        });
        first = false;
    }
    out << "]";

    return JsonObject({
        {"success", JsonBool(true)},
        {"complete", JsonBool(complete)},
        {"files", out.str()}
    });
}

std::string CmdDeleteRemoteApp(const std::string& provider, const std::string& accountId, const std::string& appId) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }
    
    // List all files under accountId/appId/ and delete them
    std::string prefix = accountId + "/" + appId + "/";
    auto files = prov->List(prefix);
    
    int deleted = 0;
    int failed = 0;
    for (const auto& f : files) {
        if (prov->Remove(f.path)) {
            deleted++;
        } else {
            failed++;
        }
    }
    
    prov->Shutdown();
    
    return JsonObject({
        {"success", JsonBool(failed == 0)},
        {"deleted", JsonInt(deleted)},
        {"failed", JsonInt(failed)}
    });
}

std::string CmdListBlobs(const std::string& provider, const std::string& accountId, const std::string& appId) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }
    
    std::string prefix = accountId + "/" + appId + "/blobs/";
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    if (!prov->ListChecked(prefix, files, &complete)) {
        prov->Shutdown();
        return JsonObject({
            {"success", JsonBool(false)},
            {"complete", JsonBool(false)},
            {"error", JsonString("Failed to list blobs")},
            {"blobs", "[]"}
        });
    }
    prov->Shutdown();
    
    // Extract just the blob filenames (not full paths)
    std::ostringstream blobs;
    blobs << "[";
    bool first = true;
    for (const auto& f : files) {
        if (f.path.back() == '/') continue;

        std::string filename;
        if (f.path.size() > prefix.size()) {
            filename = f.path.substr(prefix.size());
            if (filename.find('/') != std::string::npos) continue;
        } else {
            continue;
        }
        
        if (!first) blobs << ",";
        blobs << JsonString(filename);
        first = false;
    }
    blobs << "]";
    
    return JsonObject({
        {"success", JsonBool(true)},
        {"complete", JsonBool(complete)},
        {"blobs", blobs.str()}
    });
}

// Search cloud for all stats.json files; returns JSON array of {account_id, app_id, content}.
std::string CmdListAllStats(const std::string& provider) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    bool supported = false;
    auto hits = prov->SearchByName("stats.json", &supported);

    if (!supported) {
        // Providers without server-side search (S3/R2/local): enumerate the
        // bucket and fetch every stats.json ourselves.
        const std::string suffix = "/stats.json";
        for (const auto& f : prov->List("")) {
            if (f.path.size() < suffix.size() ||
                f.path.compare(f.path.size() - suffix.size(), suffix.size(), suffix) != 0)
                continue;
            ICloudProvider::SearchHit hit;
            hit.path = f.path;
            if (prov->Download(f.path, hit.content))
                hits.push_back(std::move(hit));
        }
    }

    prov->Shutdown();

    const std::string accountScope = "0";
    std::unordered_set<std::string> seen;  // "<account>/<app>"
    std::ostringstream apps;
    apps << "[";
    bool first = true;

    auto emit = [&](const std::string& accountId, const std::string& appId,
                    const std::string& content) {
        if (!seen.insert(accountId + "/" + appId).second) return;
        if (!first) apps << ",";
        apps << JsonObject({
            {"account_id", JsonString(accountId)},
            {"app_id", JsonString(appId)},
            {"content", JsonString(content)}
        });
        first = false;
    };

    // Pass 1: account-scope blobs first so they win de-dup over legacy files.
    // Pass 2: legacy per-app blobs for un-migrated apps.
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& h : hits) {
            // h.path is "<accountId>/<appId>/stats.json".
            size_t s1 = h.path.find('/');
            if (s1 == std::string::npos) continue;
            size_t s2 = h.path.find('/', s1 + 1);
            if (s2 == std::string::npos) continue;
            std::string accountId = h.path.substr(0, s1);
            std::string appId = h.path.substr(s1 + 1, s2 - s1 - 1);
            bool isAccountBlob = (appId == accountScope);
            if (isAccountBlob != (pass == 0)) continue;
            std::string content(
                reinterpret_cast<const char*>(h.content.data()), h.content.size());

            if (isAccountBlob) {
                // {"<appId>": {stats...}} -> one entry per app.
                Json::Value root = Json::Parse(content);
                if (root.type != Json::Type::Object) continue;
                for (const auto& [appIdStr, appVal] : root.objVal) {
                    if (appIdStr == accountScope) continue;
                    emit(accountId, appIdStr, Json::Stringify(appVal));
                }
            } else {
                emit(accountId, appId, content);
            }
        }
    }
    apps << "]";
    return std::string("{\"success\":true,\"apps\":") + apps.str() + "}";
}

std::string CmdDownloadBlob(const std::string& provider, const std::string& accountId,
                            const std::string& appId, const std::string& blobName) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string path = accountId + "/" + appId + "/" + blobName;
    std::vector<uint8_t> data;
    bool ok = prov->Download(path, data);
    prov->Shutdown();

    if (!ok) {
        return JsonObject({
            {"success", JsonBool(false)},
            {"found", JsonBool(false)},
            {"error", JsonString("Blob not found")}
        });
    }

    std::string content(reinterpret_cast<const char*>(data.data()), data.size());
    // SHA-1 and size of the exact bytes, for checking binary saves (the content
    // string can't carry arbitrary bytes through JSON reliably).
    static const char* kHex = "0123456789abcdef";
    std::string shaHex;
    for (uint8_t b : FileUtil::SHA1(data.data(), data.size())) { shaHex += kHex[b >> 4]; shaHex += kHex[b & 15]; }
    return JsonObject({
        {"success", JsonBool(true)},
        {"found", JsonBool(true)},
        {"sha1", JsonString(shaHex)},
        {"size", std::to_string(data.size())},
        {"content", JsonString(content)}
    });
}

std::string CmdDeleteBlobs(const std::string& provider, const std::string& accountId, const std::string& appId,
                           const std::vector<std::string>& blobNames) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }
    
    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }
    
    std::string blobDir = accountId + "/" + appId + "/blobs/";
    int deleted = 0;
    int failed = 0;
    std::ostringstream failedNames;
    failedNames << "[";
    bool firstFailed = true;
    
    for (const auto& name : blobNames) {
        if (name.find('/') != std::string::npos || 
            name.find('\\') != std::string::npos ||
            name == ".." || name == ".") {
            failed++;
            if (!firstFailed) failedNames << ",";
            failedNames << JsonString(name);
            firstFailed = false;
            continue;
        }
        
        std::string path = blobDir + name;
        if (prov->Remove(path)) {
            deleted++;
        } else {
            deleted++; // idempotent: treat absent as success
        }
    }
    failedNames << "]";
    
    prov->Shutdown();
    
    return JsonObject({
        {"success", JsonBool(failed == 0)},
        {"deleted", JsonInt(deleted)},
        {"failed", JsonInt(failed)},
        {"failed_names", failedNames.str()}
    });
}

std::string CmdSyncRemoteApp(const std::string& provider, const std::string& accountId, const std::string& appId,
                             const std::string& cloudRootArg) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    uint32_t parsedAccountId = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    uint32_t parsedAppId = static_cast<uint32_t>(std::strtoul(appId.c_str(), nullptr, 10));
    if (parsedAccountId == 0 || parsedAppId == 0) {
        return JsonError("Invalid account_id or app_id");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) {
        prov->Shutdown();
        return JsonError("cloud_root is required");
    }
    std::string storageRoot = cloudRoot + "storage/";
#ifdef _WIN32
    for (auto& c : storageRoot) { if (c == '/') c = '\\'; }
#endif

    LocalStorage::Init(storageRoot);
    LocalMetadataStore::Init(storageRoot);
    LocalStorage::InitApp(parsedAccountId, parsedAppId);
    LocalMetadataStore::InitApp(parsedAccountId, parsedAppId);
    PendingOpsJournal::Init(storageRoot);
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    bool hadNewer = CloudStorage::SyncFromCloud(parsedAccountId, parsedAppId);
    bool drained = CloudWorkQueue::DrainQueueForApp(parsedAccountId, parsedAppId);
    uint64_t localCN = LocalStorage::GetChangeNumber(parsedAccountId, parsedAppId);
    auto localFiles = LocalStorage::GetFileList(parsedAccountId, parsedAppId);
    auto rootTokens = LocalMetadataStore::LoadRootTokens(parsedAccountId, parsedAppId);
    auto fileTokens = LocalMetadataStore::LoadFileTokens(parsedAccountId, parsedAppId);

    cloudSession.Finish();

    return JsonObject({
        {"success", JsonBool(drained)},
        {"had_newer", JsonBool(hadNewer)},
        {"drained", JsonBool(drained)},
        {"local_cn", JsonInt(static_cast<int64_t>(localCN))},
        {"local_file_count", JsonInt(static_cast<int64_t>(localFiles.size()))},
        {"root_token_count", JsonInt(static_cast<int64_t>(rootTokens.size()))},
        {"file_token_count", JsonInt(static_cast<int64_t>(fileTokens.size()))}
    });
}

std::string CmdSyncAllRemoteApps(const std::string& provider, const std::string& accountId,
                                 const std::string& cloudRootArg) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    uint32_t parsedAccountId = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    if (parsedAccountId == 0) {
        return JsonError("Invalid account_id");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) {
        prov->Shutdown();
        return JsonError("cloud_root is required");
    }
    std::string storageRoot = cloudRoot + "storage/";
#ifdef _WIN32
    for (auto& c : storageRoot) { if (c == '/') c = '\\'; }
#endif

    LocalStorage::Init(storageRoot);
    LocalMetadataStore::Init(storageRoot);
    PendingOpsJournal::Init(storageRoot);
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    auto syncedApps = CloudStorage::SyncAllFromCloud(parsedAccountId);
    CloudWorkQueue::DrainQueue();
    cloudSession.Finish();

    std::ostringstream apps;
    apps << "[";
    bool first = true;
    for (uint32_t id : syncedApps) {
        if (!first) apps << ",";
        apps << JsonInt(id);
        first = false;
    }
    apps << "]";

    return JsonObject({
        {"success", JsonBool(true)},
        {"synced_apps", apps.str()},
        {"count", JsonInt(static_cast<int64_t>(syncedApps.size()))}
    });
}

std::string CmdPruneLocalLegacyMetadata(const std::string& cloudRootArg) {
    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) {
        return JsonError("cloud_root is required");
    }

    auto stats = LegacyMetadataCleanup::PruneLocalLegacyAppMetadata(cloudRoot);
    return JsonObject({
        {"success", JsonBool(stats.errors == 0)},
        {"files_removed", JsonInt(stats.filesRemoved)},
        {"dirs_removed", JsonInt(stats.dirsRemoved)},
        {"errors", JsonInt(stats.errors)}
    });
}

std::string CmdPublishFullManifest(const std::string& provider, const std::string& accountId, const std::string& appId,
                                   const std::string& cloudRootArg) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    uint32_t parsedAccountId = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    uint32_t parsedAppId = static_cast<uint32_t>(std::strtoul(appId.c_str(), nullptr, 10));
    if (parsedAccountId == 0 || parsedAppId == 0) {
        return JsonError("Invalid account_id or app_id");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) {
        prov->Shutdown();
        return JsonError("cloud_root is required");
    }
    std::string storageRoot = cloudRoot + "storage/";
#ifdef _WIN32
    for (auto& c : storageRoot) { if (c == '/') c = '\\'; }
#endif

    LocalStorage::Init(storageRoot);
    LocalMetadataStore::Init(storageRoot);
    LocalStorage::InitApp(parsedAccountId, parsedAppId);
    LocalMetadataStore::InitApp(parsedAccountId, parsedAppId);
    PendingOpsJournal::Init(storageRoot);
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    bool complete = false;
    CloudStorage::Manifest localManifest =
        CloudStorage::BuildManifestFromLocalBlobs(parsedAccountId, parsedAppId, &complete);
    if (!complete || !LocalStorage::IsChangeNumberKnown(parsedAccountId, parsedAppId)) {
        // Other devices would delete the files that are left out.
        cloudSession.Finish();
        return JsonError("Some of this device's save files are in use right now; try again");
    }
    CloudStorage::CloudAppState state;
    state.cn = LocalStorage::GetChangeNumber(parsedAccountId, parsedAppId);
    for (const auto& [name, me] : localManifest) {
        CloudStorage::FileEntry fe;
        fe.sha = me.sha;
        fe.timestamp = me.timestamp;
        fe.size = me.size;
        state.files[name] = std::move(fe);
    }
    bool manifestOk = CloudStorage::PublishCloudState(parsedAccountId, parsedAppId, state);
    bool cnOk = manifestOk;  // CN is included in state file
    bool drained = CloudWorkQueue::DrainQueueForApp(parsedAccountId, parsedAppId);

    cloudSession.Finish();

    return JsonObject({
        {"success", JsonBool(manifestOk && cnOk && drained)},
        {"manifest_published", JsonBool(manifestOk)},
        {"cn_published", JsonBool(cnOk)},
        {"drained", JsonBool(drained)}
    });
}

static std::string ReadSyncPath() {
    std::string configDir = GetConfigDir();
    if (configDir.empty()) return "";

    FILE* f = fopen((configDir + "config.json").c_str(), "rb");
    if (!f) return "";
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    if (len <= 0) { fclose(f); return ""; }
    rewind(f);
    std::string json((size_t)len, '\0');
    json.resize(fread(json.data(), 1, (size_t)len, f));
    fclose(f);

    Json::Value root = Json::Parse(json);
    if (root.type == Json::Type::Object && root.has("sync_path") &&
        root["sync_path"].type == Json::Type::String)
        return root["sync_path"].str();
    return "";
}

static std::string FindInterceptStorageRoot() {
    std::string configDir = GetConfigDir();
    if (!configDir.empty()) {
        std::string configStorage = configDir + "storage";
        std::error_code ec;
        if (std::filesystem::is_directory(FileUtil::Utf8ToPath(configStorage), ec))
            return configStorage;
    }

#ifdef _WIN32
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        char buf[512] = {};
        DWORD bufSize = sizeof(buf) - 1;
        DWORD type = 0;
        if (RegQueryValueExA(hKey, "SteamPath", nullptr, &type, (LPBYTE)buf, &bufSize) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            RegCloseKey(hKey);
            std::string steamPath(buf);
            for (char& c : steamPath) { if (c == '/') c = '\\'; }
            if (!steamPath.empty() && steamPath.back() != '\\') steamPath += '\\';
            return steamPath + "cloud_redirect\\storage";
        }
        RegCloseKey(hKey);
    }
#else
    const char* home = getenv("HOME");
    if (home) {
        std::string paths[] = {
            std::string(home) + "/.steam/steam/cloud_redirect/storage",
            std::string(home) + "/.local/share/Steam/cloud_redirect/storage",
        };
        namespace fs = std::filesystem;
        for (auto& p : paths) {
            std::error_code ec;
            if (fs::is_directory(FileUtil::Utf8ToPath(p), ec)) return p;
        }
    }
#endif
    return "";
}

static std::string FindStorageRoot(const std::string& provider) {
    if (provider == "folder" || provider == "local") {
        std::string sp = ReadSyncPath();
        if (!sp.empty()) return sp;
    }
    return FindInterceptStorageRoot();
}

static std::vector<std::string> DiscoverAccountIds(const std::string& provider) {
    std::string storageRoot = FindStorageRoot(provider);
    fprintf(stderr, "[scan] provider=%s storage root=%s\n",
            provider.c_str(), storageRoot.empty() ? "(none)" : storageRoot.c_str());
    if (storageRoot.empty()) return {};

    std::vector<std::string> accounts;
    try {
        namespace fs = std::filesystem;
        for (auto& entry : fs::directory_iterator(FileUtil::Utf8ToPath(storageRoot))) {
            if (!entry.is_directory()) continue;
            std::string name = FileUtil::PathToUtf8(entry.path().filename());
            if (name.empty() || name == "0" || name == "stats") continue;
            // Verify it looks like a numeric account ID.
            bool numeric = true;
            for (char c : name) { if (c < '0' || c > '9') { numeric = false; break; } }
            if (numeric) accounts.push_back(name);
        }
    } catch (...) {}

    std::sort(accounts.begin(), accounts.end());
    fprintf(stderr, "[scan] discovered %zu account(s)\n", accounts.size());
    return accounts;
}

static bool ListAllFiles(ICloudProvider* prov,
                         const std::string& provider,
                         std::vector<ICloudProvider::FileInfo>& outFiles,
                         bool& outComplete,
                         const std::function<void(const std::string& phase,
                                                  const std::string& message,
                                                  int64_t done, int64_t total,
                                                  int64_t found)>& onStatus) {
    outFiles.clear();
    outComplete = false;

    // Try flat listing first (works for R2).
    if (onStatus) onStatus("scanning", "Scanning cloud storage...", -1, -1, -1);
    if (prov->ListChecked("", outFiles, &outComplete)) {
        if (onStatus)
            onStatus("scanning", "Found " + std::to_string(outFiles.size()) + " item(s)",
                     -1, -1, static_cast<int64_t>(outFiles.size()));
        return true;
    }

    // Flat listing failed — fall back to per-account enumeration.
    if (onStatus) onStatus("discovering", "Discovering accounts...", -1, -1, -1);
    auto accountIds = DiscoverAccountIds(provider);
    if (accountIds.empty()) return false;

    int64_t acctTotal = static_cast<int64_t>(accountIds.size());
    if (onStatus)
        onStatus("discovering", "Found " + std::to_string(acctTotal) + " account(s)",
                 0, acctTotal, 0);

    outComplete = true;
    int64_t acctDone = 0;
    for (const auto& acct : accountIds) {
        acctDone++;
        if (onStatus)
            onStatus("scanning",
                     "Scanning account " + std::to_string(acctDone) + " of " +
                         std::to_string(acctTotal) + "...",
                     acctDone, acctTotal, static_cast<int64_t>(outFiles.size()));

        std::vector<ICloudProvider::FileInfo> acctFiles;
        bool acctComplete = false;
        if (!prov->ListChecked(acct + "/", acctFiles, &acctComplete)) {
            return false;
        }
        if (!acctComplete) outComplete = false;
        for (auto& fi : acctFiles) {
            outFiles.push_back(std::move(fi));
        }

        if (onStatus)
            onStatus("scanning",
                     "Found " + std::to_string(outFiles.size()) + " file(s) so far",
                     acctDone, acctTotal, static_cast<int64_t>(outFiles.size()));
    }
    return true;
}

std::string CmdScanAll(const std::string& provider) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }
    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    // Discover accounts from local storage.
    auto accountIds = DiscoverAccountIds(provider);
    if (accountIds.empty()) {
        prov->Shutdown();
        return JsonError("No accounts found in local storage");
    }

    // For each account, list app folder names (shallow — no file enumeration).
    std::ostringstream out;
    out << "[";
    bool firstApp = true;
    for (const auto& acct : accountIds) {
        std::vector<std::string> appIds;
        if (!prov->ListSubfoldersChecked(acct + "/", appIds)) {
            prov->Shutdown();
            return JsonError("Failed to list apps for account " + acct);
        }
        for (const auto& appId : appIds) {
            if (appId.empty() || appId == "0") continue;
            if (!firstApp) out << ",";
            out << JsonObject({
                {"account_id", JsonString(acct)},
                {"app_id", JsonString(appId)}
            });
            firstApp = false;
        }
    }
    out << "]";

    prov->Shutdown();

    return JsonObject({
        {"success", JsonBool(true)},
        {"apps", out.str()}
    });
}

int CmdMigrate(const std::string& srcProvider, const std::string& dstProvider) {
    // Flush each progress line immediately so the UI can parse in real-time.
    auto emitLine = [](const std::string& json) {
        printf("%s\n", json.c_str());
        fflush(stdout);
    };

    // Resolve token paths for both providers.
    std::string srcTokenPath = GetTokenPath(srcProvider);
    if (srcTokenPath.empty()) {
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Cannot determine config directory for source provider")}}));
        return 1;
    }
    std::string dstTokenPath = GetTokenPath(dstProvider);
    if (dstTokenPath.empty()) {
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Cannot determine config directory for dest provider")}}));
        return 1;
    }

    auto emitStatus = [&emitLine](const std::string& phase, const std::string& message,
                                  int64_t done, int64_t total, int64_t found) {
        std::vector<std::pair<std::string, std::string>> obj = {
            {"type", JsonString("status")},
            {"phase", JsonString(phase)},
            {"message", JsonString(message)},
        };
        if (done >= 0) obj.push_back({"done", JsonInt(done)});
        if (total >= 0) obj.push_back({"total", JsonInt(total)});
        if (found >= 0) obj.push_back({"found", JsonInt(found)});
        emitLine(JsonObject(obj));
    };

    emitStatus("authenticating", "Connecting to " + srcProvider + "...", -1, -1, -1);

    // Create and init source provider.
    auto src = CreateCloudProvider(srcProvider);
    if (!src) {
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Unknown source provider: " + srcProvider)}}));
        return 1;
    }
    if (!src->Init(srcTokenPath)) {
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Failed to initialize source provider")}}));
        return 1;
    }
    if (!src->IsAuthenticated()) {
        src->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Source provider not authenticated")}}));
        return 1;
    }

    emitStatus("authenticating", "Connecting to " + dstProvider + "...", -1, -1, -1);

    // Create and init dest provider.
    auto dst = CreateCloudProvider(dstProvider);
    if (!dst) {
        src->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Unknown dest provider: " + dstProvider)}}));
        return 1;
    }
    if (!dst->Init(dstTokenPath)) {
        src->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Failed to initialize dest provider")}}));
        return 1;
    }
    if (!dst->IsAuthenticated()) {
        src->Shutdown();
        dst->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Dest provider not authenticated")}}));
        return 1;
    }

    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    if (!ListAllFiles(src.get(), srcProvider, files, complete, emitStatus)) {
        src->Shutdown();
        dst->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Failed to list source files")}}));
        return 1;
    }
    if (!complete) {
        src->Shutdown();
        dst->Shutdown();
        emitLine(JsonObject({{"type", JsonString("error")},
                             {"message", JsonString("Source listing incomplete — aborting to avoid partial migration")}}));
        return 1;
    }

    // Filter out directory markers (trailing slash) — only real files.
    std::vector<ICloudProvider::FileInfo> realFiles;
    realFiles.reserve(files.size());
    for (auto& f : files) {
        if (!f.path.empty() && f.path.back() != '/') {
            realFiles.push_back(std::move(f));
        }
    }

    int64_t total = static_cast<int64_t>(realFiles.size());
    emitLine(JsonObject({{"type", JsonString("start")}, {"total", JsonInt(total)}}));

    int64_t done = 0;
    int64_t migrated = 0;
    int64_t skipped = 0;
    int64_t failed = 0;
    uint64_t totalBytes = 0;

    enum class Outcome { Migrated, Skipped, Failed };
    // Copies one file unless the destination already has it.
    auto copyOne = [&](const ICloudProvider::FileInfo& f, std::string& failMessage,
                       uint64_t& bytes) -> Outcome {
        auto exists = dst->CheckExists(f.path);
        for (int retry = 0; exists == ICloudProvider::ExistsStatus::Error && retry < 3; retry++) {
            exists = dst->CheckExists(f.path);
        }
        if (exists == ICloudProvider::ExistsStatus::Exists) return Outcome::Skipped;
        if (exists == ICloudProvider::ExistsStatus::Error) {
            failMessage = "Existence check failed";
            return Outcome::Failed;
        }
        std::vector<uint8_t> data;
        if (!src->Download(f.path, data)) {
            failMessage = "Download failed";
            return Outcome::Failed;
        }
        if (!dst->Upload(f.path, data.data(), data.size())) {
            failMessage = "Upload failed";
            return Outcome::Failed;
        }
        bytes = data.size();
        return Outcome::Migrated;
    };
    auto emitFile = [&](Outcome outcome, const ICloudProvider::FileInfo& f, int64_t doneNow,
                        const std::string& failMessage, uint64_t bytes) {
        if (outcome == Outcome::Skipped) {
            emitLine(JsonObject({{"type", JsonString("skip")},
                                 {"file", JsonString(f.path)},
                                 {"done", JsonInt(doneNow)},
                                 {"total", JsonInt(total)},
                                 {"reason", JsonString("exists")}}));
        } else if (outcome == Outcome::Failed) {
            emitLine(JsonObject({{"type", JsonString("error")},
                                 {"file", JsonString(f.path)},
                                 {"done", JsonInt(doneNow)},
                                 {"total", JsonInt(total)},
                                 {"message", JsonString(failMessage)}}));
        } else {
            emitLine(JsonObject({{"type", JsonString("progress")},
                                 {"file", JsonString(f.path)},
                                 {"done", JsonInt(doneNow)},
                                 {"total", JsonInt(total)},
                                 {"bytes", JsonInt(static_cast<int64_t>(bytes))}}));
        }
    };

    std::vector<size_t> failedIdx;
    for (size_t i = 0; i < realFiles.size(); ++i) {
        done++;
        std::string failMessage;
        uint64_t bytes = 0;
        Outcome outcome = copyOne(realFiles[i], failMessage, bytes);
        if (outcome == Outcome::Skipped) skipped++;
        else if (outcome == Outcome::Failed) { failed++; failedIdx.push_back(i); }
        else { migrated++; totalBytes += bytes; }
        emitFile(outcome, realFiles[i], done, failMessage, bytes);
    }

    // A failed file is usually a provider's rate limit (Google Drive rejects
    // calls for the rest of a minute once its per-minute quota is spent), not
    // a lasting fault: wait out the window and try those files again. The
    // "complete" line carries the corrected totals.
    static constexpr int kRetryPasses = 2;
    static constexpr int kRetryWaitSeconds = 65;
    for (int pass = 1; pass <= kRetryPasses && !failedIdx.empty(); ++pass) {
        emitStatus("retrying",
                   "Retrying " + std::to_string(failedIdx.size()) + " failed file(s) in " +
                       std::to_string(kRetryWaitSeconds) + " s (pass " + std::to_string(pass) +
                       " of " + std::to_string(kRetryPasses) + ")...",
                   -1, -1, -1);
        for (int s = 0; s < kRetryWaitSeconds && !CloudProviderStop::Requested(); ++s)
            std::this_thread::sleep_for(std::chrono::seconds(1));

        std::vector<size_t> stillFailed;
        for (size_t idx : failedIdx) {
            std::string failMessage;
            uint64_t bytes = 0;
            Outcome outcome = copyOne(realFiles[idx], failMessage, bytes);
            if (outcome == Outcome::Failed) {
                stillFailed.push_back(idx);
                emitStatus("retrying", "Still failing: " + realFiles[idx].path + " (" +
                                           failMessage + ")", -1, -1, -1);
                continue;
            }
            failed--;
            if (outcome == Outcome::Skipped) skipped++;
            else { migrated++; totalBytes += bytes; }
            emitFile(outcome, realFiles[idx], total, failMessage, bytes);
        }
        failedIdx.swap(stillFailed);
    }

    src->Shutdown();
    dst->Shutdown();

    emitLine(JsonObject({{"type", JsonString("complete")},
                         {"migrated", JsonInt(migrated)},
                         {"skipped", JsonInt(skipped)},
                         {"failed", JsonInt(failed)},
                         {"total_bytes", JsonInt(static_cast<int64_t>(totalBytes))}}));

    return (failed == 0) ? 0 : 1;
}

std::string CmdGcBlobs(const std::string& provider, const std::string& accountId, const std::string& appId,
                       const std::string& cloudRootArg) {
    std::string tokenPath = GetTokenPath(provider);
    if (tokenPath.empty()) {
        return JsonError("Cannot determine config directory");
    }

    uint32_t parsedAccountId = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    uint32_t parsedAppId = static_cast<uint32_t>(std::strtoul(appId.c_str(), nullptr, 10));
    if (parsedAccountId == 0 || parsedAppId == 0) {
        return JsonError("Invalid account_id or app_id");
    }

    auto prov = CreateCloudProvider(provider);
    if (!prov) {
        return JsonError("Unknown provider: " + provider);
    }

    if (!prov->Init(tokenPath)) {
        return JsonError("Failed to initialize provider");
    }

    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        return JsonError("Not authenticated");
    }

    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) {
        prov->Shutdown();
        return JsonError("cloud_root is required");
    }
    std::string storageRoot = cloudRoot + "storage/";
#ifdef _WIN32
    for (auto& c : storageRoot) { if (c == '/') c = '\\'; }
#endif

    LocalStorage::Init(storageRoot);
    LocalMetadataStore::Init(storageRoot);
    LocalStorage::InitApp(parsedAccountId, parsedAppId);
    LocalMetadataStore::InitApp(parsedAccountId, parsedAppId);
    PendingOpsJournal::Init(storageRoot);
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    int result = CloudStorage::GarbageCollectBlobs(parsedAccountId, parsedAppId);

    cloudSession.Finish();

    return JsonObject({
        {"success", JsonBool(result >= 0)},
        {"blobs_deleted", JsonInt(static_cast<int64_t>(result >= 0 ? result : 0))},
        {"error", result < 0 ? JsonString("GC failed: listing incomplete or provider unavailable") : JsonString("")}
    });
}

// ---- Save snapshots --------------------------------------------------------

namespace {

Json::Value JBool(bool b) {
    Json::Value v;
    v.type = Json::Type::Bool;
    v.boolVal = b;
    return v;
}

Json::Value JNum(uint64_t n) { return Json::Number(static_cast<double>(n)); }

Json::Value JStrings(const std::vector<std::string>& items) {
    Json::Value arr = Json::Array();
    for (const auto& s : items) arr.arrVal.push_back(Json::String(s));
    return arr;
}

std::string SnapshotError(const std::string& message, const std::string& code) {
    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(false);
    out.objVal["error"] = Json::String(message);
    if (!code.empty()) out.objVal["error_code"] = Json::String(code);
    return Json::Stringify(out);
}

std::string ReadConfigJson() {
    std::string configDir = GetConfigDir();
    if (configDir.empty()) return "";
    std::ifstream f(FileUtil::Utf8ToPath(configDir + "config.json"), std::ios::binary);
    if (!f) return "";
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

int ReadSnapshotKeep() {
    Json::Value cfg = Json::Parse(ReadConfigJson());
    if (cfg.type == Json::Type::Object && cfg["snapshot_keep"].type == Json::Type::Number)
        return static_cast<int>(cfg["snapshot_keep"].integer());
    return -1;
}

// A restore must not run under a live Steam: its in-memory manifest and change
// number caches would overwrite the restored state at the next upload.
bool IsSteamRunning() {
#ifdef _WIN32
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, L"steam.exe") == 0;
    CloseHandle(snap);
    return found;
#else
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string pid = it->path().filename().string();
        if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) continue;
        std::ifstream comm(it->path() / "comm");
        std::string name;
        if (comm && std::getline(comm, name) && name == "steam") return true;
    }
    return false;
#endif
}

// "" / "local" = local-only (no provider). Otherwise an initialized,
// authenticated provider, or false with a user-facing error.
bool OpenCliProvider(const std::string& provider, std::unique_ptr<ICloudProvider>& out,
                     std::string& err) {
    out.reset();
    if (provider.empty() || provider == "local") return true;
    std::string initPath;
    if (provider == "folder") {
        Json::Value cfg = Json::Parse(ReadConfigJson());
        if (cfg.type == Json::Type::Object) {
            initPath = cfg["sync_path"].str();
            if (initPath.empty()) initPath = cfg["sync_folder_path"].str();
        }
        if (initPath.empty()) { err = "No sync folder is configured"; return false; }
    } else {
        initPath = GetTokenPath(provider);
        if (initPath.empty()) { err = "Cannot determine config directory"; return false; }
    }
    auto prov = CreateCloudProvider(provider);
    if (!prov) { err = "Unknown provider: " + provider; return false; }
    if (!prov->Init(initPath)) { err = "Couldn't connect to " + provider; return false; }
    if (!prov->IsAuthenticated()) {
        prov->Shutdown();
        err = "Not signed in to " + provider;
        return false;
    }
    out = std::move(prov);
    return true;
}

bool ParseAccountApp(const std::string& accountId, const std::string& appId,
                     uint32_t& outAccount, uint32_t& outApp) {
    outAccount = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    outApp = static_cast<uint32_t>(std::strtoul(appId.c_str(), nullptr, 10));
    return outAccount != 0 && outApp != 0;
}

// Local stores the snapshot code reads and writes (no provider, no threads).
std::string InitSnapshotLocal(const std::string& cloudRootArg, uint32_t accountId, uint32_t appId) {
    std::string cloudRoot = NormalizeCloudRoot(cloudRootArg);
    if (cloudRoot.empty()) return "";
    std::string storageRoot = cloudRoot + "storage/";
#ifdef _WIN32
    for (auto& c : storageRoot) { if (c == '/') c = '\\'; }
#endif
    LocalStorage::Init(storageRoot);
    LocalMetadataStore::Init(storageRoot);
    if (appId != 0) {
        LocalStorage::InitApp(accountId, appId);
        LocalMetadataStore::InitApp(accountId, appId);
    }
    PendingOpsJournal::Init(storageRoot);
    SaveSnapshots::Init(cloudRoot, ReadSnapshotKeep());
    return cloudRoot;
}

Json::Value SnapshotToCliJson(const SaveSnapshots::Snapshot& s) {
    Json::Value o = Json::Object();
    o.objVal["id"] = Json::String(s.id);
    o.objVal["created"] = JNum(s.createdUnix);
    o.objVal["cn"] = JNum(s.cn);
    o.objVal["kind"] = Json::String(SaveSnapshots::KindName(s.kind));
    o.objVal["label"] = Json::String(s.label);
    o.objVal["machine"] = Json::String(s.machine);
    o.objVal["file_count"] = JNum(s.files.size());
    o.objVal["total_size"] = JNum(s.TotalSize());
    std::vector<std::string> names;
    for (const auto& [name, ref] : s.files) names.push_back(name);
    std::sort(names.begin(), names.end());
    Json::Value files = Json::Array();
    for (const auto& name : names) {
        const auto& ref = s.files.at(name);
        Json::Value f = Json::Object();
        f.objVal["name"] = Json::String(name);
        f.objVal["size"] = JNum(ref.size);
        f.objVal["ts"] = JNum(ref.timestamp);
        files.arrVal.push_back(std::move(f));
    }
    o.objVal["files"] = std::move(files);
    return o;
}

} // namespace

std::string CmdSnapshotApps(const std::string& accountId, const std::string& cloudRoot) {
    uint32_t acct = static_cast<uint32_t>(std::strtoul(accountId.c_str(), nullptr, 10));
    if (acct == 0) return SnapshotError("Invalid account_id", "invalid_args");
    if (InitSnapshotLocal(cloudRoot, acct, 0).empty())
        return SnapshotError("cloud_root is required", "invalid_args");
    Json::Value apps = Json::Array();
    for (const auto& a : SaveSnapshots::ListApps(acct)) {
        Json::Value o = Json::Object();
        o.objVal["app_id"] = JNum(a.appId);
        o.objVal["count"] = JNum(a.count);
        o.objVal["latest_created"] = JNum(a.latestCreated);
        o.objVal["disk_bytes"] = JNum(a.diskBytes);
        apps.arrVal.push_back(std::move(o));
    }
    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(true);
    out.objVal["apps"] = std::move(apps);
    return Json::Stringify(out);
}

std::string CmdSnapshotList(const std::string& accountId, const std::string& appId,
                            const std::string& cloudRoot) {
    uint32_t acct = 0, app = 0;
    if (!ParseAccountApp(accountId, appId, acct, app))
        return SnapshotError("Invalid account_id or app_id", "invalid_args");
    if (InitSnapshotLocal(cloudRoot, acct, app).empty())
        return SnapshotError("cloud_root is required", "invalid_args");
    Json::Value list = Json::Array();
    for (const auto& s : SaveSnapshots::List(acct, app)) list.arrVal.push_back(SnapshotToCliJson(s));
    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(true);
    out.objVal["disk_bytes"] = JNum(SaveSnapshots::DiskBytes(acct, app));
    out.objVal["keep"] = Json::Number(SaveSnapshots::KeepAuto());
    out.objVal["snapshots"] = std::move(list);
    return Json::Stringify(out);
}

std::string CmdSnapshotCreate(const std::string& provider, const std::string& accountId,
                              const std::string& appId, const std::string& cloudRootArg,
                              const std::string& label) {
    uint32_t acct = 0, app = 0;
    if (!ParseAccountApp(accountId, appId, acct, app))
        return SnapshotError("Invalid account_id or app_id", "invalid_args");
    std::unique_ptr<ICloudProvider> prov;
    std::string err;
    if (!OpenCliProvider(provider, prov, err)) return SnapshotError(err, "cloud_unavailable");
    std::string cloudRoot = InitSnapshotLocal(cloudRootArg, acct, app);
    if (cloudRoot.empty()) {
        if (prov) prov->Shutdown();
        return SnapshotError("cloud_root is required", "invalid_args");
    }
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    auto mtx = SaveSnapshots::AppMutex(acct, app);
    std::lock_guard<std::mutex> lock(*mtx);
    const std::string snapLabel = label.empty() ? std::string("Manual") : label;
    SaveSnapshots::CaptureResult r;
    std::string source = "local";
    // The cloud copy is the current save unless this device has a newer commit.
    if (CloudStorage::IsCloudActive()) {
        auto fetched = CloudStorage::FetchCloudState(acct, app);
        if (fetched.status == CloudStorage::StateFetchStatus::Ok && !fetched.state.files.empty() &&
            fetched.state.cn >= LocalStorage::GetChangeNumber(acct, app)) {
            r = SaveSnapshots::CaptureCloudState(acct, app, fetched.state,
                                                 SaveSnapshots::Kind::Manual, snapLabel,
                                                 /*allowMissing=*/false,
                                                 /*skipIfSameAsNewest=*/false);
            if (r.ok) source = "cloud";
        }
    }
    if (!r.ok)
        r = SaveSnapshots::CaptureLocalCache(acct, app, SaveSnapshots::Kind::Manual, snapLabel,
                                             /*skipIfSameAsNewest=*/false);
    cloudSession.Finish();

    if (!r.ok) return SnapshotError(r.error, "capture_failed");
    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(true);
    out.objVal["id"] = Json::String(r.id);
    out.objVal["skipped_duplicate"] = JBool(r.skippedDuplicate);
    out.objVal["source"] = Json::String(source);
    return Json::Stringify(out);
}

std::string CmdSnapshotDelete(const std::string& accountId, const std::string& appId,
                              const std::string& snapshotId, const std::string& cloudRoot) {
    uint32_t acct = 0, app = 0;
    if (!ParseAccountApp(accountId, appId, acct, app))
        return SnapshotError("Invalid account_id or app_id", "invalid_args");
    if (!SaveSnapshots::IsValidId(snapshotId))
        return SnapshotError("Invalid snapshot id", "invalid_args");
    if (InitSnapshotLocal(cloudRoot, acct, app).empty())
        return SnapshotError("cloud_root is required", "invalid_args");
    auto mtx = SaveSnapshots::AppMutex(acct, app);
    std::lock_guard<std::mutex> lock(*mtx);
    if (!SaveSnapshots::Delete(acct, app, snapshotId))
        return SnapshotError("No snapshot with that id", "snapshot_not_found");
    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(true);
    return Json::Stringify(out);
}

std::string CmdSnapshotRestore(const std::string& provider, const std::string& accountId,
                               const std::string& appId, const std::string& snapshotId,
                               const std::string& cloudRootArg, bool dryRun) {
    uint32_t acct = 0, app = 0;
    if (!ParseAccountApp(accountId, appId, acct, app))
        return SnapshotError("Invalid account_id or app_id", "invalid_args");
    if (!SaveSnapshots::IsValidId(snapshotId))
        return SnapshotError("Invalid snapshot id", "snapshot_not_found");
    const bool steamRunning = IsSteamRunning();
    if (steamRunning && !dryRun)
        return SnapshotError("Quit Steam completely (Steam > Exit) and try again", "steam_running");

    std::unique_ptr<ICloudProvider> prov;
    std::string err;
    if (!OpenCliProvider(provider, prov, err)) return SnapshotError(err, "cloud_unavailable");
    std::string cloudRoot = InitSnapshotLocal(cloudRootArg, acct, app);
    if (cloudRoot.empty()) {
        if (prov) prov->Shutdown();
        return SnapshotError("cloud_root is required", "invalid_args");
    }
    CloudStorageCliGuard cloudSession;
    CloudStorage::Init(cloudRoot, std::move(prov));

    SaveSnapshots::RestoreOptions opts;
    opts.dryRun = dryRun;
    auto r = SaveSnapshots::Restore(acct, app, snapshotId, opts);
    cloudSession.Finish();

    Json::Value out = Json::Object();
    out.objVal["success"] = JBool(r.ok);
    if (!r.ok) {
        out.objVal["error"] = Json::String(r.error);
        out.objVal["error_code"] = Json::String(r.errorCode);
    }
    out.objVal["dry_run"] = JBool(r.dryRun);
    out.objVal["steam_running"] = JBool(steamRunning);
    out.objVal["local_only"] = JBool(r.localOnly);
    out.objVal["new_cn"] = JNum(r.newCn);
    out.objVal["prev_cloud_cn"] = JNum(r.prevCloudCn);
    out.objVal["prev_local_cn"] = JNum(r.prevLocalCn);
    out.objVal["files"] = JNum(r.files);
    out.objVal["added"] = JNum(r.added);
    out.objVal["changed"] = JNum(r.changed);
    out.objVal["removed"] = JNum(r.removed);
    out.objVal["pre_restore_ids"] = JStrings(r.preRestoreIds);
    out.objVal["warnings"] = JStrings(r.warnings);
    out.objVal["session_active_elsewhere"] = JBool(r.sessionActiveElsewhere);
    return Json::Stringify(out);
}

bool IsCliMode(int argc, char** argv) {
    return argc >= 2 && strcmp(argv[1], "--cli") == 0;
}

static void PrintUsage() {
    fprintf(stderr, "Usage: cloud_redirect --cli <command> [args...]\n");
    fprintf(stderr, "\nCommands:\n");
    fprintf(stderr, "  auth-status <provider>                    Check authentication status\n");
    fprintf(stderr, "  list-remote-apps <provider> <account_id>  List apps in cloud (full scan)\n");
    fprintf(stderr, "  list-remote-app-ids <provider> <account_id>  List app IDs in cloud (fast)\n");
    fprintf(stderr, "  list-remote-app-files <provider> <account_id> <app_id>  List every file path in one remote app\n");
    fprintf(stderr, "  delete-remote-app <provider> <account_id> <app_id>  Delete app from cloud\n");
    fprintf(stderr, "  list-blobs <provider> <account_id> <app_id>  List blob files in app\n");
    fprintf(stderr, "  download-blob <provider> <account_id> <app_id> <blob>  Download a single blob's content\n");
    fprintf(stderr, "  list-all-stats <provider>  Search the cloud for every app's stats.json\n");
    fprintf(stderr, "  delete-blobs <provider> <account_id> <app_id> <blob>...  Delete specific blobs\n");
    fprintf(stderr, "  sync-remote-app <provider> <account_id> <app_id> <cloud_root>  Run SyncFromCloud for one app\n");
    fprintf(stderr, "  sync-all-remote-apps <provider> <account_id> <cloud_root>  Run SyncAllFromCloud for one account\n");
    fprintf(stderr, "  prune-local-legacy-metadata <cloud_root>  Remove local legacy metadata siblings where safe\n");
    fprintf(stderr, "  publish-full-manifest <provider> <account_id> <app_id> <cloud_root>  Publish local inventory manifest and CN\n");
    fprintf(stderr, "  gc-blobs <provider> <account_id> <app_id> <cloud_root>  Delete unreferenced SHA blobs from cloud\n");
    fprintf(stderr, "  scan-all <provider>                                       List all apps across all accounts (single-pass)\n");
    fprintf(stderr, "  migrate <src_provider> <dst_provider>                     Copy all cloud data from one provider to another\n");
    fprintf(stderr, "  snapshot-apps <account_id> <cloud_root>                   List games that have save snapshots\n");
    fprintf(stderr, "  snapshot-list <account_id> <app_id> <cloud_root>          List one game's save snapshots\n");
    fprintf(stderr, "  snapshot-create <provider> <account_id> <app_id> <cloud_root> [label]  Snapshot the current save\n");
    fprintf(stderr, "  snapshot-delete <account_id> <app_id> <snapshot_id> <cloud_root>  Delete a save snapshot\n");
    fprintf(stderr, "  snapshot-restore <provider> <account_id> <app_id> <snapshot_id> <cloud_root> [--dry-run]\n");
    fprintf(stderr, "                                                            Make a snapshot the current save (Steam must be closed)\n");
    fprintf(stderr, "\nProviders: gdrive, onedrive, pcloud, r2, s3, folder, local\n");
}

int RunCli(int argc, char** argv) {
    // Skip program name and "--cli"
    if (argc < 3) {
        PrintUsage();
        return 1;
    }
    
    const char* command = argv[2];
    std::string result;
    
    if (strcmp(command, "auth-status") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Error: auth-status requires <provider>\n");
            return 1;
        }
        result = CmdAuthStatus(argv[3]);
    }
    else if (strcmp(command, "list-remote-apps") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Error: list-remote-apps requires <provider> <account_id>\n");
            return 1;
        }
        result = CmdListRemoteApps(argv[3], argv[4]);
    }
    else if (strcmp(command, "list-remote-app-ids") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Error: list-remote-app-ids requires <provider> <account_id>\n");
            return 1;
        }
        result = CmdListRemoteAppIds(argv[3], argv[4]);
    }
    else if (strcmp(command, "list-remote-app-files") == 0) {
        if (argc < 6) {
            fprintf(stderr, "Error: list-remote-app-files requires <provider> <account_id> <app_id>\n");
            return 1;
        }
        result = CmdListRemoteAppFiles(argv[3], argv[4], argv[5]);
    }
    else if (strcmp(command, "delete-remote-app") == 0) {
        if (argc < 6) {
            fprintf(stderr, "Error: delete-remote-app requires <provider> <account_id> <app_id>\n");
            return 1;
        }
        result = CmdDeleteRemoteApp(argv[3], argv[4], argv[5]);
    }
    else if (strcmp(command, "drive-quota-probe") == 0) {
        // drive-quota-probe <search|get> <max_calls> [file_id]
        if (argc < 5) {
            fprintf(stderr, "Error: drive-quota-probe requires <search|get> <max_calls> [file_id]\n");
            return 1;
        }
        auto prov = CreateCloudProvider("gdrive");
        auto* drive = dynamic_cast<GoogleDriveProvider*>(prov.get());
        if (!drive || !prov->Init(GetTokenPath("gdrive"))) {
            result = JsonError("Google Drive provider not available or not signed in");
        } else {
            result = drive->ProbeQuota(argv[3], argc >= 6 ? argv[5] : "", atoi(argv[4]));
            prov->Shutdown();
        }
    }
    else if (strcmp(command, "list-blobs") == 0) {
        if (argc < 6) {
            fprintf(stderr, "Error: list-blobs requires <provider> <account_id> <app_id>\n");
            return 1;
        }
        result = CmdListBlobs(argv[3], argv[4], argv[5]);
    }
    else if (strcmp(command, "download-blob") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: download-blob requires <provider> <account_id> <app_id> <blob>\n");
            return 1;
        }
        result = CmdDownloadBlob(argv[3], argv[4], argv[5], argv[6]);
    }
    else if (strcmp(command, "list-all-stats") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Error: list-all-stats requires <provider>\n");
            return 1;
        }
        result = CmdListAllStats(argv[3]);
    }
    else if (strcmp(command, "delete-blobs") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: delete-blobs requires <provider> <account_id> <app_id> <blob>...\n");
            return 1;
        }
        std::vector<std::string> blobs;
        for (int i = 6; i < argc; i++) {
            blobs.push_back(argv[i]);
        }
        result = CmdDeleteBlobs(argv[3], argv[4], argv[5], blobs);
    }
    else if (strcmp(command, "sync-remote-app") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: sync-remote-app requires <provider> <account_id> <app_id> <cloud_root>\n");
            return 1;
        }
        result = CmdSyncRemoteApp(argv[3], argv[4], argv[5], argv[6]);
    }
    else if (strcmp(command, "sync-all-remote-apps") == 0) {
        if (argc < 6) {
            fprintf(stderr, "Error: sync-all-remote-apps requires <provider> <account_id> <cloud_root>\n");
            return 1;
        }
        result = CmdSyncAllRemoteApps(argv[3], argv[4], argv[5]);
    }
    else if (strcmp(command, "prune-local-legacy-metadata") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Error: prune-local-legacy-metadata requires <cloud_root>\n");
            return 1;
        }
        result = CmdPruneLocalLegacyMetadata(argv[3]);
    }
    else if (strcmp(command, "publish-full-manifest") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: publish-full-manifest requires <provider> <account_id> <app_id> <cloud_root>\n");
            return 1;
        }
        result = CmdPublishFullManifest(argv[3], argv[4], argv[5], argv[6]);
    }
    else if (strcmp(command, "gc-blobs") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: gc-blobs requires <provider> <account_id> <app_id> <cloud_root>\n");
            return 1;
        }
        result = CmdGcBlobs(argv[3], argv[4], argv[5], argv[6]);
    }
    else if (strcmp(command, "scan-all") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Error: scan-all requires <provider>\n");
            return 1;
        }
        result = CmdScanAll(argv[3]);
    }
    else if (strcmp(command, "snapshot-apps") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Error: snapshot-apps requires <account_id> <cloud_root>\n");
            return 1;
        }
        result = CmdSnapshotApps(argv[3], argv[4]);
    }
    else if (strcmp(command, "snapshot-list") == 0) {
        if (argc < 6) {
            fprintf(stderr, "Error: snapshot-list requires <account_id> <app_id> <cloud_root>\n");
            return 1;
        }
        result = CmdSnapshotList(argv[3], argv[4], argv[5]);
    }
    else if (strcmp(command, "snapshot-create") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: snapshot-create requires <provider> <account_id> <app_id> <cloud_root> [label]\n");
            return 1;
        }
        result = CmdSnapshotCreate(argv[3], argv[4], argv[5], argv[6], argc >= 8 ? argv[7] : "");
    }
    else if (strcmp(command, "snapshot-delete") == 0) {
        if (argc < 7) {
            fprintf(stderr, "Error: snapshot-delete requires <account_id> <app_id> <snapshot_id> <cloud_root>\n");
            return 1;
        }
        result = CmdSnapshotDelete(argv[3], argv[4], argv[5], argv[6]);
    }
    else if (strcmp(command, "snapshot-restore") == 0) {
        if (argc < 8) {
            fprintf(stderr, "Error: snapshot-restore requires <provider> <account_id> <app_id> <snapshot_id> <cloud_root> [--dry-run]\n");
            return 1;
        }
        bool dryRun = false;
        for (int i = 8; i < argc; ++i)
            if (strcmp(argv[i], "--dry-run") == 0) dryRun = true;
        result = CmdSnapshotRestore(argv[3], argv[4], argv[5], argv[6], argv[7], dryRun);
    }
    else if (strcmp(command, "migrate") == 0) {
        if (argc < 5) {
            fprintf(stderr, "Error: migrate requires <src_provider> <dst_provider>\n");
            return 1;
        }
        // migrate streams its own output and returns an exit code directly.
        return CmdMigrate(argv[3], argv[4]);
    }
    else {
        fprintf(stderr, "Unknown command: %s\n", command);
        PrintUsage();
        return 1;
    }
    
    // Output JSON result
    printf("%s\n", result.c_str());
    
    // Check if result indicates success
    return (result.find("\"success\":true") != std::string::npos ||
            result.find("\"authenticated\":true") != std::string::npos) ? 0 : 1;
}

} // namespace CloudRedirectCli

// Unified C export for CLI launchers (both Windows and Linux)
extern "C"
#ifdef _WIN32
__declspec(dllexport)
#endif
int CloudRedirect_CliMain(int argc, char** argv) {
#ifndef _WIN32
    Log::Init();
#else
    // The DLL's log is Steam's, held open while Steam runs, so CLI runs log
    // nowhere by default. Set CLOUDREDIRECT_CLI_LOG to a file path to get
    // the provider's request log (retries, rate limits) for a CLI run.
    {
        wchar_t logPath[1024];
        DWORD n = GetEnvironmentVariableW(L"CLOUDREDIRECT_CLI_LOG", logPath, 1024);
        if (n > 0 && n < 1024) Log::Init(FileUtil::WideToUtf8(logPath).c_str());
    }
#endif
    if (CloudRedirectCli::IsCliMode(argc, argv)) {
        try {
            return CloudRedirectCli::RunCli(argc, argv);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "CloudRedirect CLI command failed: %s\n", error.what());
        } catch (...) {
            std::fputs("CloudRedirect CLI command failed with an unexpected exception.\n", stderr);
        }
        return 1;
    }
    fprintf(stderr, "Usage: cloud_redirect_cli <command> [args...]\n");
    return 1;
}
