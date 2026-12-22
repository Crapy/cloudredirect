// pCloud provider against an in-memory fake of the pCloud JSON API:
//  - uploads make sure the folder exists before sending the file (pCloud may
//    never answer an upload into a missing folder), and remember it afterwards;
//  - empty files go as a multipart POST (pCloud rejects an empty PUT body);
//  - downloads follow getfilelink to a pCloud content host only;
//  - listings, existence checks and deletes read pCloud's "result" codes;
//  - the token file needs only an access token, and its "hostname" picks the
//    API host (US or EU region);
//  - a rejected access token reports an auth failure; 4xxx results retry.
#include "pcloud_provider.h"
#include "http_util.h"
#include "json.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Log { void Write(const char*, ...) {} }
std::unique_ptr<IHttpTransport> CreateHttpTransport(const char*) { return nullptr; }
std::unique_ptr<ITokenStore> CreateTokenStore() { return nullptr; }

namespace {
using HttpUtil::HttpResp;

struct Call {
    std::string httpMethod;
    std::string host;
    std::string apiMethod;                       // "uploadfile", or the full URL for downloads
    std::map<std::string, std::string> params;
    std::string body;
    std::string contentType;
    std::string auth;
};

std::string Parent(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == 0 || slash == std::string::npos ? "/" : path.substr(0, slash);
}
std::string Leaf(const std::string& path) { return path.substr(path.rfind('/') + 1); }
std::string Err(int code) {
    return "{\"result\": " + std::to_string(code) + ", \"error\": \"fake error\"}";
}
bool Has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

// A pCloud account in memory. "/" always exists.
class FakePCloud : public IHttpTransport {
public:
    std::mutex mutex;
    std::set<std::string> folders{"/"};
    std::map<std::string, std::string> files;
    std::vector<Call> calls;
    std::vector<std::string> contentHosts{"evil.example.com", "c1.pcloud.com"};
    // Real pCloud has left uploads into a missing folder unanswered instead of
    // refusing them with 2005.
    bool ignoresUploadsToMissingFolders = false;
    TransportOptions options;
    void SetOptions(const TransportOptions& o) override { options = o; }
    // Answers a call instead of the fake account when it returns a value.
    std::function<std::optional<HttpResp>(const Call&)> intercept;

    bool Init() override { return true; }
    void Shutdown() override {}
    bool IsReady() const override { return true; }

    HttpResp Request(const char* method, const char* host, const std::string& path,
                     const std::string& body, const std::vector<std::string>& headers) override {
        Call call;
        call.httpMethod = method;
        call.host = host;
        size_t q = path.find('?');
        call.apiMethod = path.substr(1, q == std::string::npos ? std::string::npos : q - 1);
        if (q != std::string::npos) {
            std::string query = path.substr(q + 1);
            size_t pos = 0;
            while (pos <= query.size()) {
                size_t amp = query.find('&', pos);
                std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos
                                                                              : amp - pos);
                size_t eq = pair.find('=');
                if (eq != std::string::npos)
                    call.params[pair.substr(0, eq)] = HttpUtil::UrlDecode(pair.substr(eq + 1));
                if (amp == std::string::npos) break;
                pos = amp + 1;
            }
        }
        call.body = body;
        for (const auto& h : headers) {
            if (h.rfind("Content-Type: ", 0) == 0) call.contentType = h.substr(14);
            if (h.rfind("Authorization: ", 0) == 0) call.auth = h.substr(15);
        }
        std::lock_guard<std::mutex> lock(mutex);
        calls.push_back(call);
        if (intercept)
            if (auto r = intercept(call)) return *r;
        return Handle(call);
    }

    HttpResp RequestUrl(const char* method, const std::string& url,
                        const std::string&, const std::vector<std::string>&) override {
        Call call;
        call.httpMethod = method;
        call.apiMethod = url;
        std::lock_guard<std::mutex> lock(mutex);
        calls.push_back(call);
        // https://c1.pcloud.com/dl/<path>
        const std::string prefix = "https://c1.pcloud.com/dl";
        if (url.rfind(prefix, 0) != 0) return {404, ""};
        auto it = files.find(url.substr(prefix.size()));
        if (it == files.end()) return {404, ""};
        return {200, it->second};
    }

    HttpResp AuthenticatedGetWithRedirect(const std::string&, const std::string&,
                                          const std::string&) override {
        assert(!"pCloud never uses AuthenticatedGetWithRedirect");
        return {};
    }

    size_t Count(const std::string& apiMethod) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t n = 0;
        for (const auto& c : calls) n += c.apiMethod == apiMethod;
        return n;
    }
    std::vector<Call> Calls() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex);
        calls.clear();
    }

private:
    static std::string MultipartField(const std::string& body, const std::string& name) {
        std::string marker = "name=\"" + name + "\"\r\n\r\n";
        size_t start = body.find(marker);
        if (start == std::string::npos) return {};
        start += marker.size();
        return body.substr(start, body.find("\r\n", start) - start);
    }

    std::string FileMeta(const std::string& path, bool timestamp) {
        return "{\"name\": \"" + Leaf(path) + "\", \"isfolder\": false, \"size\": " +
               std::to_string(files[path].size()) + ", \"modified\": " +
               (timestamp ? std::string("1700000000")
                          : std::string("\"Tue, 14 Nov 2023 22:13:20 +0000\"")) +
               ", \"fileid\": 7}";
    }

    std::string FolderMeta(const std::string& path, bool recursive, bool noFiles,
                           bool timestamp, int depth) {
        std::string out = "{\"name\": \"" + (path == "/" ? std::string("/") : Leaf(path)) +
                          "\", \"isfolder\": true, \"folderid\": 3";
        if (depth == 0 || recursive) {
            out += ", \"contents\": [";
            bool first = true;
            for (const auto& f : folders) {
                if (f == "/" || Parent(f) != path) continue;
                out += (first ? "" : ", ") + FolderMeta(f, recursive, noFiles, timestamp, depth + 1);
                first = false;
            }
            if (!noFiles) {
                for (const auto& [p, content] : files) {
                    if (Parent(p) != path) continue;
                    out += (first ? "" : ", ") + FileMeta(p, timestamp);
                    first = false;
                }
            }
            out += "]";
        }
        return out + "}";
    }

    HttpResp Handle(const Call& c) {
        auto param = [&](const char* k) {
            auto it = c.params.find(k);
            return it == c.params.end() ? std::string() : it->second;
        };
        if (c.apiMethod == "uploadfile") {
            std::string dir = param("path"), name = param("filename"), content = c.body;
            if (c.httpMethod == "POST") {
                dir = MultipartField(c.body, "path");
                name = MultipartField(c.body, "filename");
                content.clear();
            }
            if (!folders.count(dir)) {
                if (ignoresUploadsToMissingFolders) return {0, ""};
                return {200, Err(2005)};
            }
            std::string path = dir + "/" + name;
            files[path] = content;
            return {200, "{\"result\": 0, \"fileids\": [7], \"metadata\": [" +
                             FileMeta(path, false) + "]}"};
        }
        if (c.apiMethod == "createfolderifnotexists") {
            std::string path = param("path");
            if (!folders.count(Parent(path))) return {200, Err(2002)};
            bool created = folders.insert(path).second;
            return {200, std::string("{\"result\": 0, \"created\": ") +
                             (created ? "true" : "false") + ", \"metadata\": " +
                             FolderMeta(path, false, false, false, 1) + "}"};
        }
        if (c.apiMethod == "getfilelink") {
            std::string path = param("path");
            if (!files.count(path)) return {200, Err(2009)};
            std::string hosts;
            for (const auto& h : contentHosts) hosts += (hosts.empty() ? "\"" : ", \"") + h + "\"";
            return {200, "{\"result\": 0, \"path\": \"/dl" + path +
                             "\", \"expires\": \"Thu, 03 Oct 2033 01:06:49 +0000\", \"hosts\": [" +
                             hosts + "]}"};
        }
        if (c.apiMethod == "stat") {
            // Live pCloud: 2055 for a missing file in an existing folder,
            // 2002 when a parent folder is missing.
            std::string path = param("path");
            if (files.count(path))
                return {200, "{\"result\": 0, \"metadata\": " + FileMeta(path, false) + "}"};
            if (folders.count(path))
                return {200, "{\"result\": 0, \"metadata\": " +
                                 FolderMeta(path, false, false, false, 1) + "}"};
            return {200, Err(folders.count(Parent(path)) ? 2055 : 2002)};
        }
        if (c.apiMethod == "deletefile") {
            std::string path = param("path");
            if (!folders.count(Parent(path))) return {200, Err(2002)};
            if (!files.erase(path)) return {200, Err(2009)};
            return {200, "{\"result\": 0, \"metadata\": {\"isdeleted\": true}}"};
        }
        if (c.apiMethod == "listfolder") {
            std::string path = param("path");
            if (!folders.count(path)) return {200, Err(2005)};
            return {200, "{\"result\": 0, \"metadata\": " +
                             FolderMeta(path, param("recursive") == "1", param("nofiles") == "1",
                                        param("timeformat") == "timestamp", 0) + "}"};
        }
        return {200, Err(1001)};
    }
};

class FakeTokenStore : public ITokenStore {
public:
    std::string json;
    std::string Read(const std::string&) override { return json; }
    bool Write(const std::string&, const std::string& j) override { json = j; return true; }
    bool IsEncryptionAvailable() const override { return true; }
};

class TestPCloud : public PCloudProvider {
public:
    FakePCloud* fake = nullptr;
    std::atomic<int> authFailures{0};

    TestPCloud() {
        SetMinSpacing(1);                 // don't wait 100 ms between fake calls
        auto transport = std::make_unique<FakePCloud>();
        fake = transport.get();
        m_transport = std::move(transport);
        m_tok.access = "test-token";
        m_initialized = true;
        SetAuthFailureCallback([this](const std::string&) { ++authFailures; });
    }
    bool LoadTokenJson(const std::string& json) {
        auto store = std::make_unique<FakeTokenStore>();
        store->json = json;
        m_tokenStore = std::move(store);
        m_tokenPath = "pcloud_tokens.json";
        m_tok = {};
        return LoadTokens();
    }
    const std::string& Host() const { return m_apiHost; }
    void ApplyOptions() { ApplyTransportOptions(); }
    bool RateLimited(int status, const std::string& body) const {
        return IsRateLimited(status, body);
    }
};

const uint8_t kData[] = {'s', 'a', 'v', 'e'};

void uploadCreatesMissingFoldersOnce() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/blobs/a.bin", kData, sizeof(kData)));
    assert(cloud.fake->files.at("/CloudRedirect/1/2/blobs/a.bin") == "save");
    // The folder's parent is missing too, so each level is created; then one upload.
    assert(cloud.fake->Count("uploadfile") == 1);
    assert(cloud.fake->Count("createfolderifnotexists") == 5);
    for (const auto& c : cloud.fake->Calls()) {
        assert(c.host == "api.pcloud.com");
        assert(c.auth == "Bearer test-token");
        if (c.apiMethod == "uploadfile") {
            assert(c.httpMethod == "PUT");
            assert(c.params.at("nopartial") == "1");
            assert(c.params.at("filename") == "a.bin");
            assert(c.params.at("path") == "/CloudRedirect/1/2/blobs");
            assert(c.contentType == "application/octet-stream");
        }
    }

    // The folder is known now: the next file in it is one call.
    cloud.fake->Clear();
    assert(cloud.Upload("1/2/blobs/b.bin", kData, sizeof(kData)));
    assert(cloud.fake->Count("uploadfile") == 1);
    assert(cloud.fake->Count("createfolderifnotexists") == 0);

    // A sibling folder only needs its own level created.
    cloud.fake->Clear();
    assert(cloud.Upload("1/2/remote/save.dat", kData, sizeof(kData)));
    assert(cloud.fake->Count("createfolderifnotexists") == 1);
    assert(cloud.fake->files.count("/CloudRedirect/1/2/remote/save.dat"));
}

// What every launch does: read the game's state, then write it back with this
// device's session. The read shows that the folder exists, so nothing asks again.
void downloadTellsThatTheFolderExists() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/state.json", kData, sizeof(kData)));
    TestPCloud next;                       // after a restart
    next.fake->files = cloud.fake->files;
    next.fake->folders = cloud.fake->folders;
    std::vector<uint8_t> data;
    assert(next.Download("1/2/state.json", data));
    assert(next.Upload("1/2/state.json", kData, sizeof(kData)));
    assert(next.fake->Count("createfolderifnotexists") == 0);
}

// The cleanup after each upload lists the game's files: their folders are known then.
void listingTellsWhichFoldersExist() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/blobs/a.sav/01", kData, sizeof(kData)));
    TestPCloud next;                       // after a restart
    next.fake->files = cloud.fake->files;
    next.fake->folders = cloud.fake->folders;
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    assert(next.ListChecked("1/2/blobs/", files, &complete) && complete && files.size() == 1);
    assert(next.Upload("1/2/blobs/a.sav/02", kData, sizeof(kData)));
    assert(next.fake->Count("createfolderifnotexists") == 0);
}

void uploadRecreatesFoldersDeletedElsewhere() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
    // The user deletes the app folder on pCloud while the cache still knows it.
    cloud.fake->folders.erase("/CloudRedirect/1/2");
    cloud.fake->files.clear();
    assert(cloud.Upload("1/2/b.bin", kData, sizeof(kData)));
    assert(cloud.fake->files.count("/CloudRedirect/1/2/b.bin"));

    // ...or the account folder above it: every level is checked again.
    cloud.fake->folders.erase("/CloudRedirect/1/2");
    cloud.fake->folders.erase("/CloudRedirect/1");
    cloud.fake->files.clear();
    cloud.fake->Clear();
    assert(cloud.Upload("1/2/c.bin", kData, sizeof(kData)));
    assert(cloud.fake->files.count("/CloudRedirect/1/2/c.bin"));
    assert(cloud.fake->Count("uploadfile") == 2);
}

void uploadNeverWaitsOnMissingFolder() {
    TestPCloud cloud;
    cloud.fake->ignoresUploadsToMissingFolders = true;
    // A game's first save: nothing may be sent before its folder exists.
    assert(cloud.Upload("1/2/root_token.cloudredirect", kData, sizeof(kData)));
    assert(cloud.fake->Count("uploadfile") == 1);
    // Another game of the same account needs one more folder, so one call.
    cloud.fake->Clear();
    assert(cloud.Upload("1/3/a.bin", kData, sizeof(kData)));
    assert(cloud.fake->Count("createfolderifnotexists") == 1);
    assert(cloud.fake->Count("uploadfile") == 1);

    // A folder deleted on pCloud while it was known: that upload gets no
    // answer, and the next one creates the folder again.
    cloud.fake->folders.erase("/CloudRedirect/1/3");
    cloud.fake->files.clear();
    {
        CloudProviderBudget::Scope noRetries(std::chrono::milliseconds(500));
        assert(!cloud.Upload("1/3/a.bin", kData, sizeof(kData)));
    }
    assert(cloud.Upload("1/3/a.bin", kData, sizeof(kData)));
    assert(cloud.fake->files.count("/CloudRedirect/1/3/a.bin"));
}

void emptyFileUploadsAsMultipartPost() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/empty.sav", nullptr, 0));
    assert(cloud.fake->files.at("/CloudRedirect/1/2/empty.sav").empty());
    bool sawPost = false;
    for (const auto& c : cloud.fake->Calls()) {
        if (c.apiMethod != "uploadfile") continue;
        assert(c.httpMethod == "POST");
        assert(c.params.empty());                                 // all in the form
        assert(c.contentType.rfind("multipart/form-data; boundary=", 0) == 0);
        // Parameters come before the file part.
        assert(c.body.find("name=\"path\"") < c.body.find("name=\"content\""));
        assert(Has(c.body, "filename=\"empty.sav\""));
        sawPost = true;
    }
    assert(sawPost);
}

void failedFolderCreateFailsUpload() {
    TestPCloud cloud;
    cloud.fake->intercept = [](const Call& c) -> std::optional<HttpResp> {
        if (c.apiMethod == "createfolderifnotexists") return HttpResp{200, Err(2003)};
        return std::nullopt;
    };
    assert(!cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
    assert(cloud.fake->Count("uploadfile") == 0);   // never sent without the folder
}

void downloadUsesPCloudContentHostOnly() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/blobs/a.bin", kData, sizeof(kData)));
    cloud.fake->Clear();
    std::vector<uint8_t> out;
    assert(cloud.Download("1/2/blobs/a.bin", out));
    assert(std::string(out.begin(), out.end()) == "save");
    bool sawLink = false;
    for (const auto& c : cloud.fake->Calls()) {
        assert(!Has(c.apiMethod, "evil.example.com"));            // not a pCloud host: skipped
        if (c.apiMethod == "getfilelink") {
            sawLink = true;
            assert(c.params.at("path") == "/CloudRedirect/1/2/blobs/a.bin");
        }
    }
    assert(sawLink);
    assert(!cloud.Download("1/2/blobs/missing.bin", out));
}

void existsRemoveAndErrors() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
    assert(cloud.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Exists);
    // A missing file in a folder that exists: stat answers 2055, not 2009.
    assert(cloud.CheckExists("1/2/nope.bin") == ICloudProvider::ExistsStatus::Missing);
    assert(cloud.fake->Count("stat") >= 1);
    assert(cloud.CheckExists("9/9/nope.bin") == ICloudProvider::ExistsStatus::Missing);
    assert(cloud.Remove("1/2/a.bin"));
    assert(!cloud.fake->files.count("/CloudRedirect/1/2/a.bin"));
    assert(cloud.Remove("1/2/a.bin"));                            // already gone: fine
    assert(cloud.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Missing);

    cloud.fake->intercept = [](const Call&) -> std::optional<HttpResp> {
        return HttpResp{200, Err(2003)};                          // access denied
    };
    assert(cloud.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Error);
    assert(!cloud.Remove("1/2/a.bin"));
    assert(cloud.authFailures == 0);
}

void listingWalksSubfolders() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/blobs/a.bin", kData, sizeof(kData)));
    assert(cloud.Upload("1/2/remote/save.dat", kData, 2));
    assert(cloud.Upload("1/2/manifest.json", kData, sizeof(kData)));
    assert(cloud.Upload("1/3/other.bin", kData, sizeof(kData)));

    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    assert(cloud.ListChecked("1/2/", files, &complete));
    assert(complete);
    std::set<std::string> paths;
    for (const auto& f : files) {
        paths.insert(f.path);
        assert(f.modifiedTime == 1700000000);                     // timeformat=timestamp
        if (f.path == "1/2/remote/save.dat") assert(f.size == 2);
    }
    assert((paths == std::set<std::string>{"1/2/blobs/a.bin", "1/2/remote/save.dat",
                                           "1/2/manifest.json"}));

    assert(cloud.ListChecked("1/2/blobs", files, &complete));
    assert(files.size() == 1 && files[0].path == "1/2/blobs/a.bin");

    assert(cloud.ListChecked("1/", files, &complete));            // account-wide
    assert(files.size() == 4 && complete);

    std::vector<std::string> apps;
    assert(cloud.ListSubfoldersChecked("1/", apps));
    assert((std::set<std::string>(apps.begin(), apps.end()) == std::set<std::string>{"2", "3"}));
    for (const auto& c : cloud.fake->Calls())
        if (c.apiMethod == "listfolder" && c.params.count("nofiles"))
            assert(!c.params.count("recursive"));

    // Nothing uploaded yet for this account: empty and complete, not an error.
    complete = false;
    assert(cloud.ListChecked("5/6/", files, &complete));
    assert(files.empty() && complete);
    assert(cloud.ListSubfoldersChecked("5/", apps) && apps.empty());

    cloud.fake->intercept = [](const Call&) -> std::optional<HttpResp> {
        return HttpResp{200, Err(2003)};
    };
    assert(!cloud.ListChecked("1/2/", files, &complete));
    assert(!complete);
}

void rejectedTokenReportsAuthFailure() {
    TestPCloud cloud;
    cloud.fake->intercept = [](const Call&) -> std::optional<HttpResp> {
        return HttpResp{200, "{\"result\": 2094, \"error\": \"Invalid 'access_token' provided.\"}"};
    };
    assert(cloud.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Error);
    assert(cloud.authFailures >= 1);
    assert(!cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
}

void rateLimitedResultIsRetried() {
    TestPCloud cloud;
    assert(cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
    std::atomic<int> rejections{1};
    cloud.fake->intercept = [&](const Call&) -> std::optional<HttpResp> {
        if (rejections-- > 0) return HttpResp{200, Err(4000)};
        return std::nullopt;
    };
    cloud.fake->Clear();
    assert(cloud.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Exists);
    assert(cloud.fake->Count("stat") == 2);

    assert(cloud.RateLimited(200, Err(4000)));
    assert(cloud.RateLimited(200, Err(5000)));
    assert(cloud.RateLimited(429, ""));
    assert(!cloud.RateLimited(200, Err(2009)));
    assert(!cloud.RateLimited(200, "{\"result\": 0}"));
}

void tokenFileNeedsOnlyAccessTokenAndPicksHost() {
    TestPCloud cloud;
    assert(cloud.LoadTokenJson("{\"access_token\": \"eu-token\", \"hostname\": \"eapi.pcloud.com\"}"));
    assert(cloud.Host() == "eapi.pcloud.com");
    assert(cloud.IsAuthenticated());
    assert(cloud.Upload("1/2/a.bin", kData, sizeof(kData)));
    for (const auto& c : cloud.fake->Calls()) {
        assert(c.host == "eapi.pcloud.com");
        assert(c.auth == "Bearer eu-token");
    }

    TestPCloud other;
    assert(other.LoadTokenJson("{\"access_token\": \"t\", \"hostname\": \"api.pcloud.com.evil.net\"}"));
    assert(other.Host() == "api.pcloud.com");                     // not a pCloud host: ignored
    TestPCloud noHost;
    assert(noHost.LoadTokenJson("{\"access_token\": \"t\"}"));
    assert(noHost.Host() == "api.pcloud.com");
    TestPCloud empty;
    assert(!empty.LoadTokenJson("{\"hostname\": \"eapi.pcloud.com\"}"));
    assert(!empty.IsAuthenticated());
}

// pCloud answers some uploads after more than the transports' default 10 s;
// the provider asks its transport to wait longer for upload replies.
void uploadsGetLongerReplyWait() {
    TestPCloud cloud;
    assert(cloud.fake->options.uploadReplyTimeoutMs == 0);
    cloud.ApplyOptions();
    assert(cloud.fake->options.uploadReplyTimeoutMs == PCloudProvider::kUploadReplyTimeoutMs);
    assert(PCloudProvider::kUploadReplyTimeoutMs >= 30000);
    assert(!cloud.fake->options.allowInsecureHttp && !cloud.fake->options.allowInsecureTls);
}

void helpers() {
    assert(PCloudProvider::IsPCloudHost("api.pcloud.com"));
    assert(PCloudProvider::IsPCloudHost("eapi.pcloud.com"));
    assert(PCloudProvider::IsPCloudHost("p-def3.pcloud.com"));
    assert(!PCloudProvider::IsPCloudHost("pcloud.com"));
    assert(!PCloudProvider::IsPCloudHost(".pcloud.com"));
    assert(!PCloudProvider::IsPCloudHost("evilpcloud.com"));
    assert(!PCloudProvider::IsPCloudHost("api.pcloud.com.evil.net"));
    assert(!PCloudProvider::IsPCloudHost("-api.pcloud.com"));
    assert(!PCloudProvider::IsPCloudHost("a..pcloud.com"));
    assert(!PCloudProvider::IsPCloudHost("API.pcloud.com"));     // callers lower-case first

    assert(PCloudProvider::ParseRfc2822("Thu, 21 Mar 2013 18:31:45 +0000") == 1363890705);
    assert(PCloudProvider::ParseRfc2822("Wed, 02 Oct 2013 14:29:11 -0230") == 1380733151);
    assert(PCloudProvider::ParseRfc2822("21 Mar 2013 18:31:45 +0000") == 1363890705);
    assert(PCloudProvider::ParseRfc2822("not a date") == 0);

    assert(PCloudProvider::ResultCode("{\"result\": 2009, \"error\": \"File not found.\"}") == 2009);
    assert(PCloudProvider::ResultCode("not json") == -1);
    assert(PCloudProvider::ResultCode("") == -1);
    std::string big = "{\n\t\"result\": 0,\n\t\"metadata\": {\"name\": \"" +
                      std::string(10000, 'x') + "\"}}";
    assert(PCloudProvider::ResultCode(big) == 0);
    std::string bigNoResult = "{\"metadata\": \"" + std::string(10000, 'x') + "\"}";
    assert(PCloudProvider::ResultCode(bigNoResult) == -1);
}

} // namespace

int main() {
    helpers();
    uploadsGetLongerReplyWait();
    uploadCreatesMissingFoldersOnce();
    downloadTellsThatTheFolderExists();
    listingTellsWhichFoldersExist();
    uploadRecreatesFoldersDeletedElsewhere();
    uploadNeverWaitsOnMissingFolder();
    emptyFileUploadsAsMultipartPost();
    failedFolderCreateFailsUpload();
    downloadUsesPCloudContentHostOnly();
    existsRemoveAndErrors();
    listingWalksSubfolders();
    rejectedTokenReportsAuthFailure();
    rateLimitedResultIsRetried();
    tokenFileNeedsOnlyAccessTokenAndPicksHost();
    std::puts("pcloud_provider_tests passed");
}
