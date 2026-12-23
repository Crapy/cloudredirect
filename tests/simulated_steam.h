#pragma once
// Devices that share a cloud, for tests: a cloud in a temp folder that can refuse uploads,
// and a Steam that drives the real Cloud RPC handlers and CloudRedirect's local server.
//
// Every Steam session is its own process, so only what is on disk survives, as after a real
// restart. FakeSteam follows Steam's own client code (builds 1794424036 and 1797451042):
//  - a file counts as synced once it is handed over; the result of
//    CompleteAppUploadBatchBlocking is ignored;
//  - a listed file that differs from the synced version is downloaded over the
//    local one, unless the local one changed too (a conflict). It looks for changes when
//    a game was quit; until then it knows nothing of files that it doesn't sync;
//  - what it couldn't download it still wants the next time, whatever the list says then;
//  - a file listed as deleted is deleted locally;
//  - a synced file missing from a full (non-delta) list is forgotten: it stays on
//    disk but no longer syncs;
//  - its records of all this are saved once a sync or an upload has ended.
//
// Included by one source file per program: it also has what the handlers use from the
// platform layer.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "rpc_handlers.h"
#include "app_state.h"
#include "cloud_intercept.h"
#include "cloud_provider.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"
#include "file_util.h"
#include "http_server.h"
#include "json.h"
#include "local_disk_provider.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "log.h"
#include "pending_ops_journal.h"
#include "save_snapshots.h"
#include "steam_kv_injector.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace SteamKvInjector { inline std::atomic<uint32_t> maxFiles{0}; }   // files a game may have in the cloud

namespace fs = std::filesystem;
using Files = std::map<std::string, std::string>;   // name -> content

namespace {

constexpr uint32_t kAccount = 4242;
constexpr uint64_t kClientId = 77;
constexpr int kKilled = 9;   // exit code of a session that an obstacle ended

int g_failures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

std::string g_self;    // this program
fs::path g_tmp;        // shared by a scenario's sessions
fs::path g_device;     // this device's own folder
std::string g_cloud;   // the cloud folder this session uses

std::string ReadAll(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// What happened, for a program that judges it afterwards. Called on any thread.
struct Watcher {
    virtual ~Watcher() = default;
    // The game wrote or (nullopt) deleted a save.
    virtual void Played(const std::string& name, const std::optional<std::string>& before,
                        const std::optional<std::string>& now) = 0;
    // Steam replaced or deleted a save of the player's.
    virtual void Replaced(uint32_t app, const std::string& name,
                          const std::optional<std::string>& before,
                          const std::optional<std::string>& now, bool playerChose) = 0;
    virtual void Synced(uint64_t cn) = 0;
    virtual void KeptOwn() = 0;                             // the player chose this device's saves
    virtual void Published(const std::string& list) = 0;    // a new list is in the cloud
};
Watcher* g_watcher = nullptr;

// ── Files that are in use ──────────────────────────────────────────────────

// As if Steam were killed, or the power went.
[[noreturn]] void EndHere() { std::_Exit(g_failures ? 1 : kKilled); }

// Something has files of CloudRedirect's open, or ends the process while it is at one.
struct Obstacle {
    std::string file;          // part of the path, with '/'
    int from = 1;              // counting the attempts at such files, from this one on ...
    int times = 0;             // ... so many of them; 0: until the session ends
    bool reading = true, writing = true, removing = true;   // which of these it prevents
    bool kills = false;
    // The power goes: what CloudRedirect changed last isn't on the disk yet. Steam and the cloud
    // can know of it already.
    bool cutsPower = false;
    int seen = 0;
};
std::mutex g_obstaclesMtx;
std::vector<Obstacle> g_obstacles;
std::vector<std::pair<fs::path, std::optional<std::string>>> g_notOnDisk;   // and what was there before
thread_local bool t_unhindered = false;   // for what a test itself looks up

// While something happens and the watcher is told: no other thread ends the process halfway.
std::mutex g_happeningMtx;
thread_local bool t_happening = false;
struct Happening {
    Happening() : lock(g_happeningMtx) { t_happening = true; }
    ~Happening() { t_happening = false; }
    std::lock_guard<std::mutex> lock;
};

bool IsInTheWay(FileOp op, const std::string& path) {
    if (t_unhindered) return false;
    std::string file = path;
    std::replace(file.begin(), file.end(), '\\', '/');
    for (size_t at; (at = file.find("//")) != std::string::npos;) file.erase(at, 1);
    bool blocked = false, kills = false;
    std::unique_lock<std::mutex> lock(g_obstaclesMtx);
    for (auto& o : g_obstacles) {
        if (file.find(o.file) == std::string::npos ||
            !(op == FileOp::Read ? o.reading : op == FileOp::Write ? o.writing : o.removing)) continue;
        if (++o.seen < o.from || (o.times && o.seen >= o.from + o.times)) continue;
        (o.kills || o.cutsPower ? kills : blocked) = true;
    }
    if (kills) {
        const bool powerCut = std::any_of(g_obstacles.begin(), g_obstacles.end(),
                                          [](const Obstacle& o) { return o.cutsPower; });
        lock.unlock();
        if (!t_happening) g_happeningMtx.lock();
        lock.lock();
        for (size_t i = powerCut ? g_notOnDisk.size() : 0; i-- > 0;) {
            const auto& [changed, before] = g_notOnDisk[i];
            std::error_code ec;
            if (before) std::ofstream(changed, std::ios::binary) << *before;
            else fs::remove(changed, ec);
        }
        EndHere();
    }
    if (!blocked && op != FileOp::Read && file.find("/cr/") != std::string::npos) {
        // Writing a file also brings to the disk whatever happened before in its folder. Its own
        // new place only gets there with the next one, except for the list of what is waiting.
        if (op == FileOp::Write) g_notOnDisk.clear();
        const fs::path changed = FileUtil::Utf8ToPath(path);
        std::error_code ec;
        if (file.find("/publish_pending.") == std::string::npos || op == FileOp::Remove)
            g_notOnDisk.emplace_back(changed, fs::is_regular_file(changed, ec)
                ? std::optional<std::string>(ReadAll(changed)) : std::nullopt);
    }
    return blocked;
}
// It has this file of CloudRedirect's for a game open for good, so that nobody can replace or
// remove it.
Obstacle InUse(uint32_t app, const std::string& name) {
    Obstacle o;
    o.file = "/storage/" + std::to_string(kAccount) + "/" + std::to_string(app) + "/" + name;
    o.reading = false;
    return o;
}
// Nor read it.
Obstacle Locked(uint32_t app, const std::string& name) {
    Obstacle o = InUse(app, name);
    o.reading = true;
    return o;
}
// From now on. Attempts are counted anew.
void PutInTheWay(std::vector<Obstacle> obstacles) {
    std::lock_guard<std::mutex> lock(g_obstaclesMtx);
    g_obstacles = std::move(obstacles);
    FileInUseForTesting() = IsInTheWay;
}

// ── The cloud ──────────────────────────────────────────────────────────────

struct Cloud : LocalDiskProvider {
    static inline std::atomic<bool> refusesUploads{false};
    static inline std::atomic<int> refuseNext{0};        // then accepts again
    static inline std::atomic<bool> refusesState{false};  // files arrive, the list doesn't
    static inline std::atomic<bool> unreachable{false};
    static inline std::atomic<int> stateUploads{0};
    static inline std::atomic<bool> losesAnswer{false};   // the list arrives, but says it didn't
    // The next save arrives, but says it didn't, and nothing works after that. (The list is
    // also written when a game is started; that doesn't count.)
    static inline std::atomic<bool> goesDown{false};
    static inline std::atomic<bool> holdsUploads{false};  // save files wait until it's off
    static inline std::atomic<int> takesMs{0};            // for each request
    // Runs just before the Nth read of a published list, counted down from here.
    static inline std::atomic<int> readsUntilInterruption{0};
    static inline std::function<void()> interruption;
    static inline std::function<void()> beforeNumber;     // before the next read of a change number
    static inline std::function<void(const std::string&)> beforeRemove;   // of this file

    static void TakeTime() {
        if (takesMs) std::this_thread::sleep_for(std::chrono::milliseconds(takesMs));
    }
    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        TakeTime();
        if (unreachable || refusesUploads) return false;
        if (refuseNext > 0) { --refuseNext; return false; }
        if (path.find("/blobs/") != std::string::npos)
            for (int i = 0; holdsUploads && i < 6000; ++i)   // a minute at most
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (path.find("/state.cloudredirect") == std::string::npos)
            return LocalDiskProvider::Upload(path, data, len);
        if (refusesState) return false;
        ++stateUploads;
        Happening published;
        std::vector<uint8_t> before;
        const auto cnOf = [](const auto* text, size_t size) {
            return Json::Parse(std::string(reinterpret_cast<const char*>(text), size))["cn"].integer();
        };
        const bool newSave = !LocalDiskProvider::Download(path, before) ||
                             cnOf(before.data(), before.size()) != cnOf(data, len);
        const bool stored = LocalDiskProvider::Upload(path, data, len);
        if (stored && g_watcher)
            g_watcher->Published(std::string(reinterpret_cast<const char*>(data), len));
        if (losesAnswer || (goesDown && newSave)) {
            unreachable = goesDown && newSave;
            return false;
        }
        return stored;
    }
    bool Download(const std::string& path, std::vector<uint8_t>& out) override {
        TakeTime();
        if (path.find("/state.cloudredirect") != std::string::npos &&
            readsUntilInterruption > 0 && --readsUntilInterruption == 0) interruption();
        if (beforeNumber && path.find("/cn.cloudredirect") != std::string::npos)
            std::exchange(beforeNumber, nullptr)();
        return !unreachable && LocalDiskProvider::Download(path, out);
    }
    bool Remove(const std::string& path) override {
        if (beforeRemove) beforeRemove(path);
        return LocalDiskProvider::Remove(path);
    }
    ExistsStatus CheckExists(const std::string& path) override {
        TakeTime();
        return unreachable ? ExistsStatus::Error : LocalDiskProvider::CheckExists(path);
    }
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& files,
                     bool* complete) override {
        TakeTime();
        return !unreachable && LocalDiskProvider::ListChecked(prefix, files, complete);
    }
};

std::string Hex(const std::vector<uint8_t>& sha) {
    std::string out;
    char buf[3];
    for (uint8_t b : sha) { std::snprintf(buf, sizeof(buf), "%02x", b); out += buf; }
    return out;
}
std::string ShaOf(const std::string& s) { return Hex(FileUtil::SHA1(s.data(), s.size())); }

// Whole or not at all: a session can end at any moment.
void WriteAll(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    static std::atomic<int> seq{0};
    const fs::path fresh = g_device / "writing" / std::to_string(++seq);
    fs::create_directories(fresh.parent_path());
    std::ofstream(fresh, std::ios::binary) << content;
    fs::rename(fresh, path);
}

fs::path CloudBlob(uint32_t app, const std::string& name, const std::string& sha) {
    return g_tmp / g_cloud / std::to_string(kAccount) / std::to_string(app) / "blobs" / name / sha;
}

// What another device would get: the published list with each file's content.
// A listed file whose content isn't there reads as "<missing>".
Files CloudFiles(uint32_t app, uint64_t* cn = nullptr) {
    if (cn) *cn = 0;
    Files out;
    auto fetched = CloudStorage::FetchCloudState(kAccount, app);
    if (fetched.status != CloudStorage::StateFetchStatus::Ok) return out;
    if (cn) *cn = fetched.state.cn;
    for (const auto& [name, entry] : fetched.state.files) {
        const fs::path blob = CloudBlob(app, name, Hex(entry.sha));
        out[name] = fs::exists(blob) ? ReadAll(blob) : "<missing>";
    }
    return out;
}

// ── Steam ──────────────────────────────────────────────────────────────────

// Steam waits 10 s for an answer; after that it gets one without the cloud. Here it waits
// much longer, or a scenario would end up testing that instead on a slow machine. The
// scenarios about that limit set their own.
std::chrono::milliseconds g_steamWaits = std::chrono::minutes(5);

template <typename Handler>
CloudIntercept::RpcResult Call(Handler handler, uint32_t app, const PB::Writer& request) {
    const auto& bytes = request.Data();
    CloudProviderBudget::Scope steamWaits(g_steamWaits);
    return handler(app, PB::Parse(bytes.data(), bytes.size()));
}

std::string Text(const PB::Field& f) { return {reinterpret_cast<const char*>(f.data), f.dataLen}; }

// One request to CloudRedirect's local server. Returns the HTTP status, 0 without an answer.
int Http(const std::string& method, const std::string& host, const std::string& path,
         const std::string& body, std::string* content = nullptr) {
#ifdef _WIN32
    const auto end = [](SOCKET s) { closesocket(s); };
#else
    const auto end = [](int s) { close(s); };
#endif
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(std::atoi(host.substr(host.find(':') + 1).c_str())));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // The server only answers its own process, and can take a new connection for a stranger's.
    for (int attempt = 0; attempt < 20; ++attempt) {
        const auto s = socket(AF_INET, SOCK_STREAM, 0);
        std::string answer;
        if (connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0) {
            const std::string request = method + " " + path + " HTTP/1.1\r\nHost: " + host +
                "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
            send(s, request.data(), static_cast<int>(request.size()),
#ifdef _WIN32
                 0);
#else
                 MSG_NOSIGNAL);
#endif
            char chunk[4096];
            for (;;) {
                const auto got = recv(s, chunk, sizeof(chunk), 0);
                if (got <= 0) break;
                answer.append(chunk, static_cast<size_t>(got));
            }
        }
        end(s);
        const size_t headers = answer.find("\r\n\r\n");
        if (headers == std::string::npos) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (content) *content = answer.substr(headers + 4);
        return std::atoi(answer.substr(answer.find(' ') + 1).c_str());
    }
    return 0;
}

// For what Steam does out of turn.
int32_t BeginUploadOf(uint32_t app, const std::string& name) {
    PB::Writer begin;
    begin.WriteVarint(1, app);
    begin.WriteString(3, name);
    return Call(CloudIntercept::HandleBeginBatch, app, begin).eresult;
}

class FakeSteam {
public:
    std::function<void()> beforeBatch;      // between the changelist and the upload
    std::function<void()> beforeComplete;   // between the last file and CompleteBatch
    // Steam gives up after handing over this many files, and reports the failure.
    size_t stopsAfter = SIZE_MAX;
    // Steam reports a failure although it handed over everything.
    bool reportsFailure = false;
    bool conflict = false;        // Steam would ask which save to keep
    enum class Player { DoesNotAnswer, TakesTheCloudOnes, KeepsOwn } onConflict = Player::DoesNotAnswer;
    bool uploadRefused = false;   // BeginAppUploadBatch failed: files stay pending
    // Without a list there is no upload either; the scenarios try all the same.
    bool uploadsWithoutList = true;
    std::vector<uint32_t> operationsAtLaunch;

    explicit FakeSteam(uint32_t app) : app_(app) {
        LocalStorage::InitApp(kAccount, app);
        LocalMetadataStore::InitApp(kAccount, app);
        const auto saved = Json::Parse(ReadAll(StatePath()));
        cn_ = static_cast<uint64_t>(saved["cn"].integer());
        for (const auto& [name, sha] : saved["synced"].objVal) synced_[name] = sha.str();
        for (const auto& name : saved["seen"].arrVal) seen_.insert(name.str());
        for (const auto& [name, sha] : saved["wanted"].objVal) wanted_[name] = sha.str();
    }

    // The save files in the game's folder: what the player actually has.
    Files Game() const {
        Files out;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(GameDir(), ec))
            out[FileUtil::PathToUtf8(e.path().filename())] = ReadAll(e.path());
        return out;
    }
    bool Syncs(const std::string& name) const { return synced_.count(name) > 0; }

    // Steam's check at startup, before a launch and before an exit upload. False: it says
    // that it couldn't sync.
    bool Sync() {
        PB::Writer request;
        request.WriteVarint(1, app_);
        request.WriteVarint(2, cn_);
        const auto answer = Call(CloudIntercept::HandleGetChangelist, app_, request);
        if (answer.eresult != CloudIntercept::kEResultOK) return false;

        const auto& bytes = answer.body.Data();
        const auto fields = PB::Parse(bytes.data(), bytes.size());
        uint64_t cn = 0;
        bool full = true;
        std::map<std::string, std::pair<std::string, bool>> listed;   // name -> sha, deleted
        for (const auto& f : fields) {
            if (f.fieldNum == 1) cn = f.varintVal;
            if (f.fieldNum == 3) full = f.varintVal == 0;
            if (f.fieldNum != 2) continue;
            std::string name, sha;
            bool deleted = false;
            for (const auto& s : PB::Parse(f.data, f.dataLen)) {
                if (s.fieldNum == 1) name = Text(s);
                if (s.fieldNum == 2) sha = Hex({s.data, s.data + s.dataLen});
                if (s.fieldNum == 5) deleted = s.varintVal == 2;
            }
            listed[name] = {sha, deleted};
        }
        if (full) wanted_.clear();
        const std::set<std::string> all = Names(listed);
        for (const auto& [name, sha] : wanted_) listed.insert({name, {sha, false}});
        wanted_.clear();
        const Files game = Game();
        // What the player is asked about: files that changed here and in the cloud.
        std::set<std::string> disputed;
        for (const auto& [name, file] : listed) {
            const auto& [sha, deleted] = file;
            const auto mine = game.find(name);
            const auto known = synced_.find(name);
            if (mine == game.end() || !seen_.count(name) || ShaOf(mine->second) == sha) continue;
            if (known != synced_.end() && (known->second == sha || known->second == ShaOf(mine->second))) continue;
            if (!deleted || onConflict != Player::DoesNotAnswer) disputed.insert(name);
        }
        if (!disputed.empty() && onConflict != Player::DoesNotAnswer) {
            const bool own = onConflict == Player::KeepsOwn;
            CloudIntercept::RecordConflictResolution(app_, own);
            if (own && g_watcher) g_watcher->KeptOwn();
        }
        bool complete = true;
        for (const auto& [name, file] : listed) {
            const auto& [sha, deleted] = file;
            const auto mine = game.find(name);
            const std::string mySha = mine == game.end() ? "" : ShaOf(mine->second);
            const auto known = synced_.find(name);
            const bool isDisputed = disputed.count(name) > 0;
            if (isDisputed && onConflict != Player::TakesTheCloudOnes) {
                conflict = onConflict == Player::DoesNotAnswer;
            } else if (deleted) {
                Replace(name, std::nullopt, isDisputed);
                synced_.erase(name);
                seen_.erase(name);
            } else if (sha == mySha) {
                synced_[name] = sha;
            } else if (known != synced_.end() && known->second == sha) {
                continue;                      // only changed here: uploaded at exit
            } else if (const auto content = Download(name, sha)) {
                Replace(name, content, isDisputed);
                synced_[name] = sha;
                seen_.insert(name);
            } else {
                complete = false;
                wanted_[name] = sha;
            }
        }
        if (full)
            for (auto it = synced_.begin(); it != synced_.end();) {
                if (all.count(it->first)) { ++it; continue; }
                seen_.erase(it->first);
                it = synced_.erase(it);
            }
        Happening synced;
        if (complete) {
            cn_ = cn;
            if (g_watcher && !conflict) g_watcher->Synced(cn);
        }
        Remember();
        return complete;
    }

    void Launch() {
        SignalLaunch();
        Sync();
    }

    void SignalLaunch(uint64_t clientId = kClientId) {
        PB::Writer request;
        request.WriteVarint(1, app_);
        request.WriteVarint(2, clientId);
        request.WriteString(3, "TEST-DECK");
        const auto answer = Call(CloudIntercept::HandleLaunchIntent, app_, request);
        const auto& bytes = answer.body.Data();
        for (const auto& f : PB::Parse(bytes.data(), bytes.size()))
            if (f.fieldNum == 1)
                for (const auto& op : PB::Parse(f.data, f.dataLen))
                    if (op.fieldNum == 1)
                        operationsAtLaunch.push_back(static_cast<uint32_t>(op.varintVal));
    }

    // The game writes and deletes saves.
    void Play(const Files& writes, const std::vector<std::string>& deletes = {}) {
        const auto had = Game();
        const auto before = [&](const std::string& name) {
            const auto it = had.find(name);
            return it == had.end() ? std::nullopt : std::optional<std::string>(it->second);
        };
        Happening played;
        for (const auto& [name, content] : writes) {
            WriteAll(GameDir() / name, content);
            if (g_watcher) g_watcher->Played(name, before(name), content);
        }
        for (const auto& name : deletes) {
            fs::remove(GameDir() / name);
            if (g_watcher && before(name)) g_watcher->Played(name, before(name), std::nullopt);
        }
    }

    // The game writes and deletes saves and is quit: Steam uploads what changed.
    // Returns the result of CompleteBatch, which Steam itself ignores.
    int32_t PlayAndQuit(const Files& writes, const std::vector<std::string>& deletes = {}) {
        Play(writes, deletes);
        for (const auto& [name, content] : Game()) seen_.insert(name);
        Remember();
        conflict = uploadRefused = false;
        const bool listed = Sync();
        if (conflict || (!listed && !uploadsWithoutList)) return 0;

        Files changed;
        const Files game = Game();
        for (const auto& [name, content] : game) {
            const auto known = synced_.find(name);
            if (known == synced_.end() || known->second != ShaOf(content)) changed[name] = content;
        }
        std::vector<std::string> gone;
        for (const auto& [name, sha] : synced_)
            if (!game.count(name)) gone.push_back(name);
        if (changed.empty() && gone.empty()) return 0;

        if (beforeBatch) beforeBatch();
        PB::Writer begin;
        begin.WriteVarint(1, app_);
        for (const auto& [name, content] : changed) begin.WriteString(3, name);
        for (const auto& name : gone) begin.WriteString(4, name);
        const auto began = Call(CloudIntercept::HandleBeginBatch, app_, begin);
        if (began.eresult != CloudIntercept::kEResultOK) { uploadRefused = true; return 0; }
        uint64_t batchId = 0, assigned = 0;
        for (const auto& f : PB::Parse(began.body.Data().data(), began.body.Data().size())) {
            if (f.fieldNum == 1) batchId = f.varintVal;
            if (f.fieldNum == 4) assigned = f.varintVal;
        }
        size_t handedOver = 0;
        bool allTransferred = true;
        for (const auto& [name, content] : changed) {
            if (handedOver++ == stopsAfter) break;
            const auto sha = FileUtil::SHA1(content.data(), content.size());
            const bool transferred = Transfer(name, content, sha);
            PB::Writer commit;
            commit.WriteVarint(1, transferred ? 1 : 0);
            commit.WriteVarint(2, app_);
            commit.WriteString(4, name);
            const auto committed = Call(CloudIntercept::HandleCommitFileUpload, app_, commit);
            const bool taken = transferred && committed.eresult == CloudIntercept::kEResultOK;
            if (taken) synced_[name] = Hex(sha);               // handed over = synced
            seen_.insert(name);
            allTransferred &= taken;
        }
        for (const auto& name : gone) {
            PB::Writer del;
            del.WriteVarint(1, app_);
            del.WriteString(2, name);
            Call(CloudIntercept::HandleDeleteFile, app_, del);
            synced_.erase(name);
            seen_.erase(name);
        }
        if (beforeComplete) beforeComplete();
        PB::Writer complete;
        complete.WriteVarint(1, app_);
        complete.WriteVarint(2, batchId);
        const bool allSent = changed.size() <= stopsAfter && !reportsFailure && allTransferred;
        complete.WriteVarint(3, allSent ? 1 : 2);
        const auto completed = Call(CloudIntercept::HandleCompleteBatch, app_, complete);
        if (allSent) cn_ = assigned;
        Remember();
        PendingOpsJournal::RecordExitSyncState(kAccount, app_, /*uploadsCompleted=*/allSent,
                                               /*uploadsRequired=*/true, kClientId);
        return completed.eresult;
    }

    // What a player does when cloud sync misbehaves: deletes Steam's records of it.
    static void DeleteRecords(uint32_t app) {
        fs::remove(g_device / "steam" / (std::to_string(app) + ".json"));
    }
    static void DeleteGameFolder(uint32_t app) {
        fs::remove_all(g_device / "game" / std::to_string(app));
    }

private:
    template <typename Map> static std::set<std::string> Names(const Map& map) {
        std::set<std::string> names;
        for (const auto& entry : map) names.insert(entry.first);
        return names;
    }
    void Replace(const std::string& name, const std::optional<std::string>& now, bool playerChose) {
        Happening replaced;
        const fs::path file = GameDir() / name;
        const auto before = fs::exists(file) ? std::optional<std::string>(ReadAll(file)) : std::nullopt;
        if (g_watcher && (before || now)) g_watcher->Replaced(app_, name, before, now, playerChose);
        if (now) WriteAll(file, *now);
        else fs::remove(file);
    }
    // The PUT to CloudRedirect's local server.
    bool Transfer(const std::string& name, const std::string& content,
                  const std::vector<uint8_t>& sha) const {
        PB::Writer upload;
        upload.WriteVarint(1, app_);
        upload.WriteVarint(2, content.size());
        upload.WriteVarint(3, content.size());
        upload.WriteBytes(4, sha.data(), sha.size());
        upload.WriteString(6, name);
        upload.WriteVarint(7, 1);
        const auto answer = Call(CloudIntercept::HandleBeginFileUpload, app_, upload);
        if (answer.eresult != CloudIntercept::kEResultOK) return false;
        std::string host, path;
        for (const auto& f : PB::Parse(answer.body.Data().data(), answer.body.Data().size()))
            if (f.fieldNum == 2)
                for (const auto& block : PB::Parse(f.data, f.dataLen)) {
                    if (block.fieldNum == 1) host = Text(block);
                    if (block.fieldNum == 2) path = Text(block);
                }
        return Http("PUT", host, path, content) == 200;
    }
    // A listed file, from the same server. Steam takes nothing but the promised version.
    std::optional<std::string> Download(const std::string& name, const std::string& listedSha) const {
        PB::Writer request;
        request.WriteVarint(1, app_);
        request.WriteString(2, name);
        const auto answer = Call(CloudIntercept::HandleFileDownload, app_, request);
        if (answer.eresult != CloudIntercept::kEResultOK) return std::nullopt;
        std::string sha, host, path, content;
        for (const auto& f : PB::Parse(answer.body.Data().data(), answer.body.Data().size())) {
            if (f.fieldNum == 4) sha = Hex({f.data, f.data + f.dataLen});
            if (f.fieldNum == 7) host = Text(f);
            if (f.fieldNum == 8) path = Text(f);
        }
        if (sha != listedSha || Http("GET", host, path, "", &content) != 200 ||
            ShaOf(content) != sha) return std::nullopt;
        return content;
    }
    fs::path StatePath() const { return g_device / "steam" / (std::to_string(app_) + ".json"); }
    fs::path GameDir() const { return g_device / "game" / std::to_string(app_); }
    void Remember() const {
        auto root = Json::Object();
        root.objVal["cn"] = Json::Number(static_cast<double>(cn_));
        auto synced = Json::Object();
        for (const auto& [name, sha] : synced_) synced.objVal[name] = Json::String(sha);
        root.objVal["synced"] = std::move(synced);
        auto seen = Json::Array();
        for (const auto& name : seen_) seen.arrVal.push_back(Json::String(name));
        root.objVal["seen"] = std::move(seen);
        auto wanted = Json::Object();
        for (const auto& [name, sha] : wanted_) wanted.objVal[name] = Json::String(sha);
        root.objVal["wanted"] = std::move(wanted);
        WriteAll(StatePath(), Json::Stringify(root));
    }

    const uint32_t app_;
    uint64_t cn_ = 0;
    std::map<std::string, std::string> synced_;   // name -> sha Steam counts as synced
    std::set<std::string> seen_;                  // also those that never were
    std::map<std::string, std::string> wanted_;   // name -> sha it couldn't download
};

void WaitForPublish(uint32_t app) { CloudStorage::WaitForPendingPublish(kAccount, app); }

fs::path NoteOf(uint32_t app, const std::string& name) {
    return fs::path(FileUtil::Utf8ToPath(LocalStorage::GetAppPath(kAccount, app))) / name;
}
fs::path WaitingList(uint32_t app) { return NoteOf(app, "publish_pending.cloudredirect"); }
bool CommitIsWaiting(uint32_t app) { return fs::exists(WaitingList(app)); }

// Where a snapshot keeps this content. A folder in its place: it can't be kept.
fs::path SnapshotObject(uint32_t app, const std::string& content) {
    const std::string sha = ShaOf(content);
    return g_device / "cr" / "snapshots" / std::to_string(kAccount) / std::to_string(app) /
           "objects" / sha.substr(0, 2) / sha;
}
bool HasUnsentSnapshot(uint32_t app, const std::string& name, const std::string& content) {
    for (const auto& s : SaveSnapshots::List(kAccount, app)) {
        const auto it = s.files.find(name);
        if (s.label == "Not uploaded yet" && it != s.files.end() &&
            Hex(it->second.sha) == ShaOf(content)) return true;
    }
    return false;
}

// ── One Steam session with CloudRedirect ───────────────────────────────────

const char* const kNoCloud = "";
const char* const kSignedOut = "signed out";

// cloud: the name of its folder, or one of the above.
int RunSteamSession(const std::string& device, const std::string& cloudFolder,
                    const std::function<void()>& run) {
    g_device = g_tmp / device;
    g_cloud = cloudFolder;
#ifdef _WIN32
    Log::Init(FileUtil::PathToUtf8(g_tmp / "cr.log").c_str());   // elsewhere it goes to stdout
#endif
    const std::string root = FileUtil::PathToUtf8(g_device / "cr") + "/";
    fs::create_directories(g_device / "cr" / "storage");
    LocalStorage::Init(root + "storage/");
    LocalMetadataStore::Init(root + "storage/");
    PendingOpsJournal::Init(root + "storage/");
    CloudWorkQueue::SetRetryBackoffUnitMs(1);
    CloudIntercept::SetPublishTimingForTesting(1, 0);
    CloudIntercept::SetChangelistFetchMsForTesting(5 * 60 * 1000);   // see g_steamWaits
    CloudStorage::SetOrphanMinAgeForTesting(0);
    FilePatience::MsForTesting() = 10;
    std::unique_ptr<ICloudProvider> cloud;
    if (g_cloud != kNoCloud && g_cloud != kSignedOut) {
        cloud = std::make_unique<Cloud>();
        CHECK(cloud->Init(FileUtil::PathToUtf8(g_tmp / g_cloud)));
    }
    CloudStorage::Init(root, std::move(cloud));
    CloudStorage::SetSignedOut(g_cloud == kSignedOut);
    CloudWorkQueue::SilenceErrorDialogsForTesting();
    SaveSnapshots::Init(root, 30);
    CHECK(HttpServer::Start(root + "storage/", kAccount));
    CloudIntercept::InstallCatchUpPublishOnFetch();
    run();
    CloudStorage::Shutdown();
    HttpServer::Stop();
    return g_failures ? 1 : 0;
}

// This program again, as another process.
int RunAgain(const std::string& arguments, const fs::path& log = {}) {
    std::string command = "\"" + g_self + "\" " + arguments;
    if (!log.empty()) command += " >> \"" + FileUtil::PathToUtf8(log) + "\" 2>&1";
#ifdef _WIN32
    command = "\"" + command + "\"";   // cmd.exe strips the outer pair
#endif
    return std::system(command.c_str());
}

// Whether that was a session that ended as it should. It can have ended itself, or an obstacle
// did.
bool EndedWell(int result) {
#ifndef _WIN32
    if (WIFEXITED(result)) result = WEXITSTATUS(result);
#endif
    return result == 0 || result == kKilled;
}

// A new folder for everything a test program writes.
fs::path NewTemporaryFolder(const std::string& name) {
    const fs::path folder = fs::temp_directory_path() /
        (name + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(folder);
    return folder;
}

} // namespace

// ── What the handlers use from the platform layer ──────────────────────────

namespace CloudIntercept {
uint32_t GetAccountId() { return kAccount; }
#ifdef _WIN32
const std::string& GetSteamPath() { static const std::string none; return none; }
#else
std::string GetSteamPath() { return {}; }
#endif
bool IsNamespaceApp(uint32_t) { return true; }
std::vector<uint32_t> GetNamespaceApps() { return {}; }
}
#ifndef _WIN32
extern "C" void CR_SetCrashContext(const char*, const char*, uint32_t) {}
#endif
namespace SteamKvInjector {
bool IsReady() { return false; }
bool ReadAppQuota(uint32_t, uint64_t& bytes, uint32_t& files) {
    bytes = 1 << 30;
    files = maxFiles;
    return maxFiles > 0;
}
bool InjectAppQuota(uint32_t, uint64_t, uint32_t) { return false; }
bool EnsureMaxNumFilesFloor(uint32_t, uint32_t, uint64_t) { return false; }
bool InjectSaveFiles(uint32_t, const std::vector<SaveFileRule>&) { return false; }
}
