#include "token_store.h"
#include "cloud_storage.h"     // WorkItem helpers and cloud metadata fallback helpers
#include "cloud_metadata_paths.h"
#include "local_storage.h"
#include "log.h"

#include <sstream>

using CloudIntercept::kRootTokenFilename;
using CloudIntercept::kLegacyRootTokenFilename;
using CloudIntercept::kFileTokensFilename;
using CloudIntercept::kLegacyFileTokensFilename;

namespace CloudStorage {
namespace {

static ICloudProvider* g_tokenProvider = nullptr;
static std::string     g_tokenLocalRoot;
static std::mutex&     g_tokenPersistMutex = *new std::mutex();   // publish threads outlive Steam's exit

static void QueueTokenUpload(uint32_t accountId, uint32_t appId, const char* filename,
                             const std::string& content) {
    if (!g_tokenProvider) return;
    CloudWorkQueue::WorkItem wi;
    wi.type = CloudWorkQueue::WorkItem::Upload;
    wi.cloudPath = CloudMetadataPath(accountId, appId, filename);
    wi.data.assign(content.begin(), content.end());
    CloudWorkQueue::EnqueueWork(std::move(wi));
}

static void QueueRootTokens(uint32_t accountId, uint32_t appId,
                            const std::unordered_set<std::string>& tokens) {
    std::string content;
    for (auto& t : tokens) content += t + "\n";
    QueueTokenUpload(accountId, appId, kRootTokenFilename, content);
}

static void QueueFileTokens(uint32_t accountId, uint32_t appId,
                            const std::unordered_map<std::string, std::string>& fileTokens) {
    std::string content;
    for (auto& [cleanName, token] : fileTokens)
        content += cleanName + "\t" + token + "\n";
    QueueTokenUpload(accountId, appId, kFileTokensFilename, content);
}

} // namespace

void TokenStore_Init(const std::string& localRoot, ICloudProvider* provider) {
    g_tokenLocalRoot = localRoot;
    g_tokenProvider  = provider;
    LOG("[TokenStore] Initialized at %s", localRoot.c_str());
}

bool SaveRootTokens(uint32_t accountId, uint32_t appId,
                    const std::unordered_set<std::string>& tokens) {
    std::lock_guard<std::mutex> persistLock(g_tokenPersistMutex);
    std::unordered_set<std::string> saved;
    if (LocalMetadataStore::ReadRootTokens(accountId, appId, saved) == FileRead::Unreadable) {
        LOG("[TokenStore] SaveRootTokens app %u: the saved ones can't be read now; keeping them", appId);
        return false;
    }
    if (saved == tokens) {
        LOG("[TokenStore] SaveRootTokens app %u: unchanged, skipping persist/upload", appId);
        return true;
    }
    // Not on the disk yet: they count all the same, and other devices need them too.
    const bool localOk = LocalMetadataStore::SaveRootTokens(accountId, appId, tokens);
    QueueRootTokens(accountId, appId, tokens);
    return localOk;
}

std::unordered_set<std::string> LoadRootTokens(uint32_t accountId, uint32_t appId) {
    std::unordered_set<std::string> localTokens;
    if (LocalMetadataStore::ReadRootTokens(accountId, appId, localTokens) == FileRead::Unreadable ||
        !localTokens.empty() || !g_tokenProvider || !g_tokenProvider->IsAuthenticated())
        return localTokens;

    InflightSyncScope guard;
    if (!guard) return localTokens;

    std::vector<uint8_t> cloudData;
    bool usedLegacyRootTokens = false;
    if (!DownloadCloudMetadataWithLegacyFallback(accountId, appId,
            kRootTokenFilename, kLegacyRootTokenFilename,
            cloudData, &usedLegacyRootTokens))
        return localTokens;

    std::unordered_set<std::string> cloudTokens;
    std::istringstream iss(std::string(cloudData.begin(), cloudData.end()));
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (!line.empty()) cloudTokens.insert(line);
    }

    if (cloudTokens.empty()) return localTokens;

    if (!LocalMetadataStore::SaveRootTokens(accountId, appId, cloudTokens))
        LOG("[TokenStore] LoadRootTokens app %u: failed to persist cloud token fallback locally", appId);

    if (usedLegacyRootTokens) {
        std::string cleaned;
        for (const auto& token : cloudTokens) cleaned += token + "\n";
        if (UploadCloudMetadataText(accountId, appId, kRootTokenFilename, cleaned))
            RemoveCloudMetadataIfPresent(accountId, appId, kLegacyRootTokenFilename);
        else
            LOG("[TokenStore] LoadRootTokens app %u: failed to migrate legacy cloud root tokens", appId);
    } else {
        RemoveCloudMetadataIfPresent(accountId, appId, kLegacyRootTokenFilename);
    }

    return cloudTokens;
}

bool SaveFileTokens(uint32_t accountId, uint32_t appId,
                    const std::unordered_map<std::string, std::string>& fileTokens) {
    std::lock_guard<std::mutex> persistLock(g_tokenPersistMutex);

    std::unordered_set<std::string> validRootTokens;
    std::unordered_map<std::string, std::string> saved;
    if (LocalMetadataStore::ReadRootTokens(accountId, appId, validRootTokens) == FileRead::Unreadable ||
        LocalMetadataStore::ReadFileTokens(accountId, appId, saved, validRootTokens) == FileRead::Unreadable) {
        LOG("[TokenStore] SaveFileTokens app %u: the saved ones can't be read now; keeping them", appId);
        return false;
    }

    // Filter: only entries whose root token is valid, or internal metadata files.
    std::unordered_map<std::string, std::string> filteredTokens;
    size_t rejectedCount = 0;
    for (const auto& [cleanName, token] : fileTokens) {
        if (validRootTokens.empty() || token.empty() || validRootTokens.count(token) ||
            CloudIntercept::IsInternalMetadataFile(cleanName)) {
            filteredTokens[cleanName] = token;
        } else {
            LOG("[TokenStore] SaveFileTokens app %u: rejecting '%s' -> '%s' (root token not in valid set)",
                appId, cleanName.c_str(), token.c_str());
            ++rejectedCount;
        }
    }
    if (rejectedCount > 0)
        LOG("[TokenStore] SaveFileTokens app %u: rejected %zu entries with invalid root tokens",
            appId, rejectedCount);

    if (saved == filteredTokens) {
        LOG("[TokenStore] SaveFileTokens app %u: unchanged, skipping persist/upload", appId);
        return true;
    }

    const bool localOk = LocalMetadataStore::SaveFileTokens(accountId, appId, filteredTokens, validRootTokens);
    QueueFileTokens(accountId, appId, filteredTokens);
    return localOk;
}

void UploadTokensAgain(uint32_t accountId, uint32_t appId) {
    std::lock_guard<std::mutex> persistLock(g_tokenPersistMutex);
    const auto rootTokens = LocalMetadataStore::LoadRootTokens(accountId, appId);
    if (!rootTokens.empty()) QueueRootTokens(accountId, appId, rootTokens);
    const auto fileTokens = LocalMetadataStore::LoadFileTokens(accountId, appId, rootTokens);
    if (!fileTokens.empty()) QueueFileTokens(accountId, appId, fileTokens);
}

std::unordered_map<std::string, std::string> LoadFileTokens(uint32_t accountId, uint32_t appId) {
    std::unordered_map<std::string, std::string> localFileTokens;
    if (LocalMetadataStore::ReadFileTokens(accountId, appId, localFileTokens) == FileRead::Unreadable ||
        !localFileTokens.empty() || !g_tokenProvider || !g_tokenProvider->IsAuthenticated())
        return localFileTokens;

    InflightSyncScope guard;
    if (!guard) return localFileTokens;

    auto validRootTokens = LoadRootTokens(accountId, appId);

    std::vector<uint8_t> cloudData;
    bool usedLegacyFileTokens = false;
    if (!DownloadCloudMetadataWithLegacyFallback(accountId, appId,
            kFileTokensFilename, kLegacyFileTokensFilename,
            cloudData, &usedLegacyFileTokens))
        return localFileTokens;

    std::unordered_map<std::string, std::string> cloudFileTokens;
    std::istringstream iss(std::string(cloudData.begin(), cloudData.end()));
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (line.empty()) continue;
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string cleanName = line.substr(0, tab);
        std::string token = line.substr(tab + 1);
        if (cleanName.empty()) continue;
        if (!validRootTokens.empty() && !token.empty() && !validRootTokens.count(token)) continue;
        cloudFileTokens[cleanName] = token;
    }

    if (cloudFileTokens.empty()) return localFileTokens;

    if (!LocalMetadataStore::SaveFileTokens(accountId, appId, cloudFileTokens))
        LOG("[TokenStore] LoadFileTokens app %u: failed to persist cloud token fallback locally", appId);

    if (usedLegacyFileTokens) {
        std::string cleaned;
        for (const auto& [cleanName, token] : cloudFileTokens)
            cleaned += cleanName + "\t" + token + "\n";
        if (UploadCloudMetadataText(accountId, appId, kFileTokensFilename, cleaned))
            RemoveCloudMetadataIfPresent(accountId, appId, kLegacyFileTokensFilename);
        else
            LOG("[TokenStore] LoadFileTokens app %u: failed to migrate legacy cloud file tokens", appId);
    } else {
        RemoveCloudMetadataIfPresent(accountId, appId, kLegacyFileTokensFilename);
    }

    return cloudFileTokens;
}

} // namespace CloudStorage
