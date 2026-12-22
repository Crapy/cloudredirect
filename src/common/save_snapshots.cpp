#include "save_snapshots.h"
#include "cloud_metadata_paths.h"
#include "file_util.h"
#include "json.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <unordered_set>

namespace fs = std::filesystem;

namespace SaveSnapshots {
namespace {

std::mutex g_rootMutex;
std::string g_root;                          // cloudRoot as passed to Init
std::atomic<bool> g_initialized{false};
std::atomic<int> g_keep{kDefaultKeep};
std::atomic<int> g_sweepGraceSec{15 * 60};

std::mutex g_appMutexesMutex;
std::unordered_map<uint64_t, std::shared_ptr<std::mutex>> g_appMutexes;

std::atomic<uint64_t> g_partSeq{0};

uint64_t PartNonce() {
    static const uint64_t nonce = [] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ rd() ^
               static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    }();
    return nonce;
}

uint64_t NowUnix() { return static_cast<uint64_t>(std::time(nullptr)); }

fs::path AppDir(uint32_t accountId, uint32_t appId) {
    std::string root;
    {
        std::lock_guard<std::mutex> lk(g_rootMutex);
        root = g_root;
    }
    return FileUtil::Utf8ToPath(root) / "snapshots" / std::to_string(accountId) /
           std::to_string(appId);
}

fs::path IndexDir(uint32_t accountId, uint32_t appId) {
    return AppDir(accountId, appId) / "index";
}

fs::path ObjectsDir(uint32_t accountId, uint32_t appId) {
    return AppDir(accountId, appId) / "objects";
}

fs::path ObjectPath(uint32_t accountId, uint32_t appId, const std::string& shaHex) {
    return ObjectsDir(accountId, appId) / shaHex.substr(0, 2) / shaHex;
}

bool IsHexSha(const std::string& s) {
    return s.size() == 40 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

const char* IdKindToken(Kind k) {
    switch (k) {
        case Kind::Auto: return "auto";
        case Kind::Cloud: return "cloud";
        case Kind::Manual: return "manual";
        case Kind::PreRestore: return "prerestore";
    }
    return "auto";
}

bool ReadWholeFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    auto sz = f.tellg();
    if (sz < 0 || static_cast<uint64_t>(sz) > 64ull * 1024 * 1024) return false;
    f.seekg(0);
    out.assign(static_cast<size_t>(sz), '\0');
    if (sz > 0) f.read(out.data(), sz);
    return static_cast<std::streamsize>(f.gcount()) == static_cast<std::streamsize>(sz) || sz == 0;
}

bool ReadWholeBinary(const fs::path& p, std::vector<uint8_t>& out) {
    out.clear();
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    auto sz = f.tellg();
    if (sz < 0) return false;
    f.seekg(0);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0) {
        f.read(reinterpret_cast<char*>(out.data()), sz);
        if (f.gcount() != sz) {
            out.clear();
            return false;
        }
    }
    return true;
}

Json::Value SnapshotToJson(const Snapshot& s) {
    Json::Value root = Json::Object();
    root.objVal["v"] = Json::Number(1);
    root.objVal["id"] = Json::String(s.id);
    root.objVal["created"] = Json::Number(static_cast<double>(s.createdUnix));
    root.objVal["cn"] = Json::Number(static_cast<double>(s.cn));
    root.objVal["kind"] = Json::String(KindName(s.kind));
    root.objVal["label"] = Json::String(s.label);
    root.objVal["machine"] = Json::String(s.machine);
    Json::Value files = Json::Object();
    for (const auto& [name, ref] : s.files) {
        Json::Value f = Json::Object();
        f.objVal["sha"] = Json::String(ShaToHex(ref.sha));
        f.objVal["size"] = Json::Number(static_cast<double>(ref.size));
        f.objVal["ts"] = Json::Number(static_cast<double>(ref.timestamp));
        f.objVal["ps"] = Json::Number(static_cast<double>(ref.persistState));
        f.objVal["pt"] = Json::Number(static_cast<double>(ref.platformsToSync));
        if (!ref.rootToken.empty()) f.objVal["root"] = Json::String(ref.rootToken);
        files.objVal[name] = std::move(f);
    }
    root.objVal["files"] = std::move(files);
    Json::Value tokens = Json::Array();
    for (const auto& t : s.rootTokens) tokens.arrVal.push_back(Json::String(t));
    root.objVal["root_tokens"] = std::move(tokens);
    return root;
}

// Strict: any malformed name or SHA rejects the whole snapshot.
bool ParseSnapshotJson(const std::string& json, Snapshot& out) {
    Json::Value root = Json::Parse(json);
    if (root.type != Json::Type::Object) return false;
    if (root["v"].integer() != 1) return false;
    Snapshot s;
    s.id = root["id"].str();
    if (!IsValidId(s.id)) return false;
    s.createdUnix = static_cast<uint64_t>(root["created"].integer());
    s.cn = static_cast<uint64_t>(root["cn"].integer());
    if (!ParseKind(root["kind"].str(), s.kind)) return false;
    s.label = root["label"].str();
    s.machine = root["machine"].str();
    const Json::Value& files = root["files"];
    if (files.type != Json::Type::Object) return false;
    for (const auto& [name, f] : files.objVal) {
        if (!IsSafeSaveName(name) || f.type != Json::Type::Object) return false;
        FileRef ref;
        if (!HexToSha(f["sha"].str(), ref.sha)) return false;
        ref.size = static_cast<uint64_t>(f["size"].integer());
        ref.timestamp = static_cast<uint64_t>(f["ts"].integer());
        ref.persistState = static_cast<uint32_t>(f["ps"].integer());
        ref.platformsToSync = f.has("pt") ? static_cast<uint32_t>(f["pt"].integer())
                                          : 0xFFFFFFFFu;
        ref.rootToken = f["root"].str();
        s.files.emplace(name, std::move(ref));
    }
    const Json::Value& tokens = root["root_tokens"];
    if (tokens.type == Json::Type::Array) {
        for (const auto& t : tokens.arrVal)
            if (t.type == Json::Type::String && !t.strVal.empty()) s.rootTokens.push_back(t.strVal);
    }
    out = std::move(s);
    return true;
}

void TouchObject(const fs::path& p) {
    std::error_code ec;
    fs::last_write_time(p, fs::file_time_type::clock::now(), ec);
}

// Content-addressed: an object that already exists already holds these bytes.
bool WriteObject(uint32_t accountId, uint32_t appId, const std::vector<uint8_t>& sha,
                 const std::vector<uint8_t>& data) {
    const std::string hex = ShaToHex(sha);
    const fs::path finalPath = ObjectPath(accountId, appId, hex);
    std::error_code ec;
    fs::create_directories(finalPath.parent_path(), ec);
    if (ec) {
        LOG("[Snapshots] cannot create %s: %s",
            FileUtil::PathToUtf8(finalPath.parent_path()).c_str(), ec.message().c_str());
        return false;
    }
    if (fs::is_regular_file(finalPath, ec)) {
        TouchObject(finalPath);
        return true;
    }
    // Unique temp name: two writers of one object never share a temp file.
    fs::path part = finalPath;
    part += ".part." + std::to_string(PartNonce()) + "." +
            std::to_string(g_partSeq.fetch_add(1, std::memory_order_relaxed));
    static const uint8_t kEmpty = 0;
    const void* bytes = data.empty() ? static_cast<const void*>(&kEmpty) : data.data();
    if (!FileUtil::AtomicWriteBinary(FileUtil::PathToUtf8(part), bytes, data.size())) {
        fs::remove(part, ec);
        return false;
    }
    fs::rename(part, finalPath, ec);
    if (ec) {
        std::error_code ec2;
        const bool exists = fs::is_regular_file(finalPath, ec2);
        fs::remove(part, ec2);
        if (!exists) {
            LOG("[Snapshots] cannot store object %s: %s", hex.c_str(), ec.message().c_str());
            return false;
        }
    }
    return true;
}

std::vector<fs::path> ListIndexFiles(uint32_t accountId, uint32_t appId) {
    std::vector<fs::path> out;
    std::error_code ec;
    const fs::path dir = IndexDir(accountId, appId);
    if (!fs::is_directory(dir, ec)) return out;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        const fs::path& p = it->path();
        if (p.extension() != ".json") continue;
        out.push_back(p);
    }
    return out;
}

bool ParseU32(const std::string& s, uint32_t& out) {
    if (s.empty() || s.size() > 10) return false;
    if (s.find_first_not_of("0123456789") != std::string::npos) return false;
    unsigned long long v = std::stoull(s);
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

} // namespace

const char* KindName(Kind k) {
    switch (k) {
        case Kind::Auto: return "auto";
        case Kind::Cloud: return "cloud";
        case Kind::Manual: return "manual";
        case Kind::PreRestore: return "pre-restore";
    }
    return "auto";
}

bool ParseKind(const std::string& s, Kind& out) {
    if (s == "auto") { out = Kind::Auto; return true; }
    if (s == "cloud") { out = Kind::Cloud; return true; }
    if (s == "manual") { out = Kind::Manual; return true; }
    if (s == "pre-restore") { out = Kind::PreRestore; return true; }
    return false;
}

uint64_t Snapshot::TotalSize() const {
    uint64_t total = 0;
    for (const auto& [name, ref] : files) total += ref.size;
    return total;
}

std::string ShaToHex(const std::vector<uint8_t>& sha) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(sha.size() * 2);
    for (uint8_t b : sha) {
        out += kHex[b >> 4];
        out += kHex[b & 0x0F];
    }
    return out;
}

bool HexToSha(const std::string& hex, std::vector<uint8_t>& out) {
    if (!IsHexSha(hex)) return false;
    out.assign(20, 0);
    for (size_t i = 0; i < 20; ++i) {
        auto nib = [](char c) -> uint8_t {
            return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
        };
        out[i] = static_cast<uint8_t>((nib(hex[2 * i]) << 4) | nib(hex[2 * i + 1]));
    }
    return true;
}

void Init(const std::string& cloudRoot, int keepAuto) {
    {
        std::lock_guard<std::mutex> lk(g_rootMutex);
        g_root = cloudRoot;
    }
    if (keepAuto < 0) keepAuto = kDefaultKeep;
    if (keepAuto > kMaxKeep) keepAuto = kMaxKeep;
    g_keep.store(keepAuto);
    g_initialized.store(!cloudRoot.empty());
}

bool IsInitialized() { return g_initialized.load(); }
int KeepAuto() { return g_keep.load(); }

std::shared_ptr<std::mutex> AppMutex(uint32_t accountId, uint32_t appId) {
    const uint64_t key = CloudIntercept::MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lk(g_appMutexesMutex);
    auto& m = g_appMutexes[key];
    if (!m) m = std::make_shared<std::mutex>();
    return m;
}

bool IsValidId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool IsSafeSaveName(const std::string& name) {
    if (name.empty() || name.size() > 1024) return false;
    if (name[0] == '/') return false;
    if (name.size() >= 2 && name[1] == ':') return false;   // drive-qualified
    for (char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F || ch == '\\') return false;
    }
    size_t start = 0;
    while (start <= name.size()) {
        size_t slash = name.find('/', start);
        const size_t end = slash == std::string::npos ? name.size() : slash;
        const std::string seg = name.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return !CloudIntercept::IsReservedBlobFilename(name);
}

bool SameFiles(const FileMap& a, const FileMap& b) {
    if (a.size() != b.size()) return false;
    for (const auto& [name, ref] : a) {
        auto it = b.find(name);
        if (it == b.end() || it->second.sha != ref.sha) return false;
    }
    return true;
}

bool HasObject(uint32_t accountId, uint32_t appId, const std::vector<uint8_t>& sha) {
    if (sha.size() != 20) return false;
    std::error_code ec;
    return fs::is_regular_file(ObjectPath(accountId, appId, ShaToHex(sha)), ec);
}

bool ReadObject(uint32_t accountId, uint32_t appId, const std::vector<uint8_t>& sha,
                std::vector<uint8_t>& out) {
    out.clear();
    if (sha.size() != 20 || !IsInitialized()) return false;
    std::vector<uint8_t> data;
    if (!ReadWholeBinary(ObjectPath(accountId, appId, ShaToHex(sha)), data)) return false;
    if (FileUtil::SHA1(data.data(), data.size()) != sha) {
        LOG("[Snapshots] app %u: object %s is corrupt", appId, ShaToHex(sha).c_str());
        return false;
    }
    out = std::move(data);
    return true;
}

CaptureResult Capture(uint32_t accountId, uint32_t appId,
                      const CaptureRequest& req, const ContentSource& source) {
    CaptureResult r;
    if (!IsInitialized()) { r.error = "snapshots are not initialized"; return r; }
    if (req.files.empty()) { r.error = "no save files to snapshot"; return r; }
    for (const auto& [name, ref] : req.files) {
        if (!IsSafeSaveName(name)) { r.error = "unsafe file name: " + name; return r; }
        if (ref.sha.size() != 20) { r.error = "no SHA for " + name; return r; }
    }
    if (req.skipIfSameAsNewest) {
        auto existing = List(accountId, appId);
        if (!existing.empty() && SameFiles(existing.front().files, req.files)) {
            r.ok = true;
            r.skippedDuplicate = true;
            r.id = existing.front().id;
            return r;
        }
    }

    FileMap kept;
    for (const auto& [name, ref] : req.files) {
        FileRef stored = ref;
        const fs::path obj = ObjectPath(accountId, appId, ShaToHex(ref.sha));
        std::error_code ec;
        if (fs::is_regular_file(obj, ec)) {
            // Keep it young so a sweep in another process can't race this capture.
            TouchObject(obj);
            auto sz = fs::file_size(obj, ec);
            if (!ec) stored.size = sz;
            kept.emplace(name, std::move(stored));
            continue;
        }
        std::vector<uint8_t> data;
        Fetch f = Fetch::Error;
        try {
            if (source) f = source(name, ref, data);
        } catch (const std::exception& e) {
            LOG("[Snapshots] app %u: reading %s threw: %s", appId, name.c_str(), e.what());
        }
        if ((f == Fetch::Missing && req.allowMissing) || (f == Fetch::Error && req.allowUnreadable)) {
            r.droppedMissing.push_back(name);
            continue;
        }
        if (f != Fetch::Ok) {
            r.error = std::string(f == Fetch::Missing ? "content is missing for "
                                                      : "cannot read content of ") + name;
            return r;
        }
        if (FileUtil::SHA1(data.data(), data.size()) != ref.sha) {
            r.error = "content of " + name + " does not match its SHA";
            return r;
        }
        if (!WriteObject(accountId, appId, ref.sha, data)) {
            r.error = "cannot store content of " + name;
            r.cannotStore = true;
            return r;
        }
        stored.size = data.size();
        kept.emplace(name, std::move(stored));
    }
    if (kept.empty()) {
        r.error = "none of the save files could be read";
        return r;
    }

    Snapshot s;
    s.createdUnix = NowUnix();
    s.cn = req.cn;
    s.kind = req.kind;
    s.label = req.label;
    s.machine = req.machine;
    s.files = std::move(kept);
    s.rootTokens = req.rootTokens;

    std::error_code ec;
    const fs::path indexDir = IndexDir(accountId, appId);
    fs::create_directories(indexDir, ec);
    if (ec) {
        r.error = "cannot create snapshot folder: " + ec.message();
        r.cannotStore = true;
        return r;
    }
    const std::string base = std::to_string(s.createdUnix) + "-" + std::to_string(s.cn) +
                             "-" + IdKindToken(s.kind);
    std::string id = base;
    for (int n = 2; fs::exists(indexDir / (id + ".json"), ec); ++n)
        id = base + "-" + std::to_string(n);
    s.id = id;

    const std::string json = Json::Stringify(SnapshotToJson(s));
    if (!FileUtil::AtomicWriteText(FileUtil::PathToUtf8(indexDir / (id + ".json")), json)) {
        r.error = "cannot write snapshot index";
        r.cannotStore = true;
        return r;
    }
    LOG("[Snapshots] app %u: saved %s snapshot %s (CN %llu, %zu file(s)%s)",
        appId, KindName(s.kind), id.c_str(), (unsigned long long)s.cn, s.files.size(),
        r.droppedMissing.empty() ? "" : ", some missing files skipped");
    r.ok = true;
    r.id = id;
    return r;
}

std::vector<Snapshot> List(uint32_t accountId, uint32_t appId) {
    std::vector<Snapshot> out;
    if (!IsInitialized()) return out;
    for (const auto& p : ListIndexFiles(accountId, appId)) {
        std::string json;
        Snapshot s;
        if (!ReadWholeFile(p, json) || !ParseSnapshotJson(json, s)) {
            LOG("[Snapshots] app %u: skipping unreadable index %s",
                appId, FileUtil::PathToUtf8(p).c_str());
            continue;
        }
        if (FileUtil::PathToUtf8(p.stem()) != s.id) continue;  // renamed by hand
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const Snapshot& a, const Snapshot& b) {
        if (a.createdUnix != b.createdUnix) return a.createdUnix > b.createdUnix;
        return a.id > b.id;
    });
    return out;
}

uint64_t DiskBytes(uint32_t accountId, uint32_t appId) {
    uint64_t total = 0;
    std::error_code ec;
    const fs::path dir = ObjectsDir(accountId, appId);
    if (!fs::is_directory(dir, ec)) return 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (it->is_regular_file(fec)) {
            auto sz = it->file_size(fec);
            if (!fec) total += sz;
        }
    }
    return total;
}

std::vector<AppSummary> ListApps(uint32_t accountId) {
    std::vector<AppSummary> out;
    if (!IsInitialized()) return out;
    std::string root;
    {
        std::lock_guard<std::mutex> lk(g_rootMutex);
        root = g_root;
    }
    const fs::path acctDir = FileUtil::Utf8ToPath(root) / "snapshots" / std::to_string(accountId);
    std::error_code ec;
    if (!fs::is_directory(acctDir, ec)) return out;
    for (fs::directory_iterator it(acctDir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (!it->is_directory(dec)) continue;
        uint32_t appId = 0;
        if (!ParseU32(FileUtil::PathToUtf8(it->path().filename()), appId) || appId == 0) continue;
        auto snaps = List(accountId, appId);
        if (snaps.empty()) continue;
        AppSummary s;
        s.appId = appId;
        s.count = snaps.size();
        s.latestCreated = snaps.front().createdUnix;
        s.diskBytes = DiskBytes(accountId, appId);
        out.push_back(s);
    }
    std::sort(out.begin(), out.end(),
              [](const AppSummary& a, const AppSummary& b) { return a.appId < b.appId; });
    return out;
}

bool Load(uint32_t accountId, uint32_t appId, const std::string& id, Snapshot& out) {
    if (!IsInitialized() || !IsValidId(id)) return false;
    std::string json;
    if (!ReadWholeFile(IndexDir(accountId, appId) / (id + ".json"), json)) return false;
    Snapshot s;
    if (!ParseSnapshotJson(json, s) || s.id != id) return false;
    out = std::move(s);
    return true;
}

bool Exists(uint32_t accountId, uint32_t appId, const std::string& id) {
    if (!IsInitialized() || !IsValidId(id)) return false;
    std::error_code ec;
    return fs::is_regular_file(IndexDir(accountId, appId) / (id + ".json"), ec);
}

bool HasSnapshotOf(uint32_t accountId, uint32_t appId, const FileMap& files) {
    for (const auto& s : List(accountId, appId)) {
        if ((s.kind == Kind::Auto || s.kind == Kind::Cloud) && SameFiles(s.files, files)) return true;
    }
    return false;
}

bool Delete(uint32_t accountId, uint32_t appId, const std::string& id) {
    if (!IsInitialized() || !IsValidId(id)) return false;
    std::error_code ec;
    const bool removed = fs::remove(IndexDir(accountId, appId) / (id + ".json"), ec);
    if (!removed || ec) return false;
    LOG("[Snapshots] app %u: deleted snapshot %s", appId, id.c_str());
    SweepObjects(accountId, appId);
    return true;
}

void PruneAuto(uint32_t accountId, uint32_t appId, int keep) {
    if (!IsInitialized() || keep < 0) return;
    int seen = 0;
    for (const auto& s : List(accountId, appId)) {
        if (s.kind != Kind::Auto && s.kind != Kind::Cloud) continue;
        if (++seen <= keep) continue;
        std::error_code ec;
        fs::remove(IndexDir(accountId, appId) / (s.id + ".json"), ec);
        LOG("[Snapshots] app %u: pruned snapshot %s", appId, s.id.c_str());
    }
    SweepObjects(accountId, appId);
}

void SweepObjects(uint32_t accountId, uint32_t appId) {
    if (!IsInitialized()) return;
    std::unordered_set<std::string> referenced;
    for (const auto& p : ListIndexFiles(accountId, appId)) {
        std::string json;
        Snapshot s;
        if (!ReadWholeFile(p, json) || !ParseSnapshotJson(json, s)) {
            // An index we can't read may still reference objects: keep everything.
            LOG("[Snapshots] app %u: sweep skipped, unreadable index %s",
                appId, FileUtil::PathToUtf8(p).c_str());
            return;
        }
        for (const auto& [name, ref] : s.files) referenced.insert(ShaToHex(ref.sha));
    }

    const fs::path objects = ObjectsDir(accountId, appId);
    std::error_code ec;
    if (!fs::is_directory(objects, ec)) return;
    const auto now = fs::file_time_type::clock::now();
    const auto grace = std::chrono::seconds(g_sweepGraceSec.load());
    size_t removed = 0;
    std::vector<fs::path> shardDirs;
    for (fs::directory_iterator shard(objects, ec), end; !ec && shard != end; shard.increment(ec)) {
        std::error_code sec;
        if (!shard->is_directory(sec)) continue;
        shardDirs.push_back(shard->path());
        std::vector<fs::path> doomed;
        for (fs::directory_iterator it(shard->path(), sec), e2; !sec && it != e2; it.increment(sec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec)) continue;
            const std::string name = FileUtil::PathToUtf8(it->path().filename());
            if (IsHexSha(name) && referenced.count(name)) continue;
            auto mtime = fs::last_write_time(it->path(), fec);
            if (fec) continue;
            if (now - mtime < grace) continue;
            doomed.push_back(it->path());
        }
        for (const auto& p : doomed) {
            std::error_code rec;
            if (fs::remove(p, rec)) ++removed;
        }
    }
    for (const auto& d : shardDirs) {
        std::error_code dec;
        if (fs::is_empty(d, dec) && !dec) fs::remove(d, dec);
    }
    if (removed > 0)
        LOG("[Snapshots] app %u: removed %zu unreferenced object(s)", appId, removed);
}

#ifdef CLOUDREDIRECT_TESTING
void SetSweepGraceSecondsForTesting(int seconds) { g_sweepGraceSec.store(seconds); }
#endif

} // namespace SaveSnapshots
