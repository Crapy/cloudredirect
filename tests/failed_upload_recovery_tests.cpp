// A save upload the cloud doesn't take must still reach it later, and must never
// cost the player progress in the meantime.
//
// Drives the real Cloud RPC handlers the way Steam does, with a cloud in a temp
// folder that can refuse uploads. Every Steam session is its own process, so only
// what is on disk survives, as after a real restart. FakeSteam follows Steam's own
// client code (builds 1794424036 and 1797451042):
//  - a file counts as synced once it is handed over; the result of
//    CompleteAppUploadBatchBlocking is ignored;
//  - a listed file that differs from the synced version is downloaded over the
//    local one, unless the local one changed too (a conflict);
//  - a file listed as deleted is deleted locally;
//  - a synced file missing from a full (non-delta) list is forgotten: it stays on
//    disk but no longer syncs.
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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace SteamKvInjector { std::atomic<uint32_t> maxFiles{0}; }   // files a game may have in the cloud

namespace fs = std::filesystem;
using Files = std::map<std::string, std::string>;   // name -> content

namespace {

constexpr uint32_t kAccount = 4242;
constexpr uint64_t kClientId = 77;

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

// ── The cloud ──────────────────────────────────────────────────────────────

struct Cloud : LocalDiskProvider {
    static inline std::atomic<bool> refusesUploads{false};
    static inline std::atomic<int> refuseNext{0};        // then accepts again
    static inline std::atomic<bool> refusesState{false};  // files arrive, the list doesn't
    static inline std::atomic<bool> unreachable{false};
    static inline std::atomic<int> stateUploads{0};
    static inline std::atomic<bool> losesAnswer{false};   // the list arrives, but says it didn't
    static inline std::atomic<bool> goesDown{false};      // ... and nothing works after that
    static inline std::atomic<bool> holdsUploads{false};  // save files wait until it's off
    // Runs just before the Nth read of a published list, counted down from here.
    static inline std::atomic<int> readsUntilInterruption{0};
    static inline std::function<void()> interruption;

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        if (unreachable || refusesUploads) return false;
        if (refuseNext > 0) { --refuseNext; return false; }
        if (path.find("/blobs/") != std::string::npos)
            for (int i = 0; holdsUploads && i < 6000; ++i)   // a minute at most
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (path.find("/state.cloudredirect") != std::string::npos) {
            if (refusesState) return false;
            ++stateUploads;
            if (losesAnswer || goesDown) {
                LocalDiskProvider::Upload(path, data, len);
                unreachable = goesDown.load();
                return false;
            }
        }
        return LocalDiskProvider::Upload(path, data, len);
    }
    bool Download(const std::string& path, std::vector<uint8_t>& out) override {
        if (path.find("/state.cloudredirect") != std::string::npos &&
            readsUntilInterruption > 0 && --readsUntilInterruption == 0) interruption();
        return !unreachable && LocalDiskProvider::Download(path, out);
    }
    ExistsStatus CheckExists(const std::string& path) override {
        return unreachable ? ExistsStatus::Error : LocalDiskProvider::CheckExists(path);
    }
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& files,
                     bool* complete) override {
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

std::string ReadAll(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
void WriteAll(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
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

// Whether Steam gets its answer before the time it waits is used up.
bool AnswersInTime(const std::function<void()>& request) {
    const auto before = std::chrono::steady_clock::now();
    request();
    return std::chrono::steady_clock::now() - before < g_steamWaits * 9 / 10;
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
    bool uploadRefused = false;   // BeginAppUploadBatch failed: files stay pending
    std::vector<uint32_t> operationsAtLaunch;

    explicit FakeSteam(uint32_t app) : app_(app) {
        LocalStorage::InitApp(kAccount, app);
        LocalMetadataStore::InitApp(kAccount, app);
        const auto saved = Json::Parse(ReadAll(StatePath()));
        cn_ = static_cast<uint64_t>(saved["cn"].integer());
        for (const auto& [name, sha] : saved["synced"].objVal) synced_[name] = sha.str();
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

    // Steam's check at startup, before a launch and before an exit upload.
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
                if (s.fieldNum == 1) name.assign(reinterpret_cast<const char*>(s.data), s.dataLen);
                if (s.fieldNum == 2) sha = Hex({s.data, s.data + s.dataLen});
                if (s.fieldNum == 5) deleted = s.varintVal == 2;
            }
            listed[name] = {sha, deleted};
        }
        const Files game = Game();
        for (const auto& [name, file] : listed) {
            const auto& [sha, deleted] = file;
            const auto mine = game.find(name);
            const std::string mySha = mine == game.end() ? "" : ShaOf(mine->second);
            const auto known = synced_.find(name);
            const bool changedHere = !mySha.empty() && known != synced_.end() && mySha != known->second;
            if (deleted) {
                fs::remove(GameDir() / name);
                synced_.erase(name);
            } else if (sha == mySha) {
                synced_[name] = sha;
            } else if (known != synced_.end() && known->second == sha) {
                continue;                      // only changed here: uploaded at exit
            } else if (changedHere) {
                conflict = true;
            } else {
                WriteAll(GameDir() / name, Download(name, sha));
                synced_[name] = sha;
            }
        }
        if (full)
            for (auto it = synced_.begin(); it != synced_.end();)
                it = listed.count(it->first) ? std::next(it) : synced_.erase(it);
        cn_ = cn;
        Remember();
        return true;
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

    // The game writes and deletes saves and is quit: Steam uploads what changed.
    // Returns the result of CompleteBatch, which Steam itself ignores.
    int32_t PlayAndQuit(const Files& writes, const std::vector<std::string>& deletes = {}) {
        for (const auto& [name, content] : writes) WriteAll(GameDir() / name, content);
        for (const auto& name : deletes) fs::remove(GameDir() / name);
        conflict = uploadRefused = false;
        Sync();
        if (conflict) return 0;

        Files changed;
        for (const auto& [name, content] : Game()) {
            const auto known = synced_.find(name);
            if (known == synced_.end() || known->second != ShaOf(content)) changed[name] = content;
        }
        std::vector<std::string> gone;
        for (const auto& name : deletes)
            if (synced_.count(name)) gone.push_back(name);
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
        for (const auto& [name, content] : changed) {
            if (handedOver++ == stopsAfter) break;
            const auto sha = FileUtil::SHA1(content.data(), content.size());
            PB::Writer upload;
            upload.WriteVarint(1, app_);
            upload.WriteVarint(2, content.size());
            upload.WriteVarint(3, content.size());
            upload.WriteBytes(4, sha.data(), sha.size());
            upload.WriteString(6, name);
            upload.WriteVarint(7, 1);
            Call(CloudIntercept::HandleBeginFileUpload, app_, upload);
            // The PUT to CloudRedirect's local server.
            LocalStorage::WriteFileNoIncrement(kAccount, app_, name,
                reinterpret_cast<const uint8_t*>(content.data()), content.size());
            PB::Writer commit;
            commit.WriteVarint(1, 1);
            commit.WriteVarint(2, app_);
            commit.WriteString(4, name);
            Call(CloudIntercept::HandleCommitFileUpload, app_, commit);
            synced_[name] = Hex(sha);                          // handed over = synced
        }
        for (const auto& name : gone) {
            PB::Writer del;
            del.WriteVarint(1, app_);
            del.WriteString(2, name);
            Call(CloudIntercept::HandleDeleteFile, app_, del);
            synced_.erase(name);
        }
        if (beforeComplete) beforeComplete();
        PB::Writer complete;
        complete.WriteVarint(1, app_);
        complete.WriteVarint(2, batchId);
        const bool allSent = changed.size() <= stopsAfter && !reportsFailure;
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
    // A listed file, from CloudRedirect's local server: the cached copy if it is the
    // promised version, else the cloud's, which it then keeps a copy of.
    std::string Download(const std::string& name, const std::string& listedSha) const {
        PB::Writer request;
        request.WriteVarint(1, app_);
        request.WriteString(2, name);
        const auto answer = Call(CloudIntercept::HandleFileDownload, app_, request);
        std::string sha;
        for (const auto& f : PB::Parse(answer.body.Data().data(), answer.body.Data().size()))
            if (f.fieldNum == 4) sha = Hex({f.data, f.data + f.dataLen});
        CHECK(sha == listedSha);
        const auto cached = LocalStorage::ReadFile(kAccount, app_, name);
        if (Hex(FileUtil::SHA1(cached.data(), cached.size())) == sha)
            return {cached.begin(), cached.end()};
        const std::string content = ReadAll(CloudBlob(app_, name, sha));
        CHECK(!content.empty());
        LocalStorage::WriteFileNoIncrement(kAccount, app_, name,
            reinterpret_cast<const uint8_t*>(content.data()), content.size());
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
        WriteAll(StatePath(), Json::Stringify(root));
    }

    const uint32_t app_;
    uint64_t cn_ = 0;
    std::map<std::string, std::string> synced_;   // name -> sha Steam counts as synced
};

void WaitForPublish(uint32_t app) { CloudStorage::WaitForPendingPublish(kAccount, app); }

fs::path WaitingList(uint32_t app) {
    return fs::path(FileUtil::Utf8ToPath(LocalStorage::GetAppPath(kAccount, app))) /
           "publish_pending.cloudredirect";
}
bool CommitIsWaiting(uint32_t app) { return fs::exists(WaitingList(app)); }
void ForgetCachedCopy(uint32_t app, const std::string& name) {
    const auto copy = fs::path(FileUtil::Utf8ToPath(LocalStorage::GetAppPath(kAccount, app))) / name;
    CHECK(fs::exists(copy));
    // Windows refuses while a snapshot is being taken of it in the background.
    for (int i = 0; i < 1000 && fs::exists(copy); ++i) {
        std::error_code ec;
        if (!fs::remove(copy, ec)) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(!fs::exists(copy));
}
// The folder of each save file, for other devices.
std::string CloudFileTokens(uint32_t app) {
    return ReadAll(g_tmp / g_cloud / std::to_string(kAccount) / std::to_string(app) /
                   "file_tokens.cloudredirect");
}

// Leaves CloudRedirect with a different cached version of a save than Steam handed over.
void ReplaceCachedCopy(uint32_t app, const std::string& name, const std::string& content) {
    CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, name,
        reinterpret_cast<const uint8_t*>(content.data()), content.size()));
}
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
// Exactly these files. They are taken in the background: waits up to 20 s.
bool GetsSnapshotOf(uint32_t app, const Files& files) {
    for (int i = 0; i < 1000; ++i) {
        for (const auto& s : SaveSnapshots::List(kAccount, app))
            if (s.files.size() == files.size() &&
                std::all_of(files.begin(), files.end(), [&](const auto& f) {
                    const auto it = s.files.find(f.first);
                    return it != s.files.end() && Hex(it->second.sha) == ShaOf(f.second);
                })) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

// ── Sessions, in order ─────────────────────────────────────────────────────

const char* const kNoCloud = "";
const char* const kSignedOut = "signed out";
struct Session {
    std::string name;
    std::string device;
    std::function<void()> run;
    std::string cloud = "cloud";   // its folder, or one of the above
    bool onlyDuringAnother = false;
};
void RunDuringThis(const std::string& name);   // another device's session, right now

const std::vector<Session>& Sessions() {
    static const std::vector<Session> sessions = {
    // 1. A game's very first save: the cloud has nothing for it yet.
    {"first save: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(1);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "v1"}, {"cfg.ini", "c1"}}) ==
              CloudIntercept::kEResultFail);
        WaitForPublish(1);
        CHECK(CloudFiles(1).empty());
        CHECK(CommitIsWaiting(1));
    }},
    {"first save: still failing after a restart", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(1);
        CHECK(steam.Sync());
        CHECK(steam.Syncs("save.dat") && steam.Syncs("cfg.ini"));   // not forgotten
        CHECK((steam.Game() == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
        WaitForPublish(1);
        CHECK(CommitIsWaiting(1));
    }},
    {"first save: arrives once the cloud works, without playing", "deck", [] {
        FakeSteam steam(1);
        CHECK(steam.Sync());
        WaitForPublish(1);
        uint64_t cn = 0;
        CHECK((CloudFiles(1, &cn) == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
        CHECK(cn == 1);
        CHECK(!CommitIsWaiting(1));
        CHECK(CloudFileTokens(1).find("save.dat") != std::string::npos);
    }},
    {"first save: in sync afterwards", "deck", [] {
        FakeSteam steam(1);
        steam.Launch();
        CHECK(steam.Syncs("save.dat") && steam.Syncs("cfg.ini") && !steam.conflict);
        CHECK((steam.Game() == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
    }},

    // 2. The cloud holds an older copy: it must never replace the newer save.
    {"older copy: uploaded", "deck", [] {
        FakeSteam steam(2);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "old"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(2);
        CHECK((CloudFiles(2) == Files{{"save.dat", "old"}}));
        CHECK(!CommitIsWaiting(2));
    }},
    {"older copy: newer save fails to upload", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "new"}}) == CloudIntercept::kEResultFail);
        WaitForPublish(2);
    }},
    {"older copy: first launch after that", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},
    {"older copy: second launch after that", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},
    {"older copy: newer save arrives", "deck", [] {
        FakeSteam steam(2);
        steam.Launch();
        WaitForPublish(2);
        CHECK((CloudFiles(2) == Files{{"save.dat", "new"}}));
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},

    // 3. The next save goes through: the failed one goes with it.
    {"next save: three files uploaded", "deck", [] {
        FakeSteam steam(3);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(3);
        CHECK(CloudFiles(3).size() == 3);
    }},
    {"next save: changing a and deleting c fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(3);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}}, {"c"});
        WaitForPublish(3);
        CHECK(CloudFiles(3).size() == 3);
    }},
    {"next save: changing b works", "deck", [] {
        Cloud::refusesUploads = true;         // the resumed upload fails once more
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(3);
        steam.Launch();
        WaitForPublish(3);
        Cloud::refusesUploads = false;
        Cloud::stateUploads = 0;
        CHECK(steam.PlayAndQuit({{"b", "b2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(3);
        CHECK((CloudFiles(3) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(Cloud::stateUploads == 1);      // one publish, not one per commit
        CHECK(!CommitIsWaiting(3));
    }},
    {"next save: nothing is lost at the next launch", "deck", [] {
        FakeSteam steam(3);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},

    // 4. Another device saved while this one's save was waiting: that save stands.
    {"other device: deck uploads", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(4);
    }},
    {"other device: deck's next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"only-on-deck", "x"}});
        WaitForPublish(4);
    }},
    {"other device: pc plays on", "pc", [] {
        FakeSteam steam(4);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(4);
        CHECK((CloudFiles(4) == Files{{"a", "pc"}}));
    }},
    {"other device: deck must not replace the pc's save", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        WaitForPublish(4);
        CHECK((CloudFiles(4) == Files{{"a", "pc"}}));
        CHECK(!CommitIsWaiting(4));
        CHECK(steam.Game().count("only-on-deck") == 1);
        CHECK(HasUnsentSnapshot(4, "a", "deck"));          // still restorable
        CHECK(HasUnsentSnapshot(4, "only-on-deck", "x"));
    }},
    {"other device: pc plays again", "pc", [] {
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(4);
    }},
    {"other device: a file only the deck has is not deleted", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        CHECK(steam.Game().count("only-on-deck") == 1);
        CHECK(steam.Game()["a"] == "pc2");
    }},

    // 5. Two failed saves, with another device's save in between.
    {"two failed: deck uploads", "deck", [] {
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(5);
    }},
    {"two failed: first", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck1"}});
        WaitForPublish(5);
    }},
    {"two failed: second", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(5);
        CHECK((steam.Game() == Files{{"a", "deck2"}}));
    }},
    {"two failed: pc saves", "pc", [] {
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(5);
    }},
    {"two failed: the pc's save survives the deck's next one", "deck", [] {
        FakeSteam steam(5);
        steam.Launch();
        WaitForPublish(5);
        CHECK((CloudFiles(5) == Files{{"a", "pc"}}));
        CHECK((steam.Game() == Files{{"a", "pc"}}));       // right away, not next session
        CHECK(HasUnsentSnapshot(5, "a", "deck2"));
        CHECK(steam.PlayAndQuit({{"a", "deck3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(5);
        CHECK((CloudFiles(5) == Files{{"a", "deck3"}}));
    }},

    // 6. The files can't be sent again by this device: the save still isn't replaced.
    {"unsendable: uploaded", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(6);
    }},
    {"unsendable: upload fails and the cached copy is another version", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(6);
        steam.Launch();
        steam.reportsFailure = true;
        steam.beforeComplete = [] { ReplaceCachedCopy(6, "a", "a0"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(6);
        CHECK(!CommitIsWaiting(6));
    }},
    {"unsendable: that version isn't offered while offline", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(6);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        PendingOpsJournal::RecordExitSyncState(kAccount, 6, true, true, kClientId);
    }},
    {"unsendable: first launch after that", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(steam.operationsAtLaunch.empty());           // nothing for Steam to ask about
    }},
    {"unsendable: second launch after that", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},
    {"unsendable: the next save is uploaded", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(6);
        CHECK((CloudFiles(6) == Files{{"a", "a3"}}));
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 6));
    }},

    // 7. The cloud can't even be read while a save is waiting.
    {"unreachable: uploaded", "deck", [] {
        FakeSteam steam(7);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(7);
    }},
    {"unreachable: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(7);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(7);
    }},
    {"unreachable: launch", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(7);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "a2"}}) && steam.Syncs("a"));
    }},

    // 8. A short hiccup: finished in the same session.
    {"hiccup: finished in the background", "deck", [] {
        FakeSteam steam(8);
        steam.Launch();
        steam.beforeComplete = [] { Cloud::refuseNext = 1000; };
        CHECK(steam.PlayAndQuit({{"a", "a1"}}) == CloudIntercept::kEResultFail);
        Cloud::refuseNext = 0;
        WaitForPublish(8);
        // The retries may have run out before the cloud recovered; the next check
        // in this session picks it up.
        CHECK(steam.Sync());
        WaitForPublish(8);
        CHECK((CloudFiles(8) == Files{{"a", "a1"}}));
        CHECK(!CommitIsWaiting(8));
    }},

    // 9. The files arrived but publishing the new list was cut off, by a version
    // that saved neither the base CN nor whether the files were sent.
    {"cut off: uploaded", "deck", [] {
        FakeSteam steam(9);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(9);
    }},
    {"cut off: only the list is missing", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(9);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(9);
        CHECK((CloudFiles(9) == Files{{"a", "a1"}}));
        auto list = Json::Parse(ReadAll(WaitingList(9)));
        CHECK(list["cn"].integer() == 2 && list["base"].integer() == 1 && !list.has("unsent"));
        list.objVal.erase("base");
        WriteAll(WaitingList(9), Json::Stringify(list));
    }},
    {"cut off: resumed at the next start", "deck", [] {
        FakeSteam steam(9);
        CHECK(steam.Sync());
        WaitForPublish(9);
        CHECK((CloudFiles(9) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(!CommitIsWaiting(9));
    }},

    // 10. The publish landed, but Steam was killed before that was noted.
    {"landed: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(10);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(10);
    }},
    {"landed: arrives, but the note about it stays", "deck", [] {
        const std::string list = ReadAll(WaitingList(10));
        FakeSteam steam(10);
        steam.Sync();
        WaitForPublish(10);
        CHECK((CloudFiles(10) == Files{{"a", "a1"}}));
        WriteAll(WaitingList(10), list);
    }},
    {"landed: not mistaken for another device's save", "deck", [] {
        FakeSteam steam(10);
        steam.Launch();
        CHECK(!CommitIsWaiting(10));
        CHECK(LocalStorage::GetChangeNumber(kAccount, 10) == 1);
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(10);
        uint64_t cn = 0;
        CHECK((CloudFiles(10, &cn) == Files{{"a", "a2"}}));
        CHECK(cn == 2 && !steam.conflict && !steam.uploadRefused);
    }},

    // 11. Steam gives up partway: what it did send must not be lost, and must not
    // reach the cloud as half a save.
    {"partial: two files uploaded", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(11);
    }},
    {"partial: Steam stops after the first of two", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.stopsAfter = 1;
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}});
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},
    {"partial: the next upload brings both", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        WaitForPublish(11);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(11) == Files{{"a", "a1"}, {"b", "b1"}}));   // still whole
        CHECK(steam.PlayAndQuit({}) == CloudIntercept::kEResultOK);   // Steam sends b only
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(!CommitIsWaiting(11));
    }},
    {"partial: nothing is lost at the next launch", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},
    {"partial: a complete set is published even if Steam reports a failure", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.reportsFailure = true;
        steam.PlayAndQuit({{"a", "a3"}, {"b", "b3"}, {"c", "c3"}});
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a3"}, {"b", "b3"}, {"c", "c3"}}));
        CHECK(CloudFileTokens(11).find("c") != std::string::npos);
    }},

    // 12. The other device saves while the deck's game is running, or while the deck
    // is uploading: its save is never replaced unseen.
    {"pc saves on app 12", "pc", [] {
        FakeSteam steam(12);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(12);
    }, "cloud", true},
    {"pc saves on app 13", "pc", [] {
        FakeSteam steam(13);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(13);
    }, "cloud", true},
    {"pc saves on app 14", "pc", [] {
        FakeSteam steam(14);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(14);
    }, "cloud", true},
    {"pc saves on app 15", "pc", [] {
        FakeSteam steam(15);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(15);
    }, "cloud", true},
    {"meanwhile: during the game", "deck", [] {
        FakeSteam steam(12);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(12);
        steam.Launch();
        RunDuringThis("pc saves on app 12");
        steam.PlayAndQuit({{"a", "deck"}});
        CHECK(steam.conflict);                       // Steam asks the player
        WaitForPublish(12);
        CHECK((CloudFiles(12) == Files{{"a", "pc"}}));
    }},
    {"meanwhile: during the upload", "deck", [] {
        FakeSteam steam(13);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(13);
        steam.beforeComplete = [] { RunDuringThis("pc saves on app 13"); };
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(13);
        CHECK((CloudFiles(13) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(13, "a", "deck"));
    }},
    {"meanwhile: during the upload, with an earlier save waiting", "deck", [] {
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(14);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(14);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck1"}});
        WaitForPublish(14);
        steam.Sync();                                // resumed once, still refused
        WaitForPublish(14);
        Cloud::refusesUploads = false;
        steam.beforeComplete = [&steam] {
            RunDuringThis("pc saves on app 14");
            steam.Sync();                            // Steam reconnected, say
        };
        CHECK(steam.PlayAndQuit({{"a", "deck2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(14);
        CHECK((CloudFiles(14) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(14, "a", "deck2"));
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
    }},
    {"meanwhile: uploaded", "deck", [] {
        FakeSteam steam(15);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(15);
    }},
    {"meanwhile: right before the list is written", "deck", [] {
        FakeSteam steam(15);
        steam.Launch();
        // The publish reads the list to merge into it, and once more before writing.
        steam.beforeComplete = [] {
            Cloud::interruption = [] { RunDuringThis("pc saves on app 15"); };
            Cloud::readsUntilInterruption = 2;
        };
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(15);
        CHECK(Cloud::readsUntilInterruption == 0);
        CHECK((CloudFiles(15) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(15, "a", "deck"));
    }},

    // 16. The cloud provider is switched while a save is waiting.
    {"switched: two saves, the next one fails", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(16);
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(16);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(16);
    }},
    {"switched: the other provider has a save of its own", "pc-b", [] {
        FakeSteam steam(16);
        steam.Launch();
        steam.PlayAndQuit({{"a", "other"}});
        WaitForPublish(16);
    }, "cloud-b"},
    {"switched: neither save is replaced", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        WaitForPublish(16);
        CHECK((CloudFiles(16) == Files{{"a", "other"}}));
        CHECK((steam.Game() == Files{{"a", "deck"}}));
    }, "cloud-b"},
    {"switched: an empty provider gets the waiting save", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        WaitForPublish(16);
        CHECK((CloudFiles(16) == Files{{"a", "deck"}}));
    }, "cloud-c"},

    // 17. One long Steam session: a Deck sleeps rather than restarts.
    {"long session: resumed without a restart", "deck", [] {
        FakeSteam steam(17);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(17);
        steam.Launch();                              // the answer is cached from here on
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(17);
        Cloud::refusesUploads = false;
        CHECK(steam.Sync());
        WaitForPublish(17);
        CHECK((CloudFiles(17) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},

    // 18. The cloud is unreachable first, and has another device's save afterwards.
    {"pc saves on app 18", "pc", [] {
        FakeSteam steam(18);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(18);
    }, "cloud", true},
    {"outage: a save is waiting", "deck", [] {
        FakeSteam steam(18);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(18);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(18);
    }},
    {"outage: the other save isn't hidden for the rest of the session", "deck", [] {
        FakeSteam steam(18);
        Cloud::unreachable = true;
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "deck"}}));
        Cloud::unreachable = false;
        RunDuringThis("pc saves on app 18");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(18, "a", "deck"));
        CHECK((CloudFiles(18) == Files{{"a", "pc"}}));
    }},

    // 19. The list of waiting files can't be written. The save still isn't replaced by
    // the cloud's older copy, and goes up again after the next game.
    {"no list: uploaded", "pc", [] {
        FakeSteam steam(19);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(19);
    }},
    {"no list: upload fails and can't be remembered", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(19);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(19) / "in-the-way", "x"); };
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultFail);
        WaitForPublish(19);
        CHECK(LocalStorage::GetChangeNumber(kAccount, 19) == 0);
        fs::remove_all(WaitingList(19));
    }},
    {"no list: signed out in between", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }, kSignedOut},
    {"no list: another file is uploaded", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.stopsAfter = 0;                        // before Steam gets to a
        steam.PlayAndQuit({});
        steam.stopsAfter = SIZE_MAX;
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"no list: goes up after the next game", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({});                       // without a new save
        WaitForPublish(19);
        CHECK((CloudFiles(19) == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"no list: the pc saves", "pc", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"a", "a1"}});            // the same content as the outdated copy
        WaitForPublish(19);
    }},
    {"no list: the deck gets that", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b1"}}));
    }},

    // 20. Waiting files can't be sent any more: their cached copies are gone. The player
    // keeps them, and nobody is told that they were deleted.
    {"lost: uploaded", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}, {"old", "o1"}});
        WaitForPublish(20);
    }},
    {"lost: the upload fails and the cached copies disappear", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(20);
        steam.Launch();
        steam.PlayAndQuit({{"new", "n1"}, {"old", "o2"}});
        WaitForPublish(20);
        ForgetCachedCopy(20, "new");
        ForgetCachedCopy(20, "old");
    }},
    {"lost: an older cached copy isn't offered while offline", "deck", [] {
        ReplaceCachedCopy(20, "old", "o1");
        Cloud::unreachable = true;
        FakeSteam steam(20);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"b", "b1"}, {"new", "n1"}, {"old", "o2"}}));
    }},
    {"lost: the next upload's publish is cut off", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b1"}, {"old", "o1"}}));
        Cloud::refusesState = true;
        steam.reportsFailure = true;                 // Steam's own CN stays where it was
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b1"}, {"old", "o1"}}));
    }},
    {"lost: it arrives after a restart, without an answer", "deck", [] {
        Cloud::losesAnswer = true;
        const auto records = g_device / "steam" / "20.json";
        const std::string before = ReadAll(records);
        FakeSteam steam(20);
        steam.Launch();
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b2"}, {"old", "o1"}}));
        CHECK((steam.Game() == Files{{"b", "b2"}, {"new", "n1"}, {"old", "o2"}}));
        WriteAll(records, before);                   // killed before it saved what it was told
    }},
    {"lost: the pc saves", "pc", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "b2"}, {"old", "o1"}}));
        steam.PlayAndQuit({{"b", "pc"}});
        WaitForPublish(20);
    }},
    {"lost: the deck keeps its files and uploads them after the next game", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
        CHECK(steam.PlayAndQuit({}) == CloudIntercept::kEResultOK);
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
    }},
    {"lost: the pc gets them", "pc", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
    }},

    // 21. A game must start while a waiting save is still being sent slowly.
    {"slow cloud: a save is waiting", "deck", [] {
        FakeSteam steam(21);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(21);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(21);
    }},
    {"slow cloud: starting the game doesn't wait for it", "deck", [] {
        Cloud::holdsUploads = true;
        g_steamWaits = std::chrono::seconds(10);
        FakeSteam steam(21);
        steam.Sync();                                // starts sending
        CHECK(AnswersInTime([&] { steam.SignalLaunch(); }));
        CHECK(AnswersInTime([&] { CHECK(steam.Sync()); }));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        Cloud::holdsUploads = false;
        WaitForPublish(21);
        CHECK((CloudFiles(21) == Files{{"a", "a2"}}));
    }},

    // 22. No cloud provider at all: nothing is waiting and nothing is in the way.
    {"local only", "deck", [] {
        FakeSteam steam(22);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        CHECK(!CommitIsWaiting(22));
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 22));
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }, kNoCloud},

    // 23. The other device saves in the same Steam session in which this device was
    // already told the full list.
    {"pc saves on app 23", "pc", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(23);
    }, "cloud", true},
    {"same session: uploaded", "deck", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(23);
    }},
    {"same session: the other device's save isn't hidden", "deck", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.Sync();                                // told everything there is
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(23);
        Cloud::refusesUploads = false;
        RunDuringThis("pc saves on app 23");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(23, "a", "deck"));
    }},

    // 24. A waiting file can't be sent any more and another device has saved: that must
    // not keep the game from ever uploading again.
    {"stuck: uploaded", "deck", [] {
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(24);
    }},
    {"stuck: upload fails and the cached copy disappears", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(24);
        ForgetCachedCopy(24, "a");
    }},
    {"stuck: the pc saves", "pc", [] {
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(24);
    }},
    {"stuck: the deck goes on from there", "deck", [] {
        // Nor is there a snapshot of it: nothing is left to keep.
        fs::remove_all(g_device / "cr" / "snapshots");
        FakeSteam steam(24);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(24);
        CHECK((CloudFiles(24) == Files{{"a", "a3"}}));
    }},

    // 25. Signed out of the cloud for a while.
    {"signed out: uploaded before", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(25);
    }},
    {"signed out: two saves", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"b", "b2"}});
        CHECK(CommitIsWaiting(25));
    }, kSignedOut},
    {"signed out: both arrive once signed in again", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        WaitForPublish(25);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(25) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(!CommitIsWaiting(25));
    }},

    // 26. A save is waiting and Steam knows nothing about the game's files any more.
    {"records lost: uploaded", "deck", [] {
        FakeSteam steam(26);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(26);
    }},
    {"records lost: a save and a deletion are waiting", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(26);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}}, {"c"});
        WaitForPublish(26);
    }},
    {"records lost: the older copies don't come back", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam::DeleteRecords(26);
        FakeSteam steam(26);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK(steam.Syncs("a") && steam.Syncs("b"));
    }},
    {"records lost: nor with the game's folder gone too", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam::DeleteRecords(26);
        FakeSteam::DeleteGameFolder(26);
        FakeSteam steam(26);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"records lost: the waiting save arrives", "deck", [] {
        FakeSteam steam(26);
        steam.Launch();
        WaitForPublish(26);
        CHECK((CloudFiles(26) == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},

    // 27. A dropped commit goes as a whole: the player gets all of the other device's
    // files, also those that device didn't change. Never a mix of two saves.
    {"dropped: uploaded", "deck", [] {
        FakeSteam steam(27);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(27);
    }},
    {"dropped: the next save fails and Steam knows", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(27);
        steam.Launch();
        steam.reportsFailure = true;                 // Steam's own CN stays where it was
        steam.PlayAndQuit({{"a", "deck"}, {"b", "deck"}});
        WaitForPublish(27);
    }},
    {"dropped: the pc saves only b", "pc", [] {
        FakeSteam steam(27);
        steam.Launch();
        steam.PlayAndQuit({{"b", "pc"}});
        WaitForPublish(27);
    }},
    {"dropped: the deck gets both", "deck", [] {
        FakeSteam steam(27);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "pc"}}));
        CHECK(HasUnsentSnapshot(27, "a", "deck") && HasUnsentSnapshot(27, "b", "deck"));
    }},

    // 28. No room for the snapshot of a save that is to be dropped: then it isn't yet.
    {"no snapshot: uploaded", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(28);
    }},
    {"no snapshot: a save is waiting", "deck", [] {
        WriteAll(SnapshotObject(28, "deck") / "in-the-way", "x");
        Cloud::refusesUploads = true;
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(28);
    }},
    {"no snapshot: the pc saves", "pc", [] {
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(28);
    }},
    {"no snapshot: the deck keeps its own for now", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "deck"}}));
        CHECK(CommitIsWaiting(28));
        fs::remove_all(SnapshotObject(28, "deck"));
    }},
    {"no snapshot: until there is room", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(28, "a", "deck"));
        // Both saves had CN 2. The pc's is kept as well once the deck goes on from it.
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(28);
        CHECK(GetsSnapshotOf(28, {{"a", "pc"}}));
    }},

    // 29. The cloud takes the files, but neither its list nor ours can be written.
    {"neither list: uploaded", "pc", [] {
        FakeSteam steam(29);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(29);
    }},
    {"neither list: written", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(29);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(29) / "in-the-way", "x"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(29);
        fs::remove_all(WaitingList(29));
    }},
    {"neither list: the save goes up after the next game", "deck", [] {
        FakeSteam steam(29);
        steam.Launch();
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        steam.PlayAndQuit({});
        WaitForPublish(29);
        CHECK((CloudFiles(29) == Files{{"a", "a2"}}));
    }},

    // 30. Signed out on a device that had only downloaded so far: the save made there is
    // newer than what it downloaded.
    {"downloaded only: the pc saves", "pc", [] {
        FakeSteam steam(30);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(30);
    }},
    {"downloaded only: the deck gets it", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }},
    {"downloaded only: and saves while signed out", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        CHECK(CommitIsWaiting(30));
    }, kSignedOut},
    {"downloaded only: that arrives", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        WaitForPublish(30);
        CHECK((CloudFiles(30) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},

    // 31. Something throws while a waiting save is being sent: Steam survives it, and
    // the save still gets there.
    {"exception: a save is waiting", "deck", [] {
        FakeSteam steam(31);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(31);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(31);
    }},
    {"exception: while sending it", "deck", [] {
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(31);
        // The changelist reads the cloud's list first, then the thread that sends.
        Cloud::interruption = [] { throw std::runtime_error("out of memory"); };
        Cloud::readsUntilInterruption = 2;
        steam.Sync();
        WaitForPublish(31);
        CHECK(Cloud::readsUntilInterruption == 0);
        CHECK(CommitIsWaiting(31));
    }},
    {"exception: it arrives later", "deck", [] {
        FakeSteam steam(31);
        steam.Sync();
        WaitForPublish(31);
        CHECK((CloudFiles(31) == Files{{"a", "a2"}}));
    }},

    // 32. Another device is playing. Steam has to ask about that even when a save is
    // just being published and the app is locked.
    {"pc plays app 32", "pc", [] {
        FakeSteam steam(32);
        steam.SignalLaunch(kClientId + 1);
    }, "cloud", true},
    {"other session: still reported", "deck", [] {
        FakeSteam steam(32);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(32);
        steam.operationsAtLaunch.clear();
        RunDuringThis("pc plays app 32");
        const auto app = CloudStorage::AcquireAppSyncMutex(kAccount, 32);
        std::lock_guard<std::mutex> publishing(*app);
        g_steamWaits = std::chrono::seconds(1);      // it stays locked
        steam.SignalLaunch();
        CHECK(!steam.operationsAtLaunch.empty());
    }},

    // 33. A save arrives, but its answer doesn't and the connection drops. The next one
    // must not take it for another device's.
    {"no answer: the next save builds on it", "deck", [] {
        FakeSteam steam(33);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(33);
        Cloud::goesDown = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(33);
        CHECK(CommitIsWaiting(33));
        Cloud::goesDown = false;
        steam.beforeBatch = [] { Cloud::unreachable = false; };   // back just in time
        steam.PlayAndQuit({{"a", "a3"}});
        CHECK(!steam.uploadRefused);
        WaitForPublish(33);
        CHECK((CloudFiles(33) == Files{{"a", "a3"}}));
        CHECK((steam.Game() == Files{{"a", "a3"}}));
    }},

    // 34. Switched off in the middle of an upload, on a device that had only downloaded
    // so far: later uploads must still work.
    {"switched off: the pc saves", "pc", [] {
        FakeSteam steam(34);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(34);
    }},
    {"switched off: during the deck's upload", "deck", [] {
        FakeSteam steam(34);
        steam.Launch();
        steam.beforeComplete = [] {
            CloudStorage::Shutdown();
            std::_Exit(g_failures ? 1 : 0);          // Steam's own records aren't saved
        };
        steam.PlayAndQuit({{"a", "a2"}});
    }},
    {"switched off: the next upload works", "deck", [] {
        FakeSteam steam(34);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(34);
        CHECK((CloudFiles(34) == Files{{"a", "a3"}}));
    }},

    // 35. A file is lost, the publish arrives without an answer, and another device
    // builds on it before this one finds out. The lost file must still get there.
    {"blocked: uploaded", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(35);
    }},
    {"blocked: a is lost", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(35);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(35);
        ForgetCachedCopy(35, "a");
    }},
    {"blocked: b arrives unnoticed", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        WaitForPublish(35);
        steam.beforeComplete = [] { Cloud::goesDown = true; };
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(35);
        CHECK(CommitIsWaiting(35));
    }},
    {"blocked: the pc adds a file", "pc", [] {
        FakeSteam steam(35);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b2"}}));
        steam.PlayAndQuit({{"c", "pc"}});
        WaitForPublish(35);
    }},
    {"blocked: a goes up after the next game", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}, {"c", "pc"}}));
        steam.PlayAndQuit({});
        CHECK(!steam.uploadRefused);
        WaitForPublish(35);
        CHECK((CloudFiles(35) == Files{{"a", "a2"}, {"b", "b2"}, {"c", "pc"}}));
    }},

    // 36. More files than the game may keep in the cloud: the one that is left out of it
    // stays on the player's disk.
    {"over quota: a third file", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(36);
        CHECK((CloudFiles(36) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},
    {"over quota: the pc saves", "pc", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(36);
    }},
    {"over quota: the deck still has it", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b1"}, {"c", "c1"}}));
    }},

    // 37. Cut off (or the disk full) right after the list was written, before anything
    // else on this device was.
    {"cut off: the pc saves first", "pc", [] {
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(37);
    }},
    {"cut off: the deck's save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"new", "deck"}});
        WaitForPublish(37);
        LocalStorage::SetChangeNumber(kAccount, 37, 0);
        CloudStorage::SaveManifestLocal(kAccount, 37, {});
        CloudStorage::RemoveManifestSnapshots(kAccount, 37, 0, 2);
    }},
    {"cut off: still protected", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(37);
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "deck"}, {"new", "deck"}}));
        CHECK(CommitIsWaiting(37));
        WaitForPublish(37);
    }},
    {"cut off: the pc saves again", "pc", [] {
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(37);
    }},
    {"cut off: the deck's save is kept as a snapshot", "deck", [] {
        fs::remove_all(g_device / "cr" / "snapshots");   // none was taken before
        FakeSteam steam(37);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"new", "deck"}}));   // never deleted
        CHECK(GetsSnapshotOf(37, {{"a", "deck"}, {"new", "deck"}}));
    }},

    // 38. The snapshot of a dropped save is what the player had, not a mix with older
    // files: the deck had got new versions from the pc since its own last upload.
    {"whole snapshot: uploaded", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(38);
        CHECK(GetsSnapshotOf(38, {{"a", "a1"}, {"b", "b1"}}));
    }},
    {"whole snapshot: the pc goes on", "pc", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}, {"c", "c2"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the deck gets that, its next save fails", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the pc saves again", "pc", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the deck's is complete", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b2"}, {"c", "c2"}}));
        CHECK(GetsSnapshotOf(38, {{"a", "a3"}, {"b", "b2"}, {"c", "c2"}}));
    }},

    // 39. A save arrives without an answer and another device builds on it, all within
    // one Steam session of this device: what that device added isn't held back.
    {"pc adds a file on app 39", "pc", [] {
        FakeSteam steam(39);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        steam.PlayAndQuit({{"c", "pc"}});
        WaitForPublish(39);
    }, "cloud", true},
    {"built on: uploaded", "deck", [] {
        FakeSteam steam(39);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(39);
    }},
    {"built on: the deck gets the new file at once", "deck", [] {
        FakeSteam steam(39);
        steam.Launch();
        steam.Sync();                                // told everything there is
        Cloud::goesDown = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(39);
        Cloud::goesDown = Cloud::unreachable = false;
        RunDuringThis("pc adds a file on app 39");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"c", "pc"}}));
    }},

    // 40. Windows refuses to replace a file that something has open, a virus scanner for
    // example. That mostly takes milliseconds: a note of ours must not be lost over it.
    {"in use: replaced once it is free", "deck", [] {
        const fs::path note = g_device / "note";
        WriteAll(note, "old");
        std::ifstream scanner(note, std::ios::binary);
        std::thread closes([&scanner] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            scanner.close();
        });
        CHECK(FileUtil::AtomicWriteText(FileUtil::PathToUtf8(note), "new"));
        closes.join();
        CHECK(ReadAll(note) == "new");
    }},
    {"in use: or else left as it was", "deck", [] {
        const fs::path note = g_device / "note";
        std::ifstream scanner(note, std::ios::binary);
        const bool replaced = FileUtil::AtomicWriteText(FileUtil::PathToUtf8(note), "newer");
        scanner.close();
        CHECK(ReadAll(note) == (replaced ? "newer" : "new"));
        int files = 0;
        for (const auto& entry : fs::directory_iterator(g_device)) files += entry.is_regular_file();
        CHECK(files == 1);                           // nothing half-written beside it
    }},

    // 41. A power cut left files of ours half-written: they are no saves. A game's own
    // file with such a name is.
    {"leftovers: uploaded", "deck", [] {
        FakeSteam steam(41);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"own.tmp", "x"}});
        WaitForPublish(41);
        CHECK((CloudFiles(41) == Files{{"a", "a1"}, {"own.tmp", "x"}}));
    }},
    {"leftovers: aren't taken for saves", "deck", [] {
        FakeSteam steam(41);
        for (const char* name : {"manifest.cloudredirect.tmp", "publish_pending.cloudredirect.tmp.12.3"})
            WriteAll(WaitingList(41).parent_path() / name, "{");
        std::set<std::string> saves;
        for (const auto& file : LocalStorage::GetFileList(kAccount, 41)) saves.insert(file.filename);
        CHECK((saves == std::set<std::string>{"a", "own.tmp"}));
    }},
    };
    return sessions;
}

int StartSession(const fs::path& folder, size_t index, const fs::path& log = {}) {
    std::string command = "\"" + g_self + "\" --session \"" + FileUtil::PathToUtf8(folder) +
                          "\" " + std::to_string(index);
    if (!log.empty()) command += " >> \"" + FileUtil::PathToUtf8(log) + "\" 2>&1";
#ifdef _WIN32
    command = "\"" + command + "\"";   // cmd.exe strips the outer pair
#endif
    return std::system(command.c_str());
}

void RunDuringThis(const std::string& name) {
    for (size_t i = 0; i < Sessions().size(); ++i)
        if (Sessions()[i].name == name) { CHECK(StartSession(g_tmp, i) == 0); return; }
    CHECK(!"no such session");
}

int RunSession(size_t index) {
    const Session& session = Sessions()[index];
    g_device = g_tmp / session.device;
    g_cloud = session.cloud;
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
    std::unique_ptr<ICloudProvider> cloud;
    if (g_cloud != kNoCloud && g_cloud != kSignedOut) {
        cloud = std::make_unique<Cloud>();
        CHECK(cloud->Init(FileUtil::PathToUtf8(g_tmp / g_cloud)));
    }
    CloudStorage::Init(root, std::move(cloud));
    CloudStorage::SetSignedOut(g_cloud == kSignedOut);
    CloudWorkQueue::SilenceErrorDialogsForTesting();
    SaveSnapshots::Init(root, 30);
    CloudIntercept::InstallCatchUpPublishOnFetch();
    session.run();
    CloudStorage::Shutdown();
    return g_failures ? 1 : 0;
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
namespace HttpServer {   // uploads land in the same folder LocalStorage reads
uint16_t GetPort() { return 1; }
bool HasBlob(uint32_t account, uint32_t app, const std::string& name) {
    return LocalStorage::GetFileEntry(account, app, name).has_value();
}
uint64_t GetBlobSize(uint32_t account, uint32_t app, const std::string& name) {
    return LocalStorage::ReadFile(account, app, name).size();
}
std::vector<uint8_t> ReadBlob(uint32_t account, uint32_t app, const std::string& name) {
    return LocalStorage::ReadFile(account, app, name);
}
bool DeleteBlob(uint32_t, uint32_t, const std::string&) { return true; }
}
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

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_self = argv[0];
    if (argc == 4 && std::string(argv[1]) == "--session") {
        g_tmp = FileUtil::Utf8ToPath(argv[2]);
        return RunSession(static_cast<size_t>(std::atoi(argv[3])));
    }
    g_tmp = fs::temp_directory_path() /
            ("cr-failed-upload-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(g_tmp);
    // One scenario only, with its log: failed_upload_recovery_tests "same session"
    const std::string only = argc == 2 ? argv[1] : "";
    // Scenarios share nothing and run side by side; a scenario's sessions run in order.
    std::map<std::string, std::vector<size_t>> scenarios;   // by the part before the colon
    for (size_t i = 0; i < Sessions().size(); ++i) {
        const std::string scenario = Sessions()[i].name.substr(0, Sessions()[i].name.find(':'));
        if (Sessions()[i].onlyDuringAnother || (!only.empty() && scenario != only)) continue;
        scenarios[scenario].push_back(i);
    }
    std::mutex scenariosMtx;
    int failed = 0;
    const auto work = [&] {
        for (;;) {
            std::unique_lock<std::mutex> lock(scenariosMtx);
            if (scenarios.empty()) return;
            const auto [name, sessions] = *scenarios.begin();
            scenarios.erase(scenarios.begin());
            lock.unlock();
            const fs::path folder = g_tmp / std::to_string(sessions.front());
            fs::create_directories(folder);
            std::vector<std::string> failures;
            for (size_t i : sessions)
                if (StartSession(folder, i, folder / "log.txt") != 0)
                    failures.push_back(Sessions()[i].name);
            if (failures.empty() && only.empty()) continue;
            lock.lock();
            std::printf("%s\n%s\n", ReadAll(folder / "cr.log").c_str(),
                        ReadAll(folder / "log.txt").c_str());
            for (const auto& f : failures) std::printf("  in session: %s\n", f.c_str());
            failed += static_cast<int>(failures.size());
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) workers.emplace_back(work);
    for (auto& worker : workers) worker.join();
    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    if (failed) {
        std::printf("failed_upload_recovery_tests: %d session(s) failed\n", failed);
        return 1;
    }
    std::printf("failed_upload_recovery_tests passed (%zu sessions)\n", Sessions().size());
    return 0;
}
