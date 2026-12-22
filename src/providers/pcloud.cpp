#include "pcloud_provider.h"
#include "http_util.h"
#include "json.h"
#include "log.h"

#include <cctype>
#include <cstdio>
#include <cstring>

using HttpUtil::UrlEncode;
using HttpUtil::HttpResp;

// ── Helpers ────────────────────────────────────────────────────────────────

bool PCloudProvider::IsPCloudHost(const std::string& host) {
    static const std::string kSuffix = ".pcloud.com";
    if (host.size() <= kSuffix.size() ||
        host.compare(host.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
        return false;
    // Each label before the suffix: [a-z0-9]([a-z0-9-]*[a-z0-9])?
    const std::string labels = host.substr(0, host.size() - kSuffix.size());
    size_t start = 0;
    while (start <= labels.size()) {
        size_t dot = labels.find('.', start);
        size_t end = dot == std::string::npos ? labels.size() : dot;
        if (end == start) return false;
        for (size_t i = start; i < end; ++i) {
            char c = labels[i];
            bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            if (!alnum && !(c == '-' && i != start && i != end - 1)) return false;
        }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return true;
}

int PCloudProvider::ResultCode(const std::string& body) {
    // Error replies are a few dozen bytes; a large reply is a listing that
    // starts with "result": 0, so only its first bytes are read.
    if (body.size() <= 4096) {
        Json::Value j = Json::Parse(body);
        if (j.type != Json::Type::Object || !j.has("result") ||
            j["result"].type != Json::Type::Number)
            return -1;
        return (int)j["result"].integer();
    }
    size_t i = 0;
    auto skipWs = [&] {
        while (i < body.size() && (body[i] == ' ' || body[i] == '\t' ||
                                   body[i] == '\r' || body[i] == '\n'))
            ++i;
    };
    skipWs();
    if (i >= body.size() || body[i] != '{') return -1;
    ++i;
    skipWs();
    static const char kKey[] = "\"result\"";
    if (body.compare(i, sizeof(kKey) - 1, kKey) != 0) return -1;
    i += sizeof(kKey) - 1;
    skipWs();
    if (i >= body.size() || body[i] != ':') return -1;
    ++i;
    skipWs();
    if (i >= body.size() || !isdigit((unsigned char)body[i])) return -1;
    int code = 0;
    while (i < body.size() && isdigit((unsigned char)body[i]) && code < 100000)
        code = code * 10 + (body[i++] - '0');
    return code;
}

int64_t PCloudProvider::ParseRfc2822(const std::string& s) {
    // "Thu, 21 Mar 2013 18:31:45 +0000" (the weekday is optional)
    const char* p = s.c_str();
    const char* comma = strchr(p, ',');
    if (comma) p = comma + 1;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[4] = {};
    char zone[8] = {};
    if (sscanf(p, " %d %3s %d %d:%d:%d %7s", &day, mon, &year, &hh, &mm, &ss, zone) < 6)
        return 0;
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int month = 0;
    for (int m = 0; m < 12; ++m)
        if (strcmp(mon, kMonths[m]) == 0) { month = m + 1; break; }
    if (!month || day < 1 || day > 31 || year < 1970 || hh > 23 || mm > 59 || ss > 60)
        return 0;
    // Days since 1970-01-01 (Howard Hinnant's days_from_civil).
    int y = year - (month <= 2 ? 1 : 0);
    int era = y / 400;
    int yoe = y - era * 400;
    int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + doe - 719468;
    int64_t t = days * 86400 + hh * 3600 + mm * 60 + ss;
    if ((zone[0] == '+' || zone[0] == '-') && strlen(zone) == 5) {
        int zh = (zone[1] - '0') * 10 + (zone[2] - '0');
        int zm = (zone[3] - '0') * 10 + (zone[4] - '0');
        int offset = zh * 3600 + zm * 60;
        t -= zone[0] == '+' ? offset : -offset;
    }
    return t;
}

std::string PCloudProvider::AccountFolder(uint32_t accountId) {
    return "/CloudRedirect/" + std::to_string(accountId);
}

std::string PCloudProvider::AppFolder(uint32_t accountId, uint32_t appId) {
    return AccountFolder(accountId) + "/" + std::to_string(appId);
}

// ── CloudProviderBase hooks ────────────────────────────────────────────────

bool PCloudProvider::Init(const std::string& configPath) {
    if (!CloudProviderBase::Init(configPath)) return false;
    ApplyTransportOptions();
    return true;
}

void PCloudProvider::ApplyTransportOptions() {
    if (!m_transport) return;
    TransportOptions opts;
    opts.uploadReplyTimeoutMs = kUploadReplyTimeoutMs;
    m_transport->SetOptions(opts);
}

bool PCloudProvider::IsRateLimited(int status, const std::string& body) const {
    if (status == 429 || status == 500 || status == 502 || status == 503 ||
        status == 504 || status == 509)
        return true;
    // 4xxx: pCloud is rate limiting this client; 5xxx: a server is busy or
    // down. Both say to retry later.
    const int result = ResultCode(body);
    return result >= 4000 && result < 6000;
}

void PCloudProvider::OnTokensLoaded(const std::string& tokenJson) {
    Json::Value j = Json::Parse(tokenJson);
    std::string host = j["hostname"].str();
    for (auto& c : host) c = (char)tolower((unsigned char)c);
    if (host.empty()) {
        LOG("[pCloud] Token file names no API host; using %s", m_apiHost.c_str());
        return;
    }
    if (!IsPCloudHost(host)) {
        LOG("[pCloud] Ignoring API host '%s' from the token file (not a pCloud host); using %s",
            host.c_str(), m_apiHost.c_str());
        return;
    }
    m_apiHost = host;
    LOG("[pCloud] API host %s", m_apiHost.c_str());
}

// ── API calls ──────────────────────────────────────────────────────────────

int PCloudProvider::Call(const char* httpMethod, const std::string& method,
                         const std::string& query, Json::Value* out,
                         const std::string& body, const std::string& contentType) {
    std::string path = "/" + method;
    if (!query.empty()) path += "?" + query;
    HttpResp r = ApiRequest(httpMethod, path, body, contentType);
    if (r.status == 0) return -1;

    Json::Value j = Json::Parse(r.body);
    int result = -1;
    if (j.type == Json::Type::Object && j.has("result") &&
        j["result"].type == Json::Type::Number)
        result = (int)j["result"].integer();

    if (r.status == 401 || result == kLoginRequired || result == kLoginFailed ||
        result == kInvalidToken) {
        LOG("[pCloud] %s: not signed in (HTTP %d, result %d: %s)", method.c_str(),
            r.status, result, j["error"].str().c_str());
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return result >= 0 ? result : -1;
    }
    if (result < 0) {
        LOG("[pCloud] %s: unexpected reply (HTTP %d, %zu bytes)", method.c_str(),
            r.status, r.body.size());
        return -1;
    }
    if (result != 0 && !IsNotFound(result)) {
        LOG("[pCloud] %s failed: result %d (%s)", method.c_str(), result,
            j["error"].str().c_str());
    }
    if (out) *out = std::move(j);
    return result;
}

void PCloudProvider::ForgetFolder(const std::string& folderPath) {
    std::lock_guard<std::mutex> lock(m_foldersMtx);
    if (folderPath.empty()) m_knownFolders.clear();
    else m_knownFolders.erase(folderPath);
}

bool PCloudProvider::CreateFolder(const std::string& folderPath, int& result) {
    Json::Value reply;
    result = Call("GET", "createfolderifnotexists", "path=" + UrlEncode(folderPath), &reply);
    if (result != 0) return false;
    if (reply["created"].boolean()) LOG("[pCloud] Created folder %s", folderPath.c_str());
    std::lock_guard<std::mutex> lock(m_foldersMtx);
    m_knownFolders.insert(folderPath);
    return true;
}

bool PCloudProvider::EnsureFolder(const std::string& folderPath) {
    {
        std::lock_guard<std::mutex> lock(m_foldersMtx);
        if (m_knownFolders.count(folderPath)) return true;
    }
    // Usually the folder or at least its parent exists, so one call is enough.
    int result = 0;
    if (CreateFolder(folderPath, result)) return true;
    if (result != kParentMissing) {
        LOG("[pCloud] Could not create folder %s (result %d)", folderPath.c_str(), result);
        return false;
    }
    // Create "/a", "/a/b", "/a/b/c" in turn: createfolderifnotexists makes
    // one level and fails (2002) when the parent is missing. Levels known to
    // exist are skipped; if one of them was deleted on pCloud since, the
    // next level fails with 2002 and every level is checked again, once.
    for (int pass = 0; pass < 2; ++pass) {
        bool recheck = false;
        size_t pos = 0;
        while (pos < folderPath.size()) {
            size_t next = folderPath.find('/', pos + 1);
            std::string level = folderPath.substr(0, next);
            pos = next == std::string::npos ? folderPath.size() : next;
            if (level.empty() || level == "/") continue;
            {
                std::lock_guard<std::mutex> lock(m_foldersMtx);
                if (m_knownFolders.count(level)) continue;
            }
            if (CreateFolder(level, result)) continue;
            if (result == kParentMissing && pass == 0) {
                ForgetFolder({});
                recheck = true;
                break;
            }
            LOG("[pCloud] Could not create folder %s (result %d)", level.c_str(), result);
            return false;
        }
        if (!recheck) return true;
    }
    return false;
}

int PCloudProvider::UploadFile(const std::string& dir, const std::string& name,
                               const uint8_t* data, size_t len) {
    Json::Value reply;
    int result;
    if (len > 0) {
        // PUT with the file as the body and every parameter in the query.
        // pCloud needs a Content-Length (no chunked encoding), which the
        // transports send for an in-memory body.
        std::string query = "path=" + UrlEncode(dir) + "&filename=" + UrlEncode(name) +
                            "&nopartial=1";
        result = Call("PUT", "uploadfile", query, &reply,
                      std::string((const char*)data, len), "application/octet-stream");
    } else {
        // pCloud rejects an empty PUT body; an empty file goes as a multipart
        // POST, parameters first ("the parameters must come before files").
        static const std::string kBoundary = "----CloudRedirectPCloudBoundary7d3f1b9a";
        std::string quotedName;
        for (char c : name) {
            if (c == '"' || c == '\\') quotedName += '\\';
            quotedName += c;
        }
        auto field = [&](const char* key, const std::string& value) {
            return "--" + kBoundary + "\r\nContent-Disposition: form-data; name=\"" +
                   key + "\"\r\n\r\n" + value + "\r\n";
        };
        std::string body = field("path", dir) + field("filename", name) +
                           field("nopartial", "1") +
                           "--" + kBoundary +
                           "\r\nContent-Disposition: form-data; name=\"content\"; filename=\"" +
                           quotedName + "\"\r\nContent-Type: application/octet-stream\r\n\r\n" +
                           "\r\n--" + kBoundary + "--\r\n";
        result = Call("POST", "uploadfile", "", &reply, body,
                      "multipart/form-data; boundary=" + kBoundary);
    }
    if (result == 0 && reply["metadata"].size() != 1) {
        LOG("[pCloud] uploadfile %s/%s: reply lists %zu files, expected 1",
            dir.c_str(), name.c_str(), reply["metadata"].size());
        return -1;
    }
    return result;
}

// ── ICloudProvider ─────────────────────────────────────────────────────────

bool PCloudProvider::Upload(const std::string& path, const uint8_t* data, size_t len) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty() ||
        appId == kNoAppId) {
        LOG("[PCloudProvider] Upload: bad path '%s'", path.c_str());
        return false;
    }
    if (GetAccessToken().empty()) return false;

    std::string full = AppFolder(accountId, appId) + "/" + relFilename;
    size_t slash = full.rfind('/');
    std::string dir = full.substr(0, slash);
    std::string name = full.substr(slash + 1);

    // Make sure the folder exists before sending the file. pCloud documents an
    // error (2005) for an upload into a missing folder, but it has also left
    // such uploads unanswered until they timed out, on every retry (2026-12-22),
    // so a game's first save never arrived.
    int result = 0;
    for (int pass = 0; pass < 2; ++pass) {
        if (!EnsureFolder(dir)) {
            LOG("[PCloudProvider] Upload FAILED %s (could not create %s)", path.c_str(), dir.c_str());
            return false;
        }
        result = UploadFile(dir, name, data, len);
        if (result == 0) {
            LOG("[PCloudProvider] Uploaded %s (%zu bytes)", path.c_str(), len);
            return true;
        }
        // Missing, or no answer at all: the folder may have been deleted on
        // pCloud since it was last seen, so it is checked again next time.
        if (result == kDirMissing || result == kParentMissing || result < 0) ForgetFolder(dir);
        if (result != kDirMissing && result != kParentMissing) break;
    }
    LOG("[PCloudProvider] Upload FAILED %s (result %d)", path.c_str(), result);
    return false;
}

bool PCloudProvider::Download(const std::string& path, std::vector<uint8_t>& outData) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty() ||
        appId == kNoAppId) {
        LOG("[PCloudProvider] Download: bad path '%s'", path.c_str());
        return false;
    }

    // getfilelink names content servers ("hosts", best first) and a path on
    // them; the link needs no auth header.
    std::string full = AppFolder(accountId, appId) + "/" + relFilename;
    Json::Value link;
    int result = Call("GET", "getfilelink",
                      "path=" + UrlEncode(full) + "&forcedownload=1&skipfilename=1", &link);
    if (result != 0) {
        LOG("[PCloudProvider] Download: no link for %s (result %d)", path.c_str(), result);
        return false;
    }
    {   // So its folder exists: no need to ask before the next upload there.
        std::lock_guard<std::mutex> lock(m_foldersMtx);
        m_knownFolders.insert(full.substr(0, full.rfind('/')));
    }
    const std::string& linkPath = link["path"].str();
    const Json::Value& hosts = link["hosts"];
    if (linkPath.empty() || linkPath[0] != '/' || hosts.size() == 0) {
        LOG("[PCloudProvider] Download: link reply for %s has no path or hosts", path.c_str());
        return false;
    }

    for (size_t i = 0; i < hosts.size() && i < 3; ++i) {
        std::string host = hosts[i].str();
        for (auto& c : host) c = (char)tolower((unsigned char)c);
        if (!IsPCloudHost(host)) {
            LOG("[PCloudProvider] Download: skipping content host '%s' (not a pCloud host)",
                host.c_str());
            continue;
        }
        if (CloudProviderStop::Requested() && i > 0) break;
        HttpResp r = RequestUrl("GET", "https://" + host + linkPath);
        if (r.status == 200) {
            outData.assign(r.body.begin(), r.body.end());
            LOG("[PCloudProvider] Downloaded %s (%zu bytes)", path.c_str(), outData.size());
            return true;
        }
        LOG("[PCloudProvider] Download %s from %s failed: HTTP %d", path.c_str(),
            host.c_str(), r.status);
        if (r.tlsFailure) break;
    }
    LOG("[PCloudProvider] Download FAILED %s", path.c_str());
    return false;
}

bool PCloudProvider::Remove(const std::string& path) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty() ||
        appId == kNoAppId) {
        LOG("[PCloudProvider] Remove: bad path '%s'", path.c_str());
        return false;
    }
    std::string full = AppFolder(accountId, appId) + "/" + relFilename;
    int result = Call("GET", "deletefile", "path=" + UrlEncode(full), nullptr);
    if (IsNotFound(result)) {
        LOG("[PCloudProvider] %s not on pCloud, nothing to delete", path.c_str());
        return true;
    }
    if (result != 0) {
        LOG("[PCloudProvider] Remove FAILED %s (result %d)", path.c_str(), result);
        return false;
    }
    LOG("[PCloudProvider] Removed %s", path.c_str());
    return true;
}

ICloudProvider::ExistsStatus PCloudProvider::CheckExists(const std::string& path) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty() ||
        appId == kNoAppId)
        return ExistsStatus::Error;

    std::string full = AppFolder(accountId, appId) + "/" + relFilename;
    Json::Value reply;
    int result = Call("GET", "stat", "path=" + UrlEncode(full), &reply);
    if (result == 0)
        return reply["metadata"]["isfolder"].boolean() ? ExistsStatus::Missing
                                                       : ExistsStatus::Exists;
    if (IsNotFound(result))
        return ExistsStatus::Missing;
    return ExistsStatus::Error;
}

std::vector<ICloudProvider::FileInfo> PCloudProvider::List(const std::string& prefix) {
    std::vector<FileInfo> result;
    ListChecked(prefix, result);
    return result;
}

bool PCloudProvider::CollectFiles(const Json::Value& contents, const std::string& relPrefix,
                                  std::vector<FileInfo>& out, bool& complete, int depth) {
    if (depth >= MAX_RECURSION_DEPTH) {
        LOG("[pCloud] List: max depth %d reached at '%s', stopping", MAX_RECURSION_DEPTH,
            relPrefix.c_str());
        complete = false;
        return true;
    }
    for (size_t i = 0; i < contents.size(); ++i) {
        const Json::Value& item = contents[i];
        const std::string& name = item["name"].str();
        if (name.empty()) continue;
        std::string rel = relPrefix.empty() ? name : relPrefix + "/" + name;
        if (item["isfolder"].boolean()) {
            CollectFiles(item["contents"], rel, out, complete, depth + 1);
            continue;
        }
        FileInfo fi;
        fi.path = rel;
        fi.size = (uint64_t)item["size"].integer();
        const Json::Value& modified = item["modified"];
        int64_t mtime = modified.type == Json::Type::Number ? modified.integer()
                                                            : ParseRfc2822(modified.str());
        fi.modifiedTime = mtime > 0 ? (uint64_t)mtime : 0;
        out.push_back(std::move(fi));
    }
    return true;
}

bool PCloudProvider::ListChecked(const std::string& prefix, std::vector<FileInfo>& result,
                                 bool* outComplete) {
    result.clear();
    if (outComplete) *outComplete = false;

    uint32_t accountId, appId;
    std::string relPrefix;
    if (!ParsePath(prefix, accountId, appId, relPrefix)) return false;

    // Account-wide listing walks every app folder under {accountId}/.
    const bool accountWide = appId == kNoAppId;
    std::string folder = accountWide ? AccountFolder(accountId) : AppFolder(accountId, appId);
    std::string basePrefix = accountWide
        ? std::to_string(accountId) + "/"
        : std::to_string(accountId) + "/" + std::to_string(appId) + "/";

    Json::Value reply;
    int code = Call("GET", "listfolder",
                    "path=" + UrlEncode(folder) + "&recursive=1&timeformat=timestamp", &reply);
    if (IsNotFound(code)) {
        // Nothing uploaded yet.
        if (outComplete) *outComplete = true;
        return true;
    }
    if (code != 0) {
        LOG("[PCloudProvider] List '%s' failed (result %d)", prefix.c_str(), code);
        return false;
    }

    std::vector<FileInfo> files;
    bool complete = true;
    CollectFiles(reply["metadata"]["contents"], "", files, complete, 0);
    {
        std::lock_guard<std::mutex> lock(m_foldersMtx);
        m_knownFolders.insert(folder);
        for (const auto& f : files) {
            const size_t slash = f.path.rfind('/');
            if (slash != std::string::npos)
                m_knownFolders.insert(folder + "/" + f.path.substr(0, slash));
        }
    }

    std::string normPrefix = relPrefix;
    if (!normPrefix.empty() && normPrefix.back() != '/') normPrefix += '/';
    result.reserve(files.size());
    for (auto& f : files) {
        if (!accountWide && !normPrefix.empty() &&
            f.path.compare(0, normPrefix.size(), normPrefix) != 0)
            continue;
        f.path = basePrefix + f.path;
        result.push_back(std::move(f));
    }

    LOG("[PCloudProvider] List '%s': %zu files (complete=%d)", prefix.c_str(), result.size(),
        (int)complete);
    if (outComplete) *outComplete = complete;
    return true;
}

bool PCloudProvider::ListSubfoldersChecked(const std::string& prefix,
                                           std::vector<std::string>& outFolders) {
    outFolders.clear();

    uint32_t accountId, appId;
    std::string relPrefix;
    if (!ParsePath(prefix, accountId, appId, relPrefix)) {
        LOG("[PCloudProvider] ListSubfolders '%s': unparseable prefix", prefix.c_str());
        return false;
    }
    if (appId != kNoAppId)
        return ICloudProvider::ListSubfoldersChecked(prefix, outFolders);

    // The account folder's own children only: one call, no files.
    Json::Value reply;
    int code = Call("GET", "listfolder",
                    "path=" + UrlEncode(AccountFolder(accountId)) + "&nofiles=1", &reply);
    if (IsNotFound(code)) return true;   // nothing uploaded yet
    if (code != 0) {
        LOG("[PCloudProvider] ListSubfolders '%s' failed (result %d)", prefix.c_str(), code);
        return false;
    }
    const Json::Value& contents = reply["metadata"]["contents"];
    for (size_t i = 0; i < contents.size(); ++i) {
        if (!contents[i]["isfolder"].boolean()) continue;
        const std::string& name = contents[i]["name"].str();
        if (!name.empty()) outFolders.push_back(name);
    }
    LOG("[PCloudProvider] ListSubfolders '%s': %zu folders", prefix.c_str(), outFolders.size());
    return true;
}
