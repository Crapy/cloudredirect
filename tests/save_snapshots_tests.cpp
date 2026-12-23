// Save snapshots: store behaviour, capture after publish, and restore through a
// real LocalDiskProvider "cloud" in a temp folder.
#include "save_snapshots.h"
#include "app_state.h"
#include "cloud_metadata_paths.h"
#include "cloud_storage.h"
#include "file_util.h"
#include "local_disk_provider.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "manifest_store.h"
#include "pending_ops_journal.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace SS = SaveSnapshots;

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

namespace {

std::vector<uint8_t> CachedCopy(uint32_t account, uint32_t app, const std::string& name) {
    std::vector<uint8_t> bytes;
    LocalStorage::ReadFile(account, app, name, bytes);
    return bytes;
}

constexpr uint32_t kAccount = 4242;

fs::path g_tmp;
std::string g_crRoot;      // "<tmp>/cr/"
std::string g_storageRoot; // "<tmp>/cr/storage/"

std::vector<uint8_t> Bytes(const std::string& s) { return {s.begin(), s.end()}; }
std::vector<uint8_t> Sha(const std::string& s) { return FileUtil::SHA1(s.data(), s.size()); }
std::string Str(const std::vector<uint8_t>& v) { return {v.begin(), v.end()}; }

SS::FileRef Ref(const std::string& content, uint64_t ts = 100) {
    SS::FileRef r;
    r.sha = Sha(content);
    r.size = content.size();
    r.timestamp = ts;
    return r;
}

// Source backed by an in-memory name -> content map.
SS::ContentSource MapSource(std::map<std::string, std::string> contents) {
    return [contents](const std::string& name, const SS::FileRef&, std::vector<uint8_t>& out) {
        auto it = contents.find(name);
        if (it == contents.end()) return SS::Fetch::Missing;
        out = Bytes(it->second);
        return SS::Fetch::Ok;
    };
}

size_t CountObjects(uint32_t app) {
    size_t n = 0;
    std::error_code ec;
    fs::path dir = fs::path(g_crRoot) / "snapshots" / std::to_string(kAccount) /
                   std::to_string(app) / "objects";
    if (!fs::is_directory(dir, ec)) return 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file()) ++n;
    return n;
}

void InitApp(uint32_t app) {
    LocalStorage::InitApp(kAccount, app);
    LocalMetadataStore::InitApp(kAccount, app);
}

// One committed publish from this device: cache = files, blobs uploaded, state
// published at cn, local CN/manifest advanced, then the post-publish capture
// and GC exactly as the publish thread does them.
CloudStorage::CloudAppState Commit(uint32_t app, const std::map<std::string, std::string>& files,
                                   uint64_t cn, bool capture = true) {
    for (const auto& fe : LocalStorage::GetFileList(kAccount, app))
        if (!files.count(fe.filename)) CloudStorage::DeleteBlobStaged(kAccount, app, fe.filename);
    std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;
    for (const auto& [name, content] : files) {
        CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, name,
              reinterpret_cast<const uint8_t*>(content.data()), content.size()));
        blobs.emplace_back(name, Bytes(content));
    }
    CHECK(CloudStorage::UploadCasBlobs(kAccount, app, std::move(blobs)));

    auto fetched = CloudStorage::FetchCloudState(kAccount, app);
    CloudStorage::CloudAppState base;
    if (fetched.status == CloudStorage::StateFetchStatus::Ok) base = fetched.state;
    CloudStorage::CloudAppState state = base;
    state.files.clear();
    CloudStorage::Manifest manifest;
    for (const auto& [name, content] : files) {
        CloudStorage::FileEntry fe;
        fe.sha = Sha(content);
        fe.size = content.size();
        fe.timestamp = 1000 + cn;
        state.files[name] = fe;
        CloudStorage::ManifestEntry me;
        me.sha = fe.sha;
        me.size = fe.size;
        me.timestamp = fe.timestamp;
        manifest[name] = me;
    }
    state.cn = cn;
    CloudStorage::CloudAppState published;
    CHECK(CloudStorage::PublishCloudState(kAccount, app, state, false, &published));
    CHECK(published.cn == cn && published.files.size() == files.size());
    LocalStorage::SetChangeNumber(kAccount, app, cn);
    CloudStorage::SaveManifestLocal(kAccount, app, manifest);
    CloudStorage::SaveManifestSnapshot(kAccount, app, cn);
    if (capture) {
        auto m = SS::AppMutex(kAccount, app);
        std::lock_guard<std::mutex> lk(*m);
        SS::CaptureAfterPublish(kAccount, app, base, published);
        CloudStorage::GarbageCollectBlobs(kAccount, app);
    }
    return published;
}

// Another device publishes: blobs and state reach the cloud, this device's
// cache and metadata stay untouched.
void ForeignPublish(uint32_t app, const std::map<std::string, std::string>& files, uint64_t cn) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;
    for (const auto& [name, content] : files) blobs.emplace_back(name, Bytes(content));
    CHECK(CloudStorage::UploadCasBlobs(kAccount, app, std::move(blobs)));
    CloudStorage::CloudAppState state;
    auto fetched = CloudStorage::FetchCloudState(kAccount, app);
    if (fetched.status == CloudStorage::StateFetchStatus::Ok) state = fetched.state;
    state.files.clear();
    for (const auto& [name, content] : files) {
        CloudStorage::FileEntry fe;
        fe.sha = Sha(content);
        fe.size = content.size();
        fe.timestamp = 5000 + cn;
        state.files[name] = fe;
    }
    state.cn = cn;
    CHECK(CloudStorage::PublishCloudState(kAccount, app, state));
}

CloudStorage::CloudAppState CloudState(uint32_t app) {
    auto fetched = CloudStorage::FetchCloudState(kAccount, app);
    CHECK(fetched.status == CloudStorage::StateFetchStatus::Ok);
    return fetched.state;
}

const SS::Snapshot* FindKind(const std::vector<SS::Snapshot>& list, SS::Kind kind) {
    for (const auto& s : list) if (s.kind == kind) return &s;
    return nullptr;
}

// ---- Store ------------------------------------------------------------------

void TestCaptureRoundTrip() {
    const uint32_t app = 10;
    SS::CaptureRequest req;
    req.kind = SS::Kind::Manual;
    req.cn = 7;
    req.label = "first";
    req.files["save/slot1.sav"] = Ref("alpha");
    req.files["options.ini"] = Ref("");               // empty files are valid saves
    req.files["save/slot1.sav"].rootToken = "%GameInstall%";
    req.rootTokens = {"%GameInstall%"};
    auto r = SS::Capture(kAccount, app, req, MapSource({{"save/slot1.sav", "alpha"}, {"options.ini", ""}}));
    CHECK(r.ok && !r.skippedDuplicate && !r.id.empty());
    CHECK(SS::IsValidId(r.id));

    SS::Snapshot s;
    CHECK(SS::Load(kAccount, app, r.id, s));
    CHECK(s.cn == 7 && s.kind == SS::Kind::Manual && s.label == "first");
    CHECK(s.files.size() == 2);
    CHECK(s.files["save/slot1.sav"].rootToken == "%GameInstall%");
    CHECK(s.rootTokens.size() == 1);

    std::vector<uint8_t> out;
    CHECK(SS::ReadObject(kAccount, app, Sha("alpha"), out) && Str(out) == "alpha");
    CHECK(SS::ReadObject(kAccount, app, Sha(""), out) && out.empty());
    std::string hex = SS::ShaToHex(Sha("alpha"));
    CHECK(fs::is_regular_file(fs::path(g_crRoot) / "snapshots" / std::to_string(kAccount) /
                              std::to_string(app) / "objects" / hex.substr(0, 2) / hex));
    auto list = SS::List(kAccount, app);
    CHECK(list.size() == 1 && list[0].id == r.id);
}

void TestDedupAndDuplicateSkip() {
    const uint32_t app = 11;
    SS::CaptureRequest a;
    a.files["x"] = Ref("shared");
    a.files["y"] = Ref("one");
    CHECK(SS::Capture(kAccount, app, a, MapSource({{"x", "shared"}, {"y", "one"}})).ok);
    SS::CaptureRequest b;
    b.files["x"] = Ref("shared");
    b.files["y"] = Ref("two");
    // The shared object is already stored: the source is never asked for it.
    CHECK(SS::Capture(kAccount, app, b, MapSource({{"y", "two"}})).ok);
    CHECK(CountObjects(app) == 3);
    auto again = SS::Capture(kAccount, app, b, MapSource({}));
    CHECK(again.ok && again.skippedDuplicate);
    CHECK(SS::List(kAccount, app).size() == 2);
}

void TestBadContentWritesNothing() {
    const uint32_t app = 12;
    SS::CaptureRequest req;
    req.files["x"] = Ref("expected");
    auto r = SS::Capture(kAccount, app, req, MapSource({{"x", "something else"}}));
    CHECK(!r.ok);
    CHECK(SS::List(kAccount, app).empty());
    CHECK(CountObjects(app) == 0);

    // A missing file fails the capture unless the caller allows it.
    SS::CaptureRequest two;
    two.files["x"] = Ref("present");
    two.files["gone"] = Ref("absent");
    CHECK(!SS::Capture(kAccount, app, two, MapSource({{"x", "present"}})).ok);
    two.allowMissing = true;
    auto partial = SS::Capture(kAccount, app, two, MapSource({{"x", "present"}}));
    CHECK(partial.ok && partial.droppedMissing.size() == 1);
    SS::Snapshot s;
    CHECK(SS::Load(kAccount, app, partial.id, s) && s.files.size() == 1);

    // Deleting the only snapshot sweeps its objects.
    CHECK(SS::Delete(kAccount, app, partial.id));
    CHECK(CountObjects(app) == 0);
}

void TestRetention() {
    const uint32_t app = 13;
    for (int i = 0; i < 5; ++i) {
        SS::CaptureRequest req;
        req.kind = SS::Kind::Auto;
        req.cn = i + 1;
        std::string content = "auto-" + std::to_string(i);
        req.files["save"] = Ref(content);
        CHECK(SS::Capture(kAccount, app, req, MapSource({{"save", content}})).ok);
    }
    SS::CaptureRequest manual;
    manual.kind = SS::Kind::Manual;
    manual.files["save"] = Ref("auto-0");      // shares an object with the oldest auto
    manual.skipIfSameAsNewest = false;
    CHECK(SS::Capture(kAccount, app, manual, MapSource({})).ok);
    SS::CaptureRequest pre;
    pre.kind = SS::Kind::PreRestore;
    pre.files["save"] = Ref("pre");
    CHECK(SS::Capture(kAccount, app, pre, MapSource({{"save", "pre"}})).ok);

    SS::PruneAuto(kAccount, app, 3);
    auto list = SS::List(kAccount, app);
    size_t autos = 0;
    for (const auto& s : list) if (s.kind == SS::Kind::Auto) ++autos;
    CHECK(autos == 3);
    CHECK(FindKind(list, SS::Kind::Manual) != nullptr);
    CHECK(FindKind(list, SS::Kind::PreRestore) != nullptr);
    std::vector<uint8_t> out;
    CHECK(SS::ReadObject(kAccount, app, Sha("auto-0"), out));   // still used by the manual one
    CHECK(!SS::ReadObject(kAccount, app, Sha("auto-1"), out));  // pruned and swept
    CHECK(SS::ReadObject(kAccount, app, Sha("auto-4"), out));
}

void TestNameAndIdSafety() {
    CHECK(SS::IsSafeSaveName("save/slot1.sav"));
    CHECK(SS::IsSafeSaveName("a b/c-d_e.f"));
    CHECK(!SS::IsSafeSaveName(""));
    CHECK(!SS::IsSafeSaveName("/etc/passwd"));
    CHECK(!SS::IsSafeSaveName("../x"));
    CHECK(!SS::IsSafeSaveName("a/../x"));
    CHECK(!SS::IsSafeSaveName("a//b"));
    CHECK(!SS::IsSafeSaveName("./a"));
    CHECK(!SS::IsSafeSaveName("a\\b"));
    CHECK(!SS::IsSafeSaveName("C:/x"));
    CHECK(!SS::IsSafeSaveName(std::string("a\nb")));
    CHECK(!SS::IsSafeSaveName("manifest.cloudredirect"));
    CHECK(SS::IsValidId("1700000000-5-auto"));
    CHECK(!SS::IsValidId(""));
    CHECK(!SS::IsValidId("../index"));
    CHECK(!SS::IsValidId("a/b"));
    CHECK(!SS::IsValidId(std::string(65, 'a')));

    // A hand-written index naming a file outside the save folder is rejected.
    const uint32_t app = 14;
    fs::path index = fs::path(g_crRoot) / "snapshots" / std::to_string(kAccount) /
                     std::to_string(app) / "index";
    fs::create_directories(index);
    std::ofstream(index / "1-1-manual.json")
        << "{\"v\":1,\"id\":\"1-1-manual\",\"created\":1,\"cn\":1,\"kind\":\"manual\","
           "\"files\":{\"../x\":{\"sha\":\"" + SS::ShaToHex(Sha("x")) + "\",\"size\":1,\"ts\":1}}}";
    SS::Snapshot s;
    CHECK(!SS::Load(kAccount, app, "1-1-manual", s));
    InitApp(app);
    auto r = SS::Restore(kAccount, app, "1-1-manual", {});
    CHECK(!r.ok && r.errorCode == "snapshot_corrupt");
}

// ---- Capture and restore with the provider --------------------------------

void TestCorruptObjectAbortsRestore() {
    const uint32_t app = 20;
    InitApp(app);
    Commit(app, {{"a", "one"}}, 1);
    Commit(app, {{"a", "two"}}, 2);
    auto list = SS::List(kAccount, app);
    const SS::Snapshot* first = nullptr;
    for (const auto& s : list) if (s.cn == 1) first = &s;
    CHECK(first != nullptr);
    if (!first) return;
    std::string hex = SS::ShaToHex(Sha("one"));
    std::ofstream(fs::path(g_crRoot) / "snapshots" / std::to_string(kAccount) /
                  std::to_string(app) / "objects" / hex.substr(0, 2) / hex,
                  std::ios::binary | std::ios::trunc) << "tampered";
    const size_t before = SS::List(kAccount, app).size();
    auto r = SS::Restore(kAccount, app, first->id, {});
    CHECK(!r.ok && r.errorCode == "snapshot_corrupt");
    CHECK(CloudState(app).cn == 2);
    CHECK(LocalStorage::GetChangeNumber(kAccount, app) == 2);
    CHECK(SS::List(kAccount, app).size() == before);
}

void TestThinCacheCaptureDownloads() {
    const uint32_t app = 21;
    InitApp(app);
    auto published = Commit(app, {{"a", "cached"}, {"b", "only-in-cloud"}}, 1, /*capture=*/false);
    CHECK(CloudStorage::DeleteBlobStaged(kAccount, app, "b"));
    auto m = SS::AppMutex(kAccount, app);
    std::lock_guard<std::mutex> lk(*m);
    auto r = SS::CaptureCloudState(kAccount, app, published, SS::Kind::Auto, "", false, true);
    CHECK(r.ok && r.droppedMissing.empty());
    std::vector<uint8_t> out;
    CHECK(SS::ReadObject(kAccount, app, Sha("only-in-cloud"), out));
}

void TestOtherDeviceStateSurvivesGc() {
    const uint32_t app = 22;
    InitApp(app);
    Commit(app, {{"save", "mine-1"}}, 1);
    ForeignPublish(app, {{"save", "theirs-2"}}, 2);
    Commit(app, {{"save", "mine-3"}}, 3);      // replaces the other device's state; GC runs
    auto list = SS::List(kAccount, app);
    const SS::Snapshot* other = FindKind(list, SS::Kind::Cloud);
    CHECK(other != nullptr && other->cn == 2);
    std::vector<uint8_t> out;
    CHECK(SS::ReadObject(kAccount, app, Sha("theirs-2"), out) && Str(out) == "theirs-2");
}

void TestEndToEndRestoreAndUndo() {
    const uint32_t app = 23;
    InitApp(app);
    Commit(app, {{"a", "a1"}, {"b", "b1"}}, 1);
    Commit(app, {{"a", "a2"}, {"c", "c1"}}, 2);
    auto list = SS::List(kAccount, app);
    std::string firstId;
    for (const auto& s : list) if (s.cn == 1 && s.kind == SS::Kind::Auto) firstId = s.id;
    CHECK(!firstId.empty());

    PendingOpsJournal::RecordUploadBatchStart(kAccount, app);
    CHECK(PendingOpsJournal::HasInterruptedUpload(kAccount, app));

    // Dry run: counts only, nothing changes.
    const size_t snapshotsBefore = SS::List(kAccount, app).size();
    SS::RestoreOptions dry;
    dry.dryRun = true;
    auto preview = SS::Restore(kAccount, app, firstId, dry);
    CHECK(preview.ok && preview.dryRun);
    CHECK(preview.added == 1 && preview.changed == 1 && preview.removed == 1);
    CHECK(preview.newCn == 3);
    CHECK(CloudState(app).cn == 2);
    CHECK(SS::List(kAccount, app).size() == snapshotsBefore);

    // Left behind by an upload that failed earlier: neither may hide the restored save.
    const std::string appDir = LocalStorage::GetAppPath(kAccount, app);
    const auto pending = FileUtil::Utf8ToPath(appDir + CloudIntercept::kPendingPublishFilename);
    const auto outdated = FileUtil::Utf8ToPath(appDir + CloudIntercept::kOutdatedCopiesFilename);
    std::ofstream(pending) << "{}";
    std::ofstream(outdated) << "{}";
    auto r = SS::Restore(kAccount, app, firstId, {});
    CHECK(!fs::exists(pending) && !fs::exists(outdated));
    CHECK(r.ok);
    CHECK(r.newCn == 3 && r.prevCloudCn == 2 && !r.localOnly);
    CHECK(!r.preRestoreIds.empty());
    CHECK(r.warnings.empty());
    for (const auto& w : r.warnings) std::printf("  warning: %s\n", w.c_str());

    auto cloud = CloudState(app);
    CHECK(cloud.cn == 3 && cloud.files.size() == 2);
    CHECK(cloud.files.count("a") && cloud.files["a"].sha == Sha("a1"));
    CHECK(cloud.files.count("b") && cloud.files["b"].sha == Sha("b1"));
    CHECK(!cloud.files.count("c"));
    std::vector<uint8_t> blob;
    CHECK(CloudStorage::DownloadBlobBySha(kAccount, app, "a", Sha("a1"), blob) == CloudStorage::BlobFetch::Ok);

    CHECK(Str(CachedCopy(kAccount, app, "a")) == "a1");
    CHECK(Str(CachedCopy(kAccount, app, "b")) == "b1");
    CHECK(!LocalStorage::GetFileEntry(kAccount, app, "c").has_value());
    CHECK(LocalStorage::GetChangeNumber(kAccount, app) == 3);
    CHECK(CloudStorage::ManifestSnapshotExists(kAccount, app, 3));
    CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, app));

    // What Steam gets at its next launch (it last saw CN 2).
    CloudStorage::Manifest cloudManifest;
    for (const auto& [name, fe] : cloud.files) {
        CloudStorage::ManifestEntry me;
        me.sha = fe.sha;
        me.size = fe.size;
        me.timestamp = fe.timestamp;
        cloudManifest[name] = me;
    }
    auto delta = CloudStorage::ComputeManifestDelta(kAccount, app, 2, 3, cloudManifest);
    bool aChanged = false, bAdded = false, cDeleted = false;
    for (const auto& f : delta.files) {
        if (f.filename == "a" && !f.deleted && f.sha == Sha("a1")) aChanged = true;
        if (f.filename == "b" && !f.deleted) bAdded = true;
        if (f.filename == "c" && f.deleted) cDeleted = true;
    }
    CHECK(aChanged && bAdded && cDeleted && delta.files.size() == 3);

    // GC keeps what the restored state needs.
    CloudStorage::GarbageCollectBlobs(kAccount, app);
    CHECK(CloudStorage::DownloadBlobBySha(kAccount, app, "b", Sha("b1"), blob) == CloudStorage::BlobFetch::Ok);

    // The "Before restore" snapshot undoes it.
    std::string preId;
    for (const auto& s : SS::List(kAccount, app))
        if (s.kind == SS::Kind::PreRestore) preId = s.id;
    CHECK(!preId.empty());
    auto undo = SS::Restore(kAccount, app, preId, {});
    CHECK(undo.ok && undo.newCn == 4);
    auto back = CloudState(app);
    CHECK(back.files.size() == 2 && back.files.count("c") && back.files["a"].sha == Sha("a2"));
    CHECK(Str(CachedCopy(kAccount, app, "c")) == "c1");
}

// A file in the cloud that no list has can be another device's, which is about to publish.
void TestCleanUpLeavesRecentFiles() {
    const uint32_t app = 26;
    InitApp(app);
    Commit(app, {{"a", "a1"}}, 1);
    const auto store = [&](const std::string& content, int minutesAgo) {
        const fs::path blob = g_tmp / "provider" / std::to_string(kAccount) / std::to_string(app) /
                              "blobs" / "a" / SS::ShaToHex(Sha(content));
        std::ofstream(blob, std::ios::binary) << content;
        fs::last_write_time(blob, fs::file_time_type::clock::now() - std::chrono::minutes(minutesAgo));
        return blob;
    };
    const fs::path recent = store("being uploaded", 50), old = store("left over", 70);
    CloudStorage::SetOrphanMinAgeForTesting(60 * 60);
    Commit(app, {{"a", "a2"}}, 2);
    CHECK(fs::exists(recent) && !fs::exists(old));
    CloudStorage::SetOrphanMinAgeForTesting(0);
    Commit(app, {{"a", "a3"}}, 3);
    CHECK(!fs::exists(recent));
}

void TestOfflineCommitCapture() {
    const uint32_t app = 24;
    InitApp(app);
    Commit(app, {{"a", "online"}, {"b", "kept"}}, 1);
    // Offline batch at CN 2: "a" rewritten, "b" deleted, nothing published.
    const std::string offline = "offline";
    CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, "a",
          reinterpret_cast<const uint8_t*>(offline.data()), offline.size()));
    CloudStorage::DeleteBlobStaged(kAccount, app, "b");
    SS::OfflineBatch batch;
    batch.cn = 2;
    batch.uploads = {"a"};
    batch.deletes = {"b"};
    batch.uploadMeta["a"] = Ref(offline);
    {
        auto m = SS::AppMutex(kAccount, app);
        std::lock_guard<std::mutex> lk(*m);
        SS::CaptureCommittedOffline(kAccount, app, batch);
    }
    auto list = SS::List(kAccount, app);
    CHECK(!list.empty() && list[0].cn == 2 && list[0].label == "Not uploaded yet");
    CHECK(list[0].files.size() == 1 && list[0].files.count("a") &&
          list[0].files.at("a").sha == Sha(offline));
}

void TestLocalOnlyRestore() {
    CloudStorage::Shutdown();
    CloudStorage::Init(g_crRoot, nullptr);
    const uint32_t app = 30;
    InitApp(app);
    const std::string v1 = "local-v1";
    CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, "s",
          reinterpret_cast<const uint8_t*>(v1.data()), v1.size()));
    LocalStorage::SetChangeNumber(kAccount, app, 5);
    std::string id;
    {
        auto m = SS::AppMutex(kAccount, app);
        std::lock_guard<std::mutex> lk(*m);
        auto c = SS::CaptureLocalCache(kAccount, app, SS::Kind::Manual, "mine", false);
        CHECK(c.ok && !c.skippedDuplicate);
        id = c.id;
    }
    const std::string v2 = "local-v2";
    CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, "s",
          reinterpret_cast<const uint8_t*>(v2.data()), v2.size()));
    auto r = SS::Restore(kAccount, app, id, {});
    CHECK(r.ok && r.localOnly && r.newCn == 6);
    CHECK(Str(CachedCopy(kAccount, app, "s")) == v1);
    CHECK(LocalStorage::GetChangeNumber(kAccount, app) == 6);
    CHECK(!r.preRestoreIds.empty());
}

} // namespace

int main() {
    g_tmp = fs::temp_directory_path() /
            ("cr-snapshot-tests-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(g_tmp / "cr" / "storage");
    fs::create_directories(g_tmp / "provider");
    g_crRoot = FileUtil::PathToUtf8(g_tmp / "cr") + "/";
    g_storageRoot = g_crRoot + "storage/";

    LocalStorage::Init(g_storageRoot);
    LocalMetadataStore::Init(g_storageRoot);
    PendingOpsJournal::Init(g_storageRoot);
    auto provider = std::make_unique<LocalDiskProvider>();
    if (!provider->Init(FileUtil::PathToUtf8(g_tmp / "provider"))) {
        std::printf("FAIL: provider init\n");
        return 1;
    }
    CloudStorage::Init(g_crRoot, std::move(provider));
    SS::Init(g_crRoot, 3);
    SS::SetSweepGraceSecondsForTesting(0);
    CloudStorage::SetOrphanMinAgeForTesting(0);

    TestCaptureRoundTrip();
    TestDedupAndDuplicateSkip();
    TestBadContentWritesNothing();
    TestRetention();
    TestNameAndIdSafety();
    TestCorruptObjectAbortsRestore();
    TestThinCacheCaptureDownloads();
    TestOtherDeviceStateSurvivesGc();
    TestEndToEndRestoreAndUndo();
    TestCleanUpLeavesRecentFiles();
    TestOfflineCommitCapture();
    TestLocalOnlyRestore();

    CloudStorage::Shutdown();
    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("save_snapshots_tests passed\n");
    return 0;
}
