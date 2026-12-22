#pragma once
#include "cloud_provider_base.h"

#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace Json { struct Value; }

// pCloud provider (https://docs.pcloud.com).
// Inherits throttling, retries and the HTTP transport from CloudProviderBase.
//
// Paths are flat: "{accountId}/{appId}/blobs/{filename}", etc.
// Mapped to pCloud path: /CloudRedirect/{accountId}/{appId}/...
//
// Auth: pCloud's OAuth access token never expires and comes with no refresh
// token. The token file holds it with the API host of the account's region
// ("hostname": api.pcloud.com for US accounts, eapi.pcloud.com for EU ones),
// as pCloud reported it at sign-in. Every call must go to that host.
//
// pCloud answers almost every call with HTTP 200; the JSON "result" field
// says whether it worked (0) or which error it hit.

class PCloudProvider : public CloudProviderBase {
public:
    const char* Name() const override { return "pCloud"; }

    bool Init(const std::string& configPath) override;

    // pCloud stores an upload before it answers: 1 in 8 took over 10 s in a
    // 333-upload migration (2026-12-06), even for 1-byte files. Wait this long.
    static constexpr uint32_t kUploadReplyTimeoutMs = 30000;

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override;
    bool Download(const std::string& path, std::vector<uint8_t>& outData) override;
    bool Remove(const std::string& path) override;
    ExistsStatus CheckExists(const std::string& path) override;
    std::vector<FileInfo> List(const std::string& prefix) override;
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                     bool* outComplete = nullptr) override;
    bool ListSubfoldersChecked(const std::string& prefix,
                               std::vector<std::string>& outFolders) override;

    // True for a pCloud API or content host (api.pcloud.com, eapi.pcloud.com,
    // c123.pcloud.com): lower-case DNS labels ending in ".pcloud.com".
    static bool IsPCloudHost(const std::string& host);
    // The "result" code of a pCloud JSON reply: 0 on success, -1 if the reply
    // has none (not JSON, empty, transport failure).
    static int ResultCode(const std::string& body);
    // pCloud's RFC 2822 date ("Thu, 21 Mar 2013 18:31:45 +0000") as Unix time,
    // 0 if it doesn't parse.
    static int64_t ParseRfc2822(const std::string& s);

    // pCloud result codes this provider acts on.
    static constexpr int kLoginRequired     = 1000;
    static constexpr int kLoginFailed       = 2000;
    static constexpr int kParentMissing     = 2002;  // a component of the parent doesn't exist
    static constexpr int kDirMissing        = 2005;
    static constexpr int kFileMissing       = 2009;  // deletefile, getfilelink
    static constexpr int kNotFound          = 2055;  // stat: "File or folder not found."
    // Every result pCloud uses for "no such file or folder" (each method has
    // its own): the thing is absent, which is not an error.
    static bool IsNotFound(int result) {
        return result == kParentMissing || result == kDirMissing ||
               result == kFileMissing || result == kNotFound;
    }
    static constexpr int kInvalidToken      = 2094;  // invalid or revoked access_token

protected:
    // CloudProviderBase hooks
    const char* LogTag() const override { return "[pCloud]"; }
    const char* ProviderTag() const override { return "[PCloudProvider]"; }
    const char* ApiHost() const override { return m_apiHost.c_str(); }
    // pCloud tokens are never refreshed (TokensExpire() is false), so the
    // refresh endpoint is never called.
    const char* TokenEndpointHost() const override { return m_apiHost.c_str(); }
    const char* TokenEndpointPath() const override { return "/oauth2_token"; }
    std::string BuildRefreshBody(const std::string&) const override { return {}; }
    const char* AuthFailureName() const override { return "pCloud"; }
    bool IsRateLimited(int status, const std::string& body) const override;
    bool TokensExpire() const override { return false; }
    void OnTokensLoaded(const std::string& tokenJson) override;

    // Set once from the token file during Init, before any request.
    std::string m_apiHost = "api.pcloud.com";

    // Gives uploads kUploadReplyTimeoutMs to answer (called by Init).
    void ApplyTransportOptions();

private:
    static constexpr int MAX_RECURSION_DEPTH = 32;

    // "/CloudRedirect/{accountId}" and "/CloudRedirect/{accountId}/{appId}".
    static std::string AccountFolder(uint32_t accountId);
    static std::string AppFolder(uint32_t accountId, uint32_t appId);

    // Calls a pCloud method ("listfolder") with an already-encoded query.
    // Returns the reply's result code (0 = success) and, if out is set, the
    // parsed reply; -1 when there is no usable reply.
    int Call(const char* httpMethod, const std::string& method, const std::string& query,
             Json::Value* out, const std::string& body = {},
             const std::string& contentType = {});

    // Creates folderPath and any missing parents. Folders known to exist are
    // remembered so later uploads skip the calls.
    bool EnsureFolder(const std::string& folderPath);
    // Creates one level (its parent must exist) and remembers it. False sets
    // result to pCloud's code, or -1 without a usable reply.
    bool CreateFolder(const std::string& folderPath, int& result);
    // Drops one folder from the known set, or all of them for "".
    void ForgetFolder(const std::string& folderPath);

    // One uploadfile call; returns its result code.
    int UploadFile(const std::string& dir, const std::string& name,
                   const uint8_t* data, size_t len);

    // Adds the files under a listfolder "contents" array to out, with paths
    // relative to the listed folder.
    bool CollectFiles(const Json::Value& contents, const std::string& relPrefix,
                      std::vector<FileInfo>& out, bool& complete, int depth);

    std::mutex m_foldersMtx;
    std::unordered_set<std::string> m_knownFolders;
};
