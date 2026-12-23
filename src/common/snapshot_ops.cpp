// Save-snapshot orchestration: what to capture after a commit, and how a
// restore turns an old snapshot into the newest cloud state.
#include "save_snapshots.h"
#include "cloud_metadata_paths.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"
#include "file_util.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "log.h"
#include "manifest_store.h"
#include "notes.h"
#include "pending_ops_journal.h"
#include "token_store.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace SaveSnapshots {
namespace {

constexpr size_t kUploadChunkBytes = 64ull * 1024 * 1024;

Fetch FromBlobFetch(CloudStorage::BlobFetch f) {
    switch (f) {
        case CloudStorage::BlobFetch::Ok: return Fetch::Ok;
        case CloudStorage::BlobFetch::Missing: return Fetch::Missing;
        default: return Fetch::Error;
    }
}

// Cache first (only if it still holds exactly this version), then the cloud.
ContentSource CacheThenCloudSource(uint32_t accountId, uint32_t appId) {
    return [accountId, appId](const std::string& name, const FileRef& ref,
                              std::vector<uint8_t>& out) -> Fetch {
        if (CloudStorage::IsShuttingDown()) return Fetch::Error;
        std::vector<uint8_t> local;
        const FileRead read = LocalStorage::ReadFile(accountId, appId, name, local);
        if (read == FileRead::Ok && FileUtil::SHA1(local.data(), local.size()) == ref.sha) {
            out = std::move(local);
            return Fetch::Ok;
        }
        const Fetch there = CloudStorage::IsCloudActive()
            ? FromBlobFetch(CloudStorage::DownloadBlobBySha(accountId, appId, name, ref.sha, out))
            : Fetch::Error;
        // The cached copy may be the only one: don't give up on it.
        return there != Fetch::Ok && read == FileRead::Unreadable ? Fetch::Busy : there;
    };
}

ContentSource CacheOnlySource(uint32_t accountId, uint32_t appId) {
    return [accountId, appId](const std::string& name, const FileRef& ref,
                              std::vector<uint8_t>& out) -> Fetch {
        std::vector<uint8_t> local;
        const FileRead read = LocalStorage::ReadFile(accountId, appId, name, local);
        if (read == FileRead::Unreadable) return Fetch::Busy;
        if (read != FileRead::Ok || FileUtil::SHA1(local.data(), local.size()) != ref.sha)
            return Fetch::Error;
        out = std::move(local);
        return Fetch::Ok;
    };
}

ContentSource StoreOnlySource(uint32_t accountId, uint32_t appId) {
    return [accountId, appId](const std::string&, const FileRef& ref,
                              std::vector<uint8_t>& out) -> Fetch {
        return ReadObject(accountId, appId, ref.sha, out) ? Fetch::Ok : Fetch::Error;
    };
}

std::vector<std::string> LocalRootTokens(uint32_t accountId, uint32_t appId) {
    auto set = LocalMetadataStore::LoadRootTokens(accountId, appId);
    std::vector<std::string> out(set.begin(), set.end());
    std::sort(out.begin(), out.end());
    return out;
}

void AttachLocalFileTokens(uint32_t accountId, uint32_t appId, FileMap& files) {
    auto tokens = LocalMetadataStore::LoadFileTokens(accountId, appId);
    for (auto& [name, ref] : files) {
        auto it = tokens.find(name);
        if (it != tokens.end()) ref.rootToken = it->second;
    }
}

FileMap FilesFromState(const CloudStorage::CloudAppState& state) {
    FileMap files;
    for (const auto& [name, fe] : state.files) {
        FileRef ref;
        ref.sha = fe.sha;
        ref.size = fe.size;
        ref.timestamp = fe.timestamp;
        ref.persistState = fe.persistState;
        ref.platformsToSync = fe.platformsToSync;
        files.emplace(name, std::move(ref));
    }
    return files;
}

// Every save file in the cache right now, with the manifest's timestamps where
// the manifest still describes the same content. *complete: false when some can't be read now.
FileMap LocalCacheFiles(uint32_t accountId, uint32_t appId, bool* complete = nullptr) {
    FileMap files;
    auto manifest = CloudStorage::LoadLocalManifest(accountId, appId);
    for (auto& fe : LocalStorage::GetFileList(accountId, appId, complete)) {
        if (!IsSafeSaveName(fe.filename)) continue;
        FileRef ref;
        ref.sha = fe.sha;
        ref.size = fe.rawSize;
        ref.timestamp = fe.timestamp;
        auto mit = manifest.find(fe.filename);
        if (mit != manifest.end() && mit->second.sha == fe.sha && mit->second.timestamp)
            ref.timestamp = mit->second.timestamp;
        files.emplace(fe.filename, std::move(ref));
    }
    return files;
}

uint64_t HighestManifestSnapshotCn(uint32_t accountId, uint32_t appId) {
    uint64_t best = 0;
    std::error_code ec;
    const fs::path dir = FileUtil::Utf8ToPath(LocalStorage::GetAppPath(accountId, appId));
    if (!fs::is_directory(dir, ec)) return 0;
    const std::string prefix = "manifest.";
    const std::string suffix = ".cloudredirect";
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = FileUtil::PathToUtf8(it->path().filename());
        if (name.size() <= prefix.size() + suffix.size()) continue;
        if (name.compare(0, prefix.size(), prefix) != 0) continue;
        if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        const std::string num = name.substr(prefix.size(),
                                            name.size() - prefix.size() - suffix.size());
        if (num.empty() || num.size() > 19 ||
            num.find_first_not_of("0123456789") != std::string::npos) continue;
        best = (std::max)(best, static_cast<uint64_t>(std::stoull(num)));
    }
    return best;
}

std::string FormatLocalTime(uint64_t unixSeconds) {
    std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string FoldName(const std::string& name) {
#ifdef _WIN32
    std::string out = name;
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
#else
    return name;
#endif
}

} // namespace

CaptureResult CaptureCloudState(uint32_t accountId, uint32_t appId,
                                const CloudStorage::CloudAppState& state, Kind kind,
                                const std::string& label, bool allowMissing,
                                bool skipIfSameAsNewest) {
    CaptureRequest req;
    req.kind = kind;
    req.cn = state.cn;
    req.label = label;
    req.machine = state.session.machineName;
    req.files = FilesFromState(state);
    AttachLocalFileTokens(accountId, appId, req.files);
    req.rootTokens = LocalRootTokens(accountId, appId);
    req.allowMissing = allowMissing;
    req.skipIfSameAsNewest = skipIfSameAsNewest;
    return Capture(accountId, appId, req, CacheThenCloudSource(accountId, appId));
}

CaptureResult CaptureLocalCache(uint32_t accountId, uint32_t appId, Kind kind,
                                const std::string& label, bool skipIfSameAsNewest) {
    CaptureRequest req;
    req.kind = kind;
    req.cn = LocalStorage::GetChangeNumber(accountId, appId);
    req.label = label;
    bool complete = false;
    req.files = LocalCacheFiles(accountId, appId, &complete);
    if (!complete) {
        CaptureResult r;
        r.error = "some of this device's save files can't be read now";
        r.notNow = true;
        return r;
    }
    AttachLocalFileTokens(accountId, appId, req.files);
    req.rootTokens = LocalRootTokens(accountId, appId);
    req.skipIfSameAsNewest = skipIfSameAsNewest;
    return Capture(accountId, appId, req, CacheOnlySource(accountId, appId));
}

bool CaptureAfterPublish(uint32_t accountId, uint32_t appId,
                         const CloudStorage::CloudAppState& base,
                         const CloudStorage::CloudAppState& published) {
    if (!IsInitialized() || KeepAuto() == 0) return true;
    bool baseIsKept = true;
    // The state this publish replaced; GC is about to delete its blobs. Usually
    // already captured by this device; otherwise it is another device's save. (By its
    // files: a save of this device that never got there can have the same CN.)
    if (base.cn > 0 && !base.files.empty() && base.cn < published.cn &&
        !HasSnapshotOf(accountId, appId, FilesFromState(base))) {
        auto r = CaptureCloudState(accountId, appId, base, Kind::Cloud, "",
                                   /*allowMissing=*/true, /*skipIfSameAsNewest=*/true);
        if (!r.ok) {
            LOG("[Snapshots] app %u: could not keep replaced cloud state CN %llu: %s",
                appId, (unsigned long long)base.cn, r.error.c_str());
            baseIsKept = r.droppedMissing.size() == base.files.size();   // nothing left to keep
        }
    }
    if (!published.files.empty()) {
        auto r = CaptureCloudState(accountId, appId, published, Kind::Auto, "",
                                   /*allowMissing=*/true, /*skipIfSameAsNewest=*/true);
        if (!r.ok)
            LOG("[Snapshots] app %u: automatic snapshot of CN %llu failed: %s",
                appId, (unsigned long long)published.cn, r.error.c_str());
        for (const auto& name : r.droppedMissing)
            LOG("[Snapshots] app %u: %s had no content in the cloud; left out", appId, name.c_str());
    }
    PruneAuto(accountId, appId, KeepAuto());
    return baseIsKept;
}

bool CaptureCommittedOffline(uint32_t accountId, uint32_t appId, const OfflineBatch& batch) {
    if (!IsInitialized() || KeepAuto() == 0) return true;

    // Start from the newest known full state; the local manifest may be thin.
    FileMap files;
    bool haveBase = false;
    for (const auto& s : List(accountId, appId)) {
        if (s.kind == Kind::Auto || s.kind == Kind::Cloud) {
            files = s.files;
            haveBase = true;
            break;
        }
    }
    if (!haveBase) {
        CloudStorage::Manifest manifest;
        if (CloudStorage::ReadLocalManifest(accountId, appId, manifest) == FileRead::Unreadable)
            return false;
        for (const auto& [name, me] : manifest) {
            FileRef ref;
            ref.sha = me.sha;
            ref.size = me.size;
            ref.timestamp = me.timestamp;
            files.emplace(name, std::move(ref));
        }
    }
    // The player may have got other files from another device since: those are cached.
    // (Files that no list has any more were deleted there.)
    CloudStorage::CloudAppState known;
    CloudStorage::PeekLastKnownCloudState(accountId, appId, &known, nullptr);
    for (auto& [name, ref] : LocalCacheFiles(accountId, appId))
        if (files.count(name) || known.files.count(name)) files[name] = std::move(ref);

    for (const auto& name : batch.deletes) files.erase(name);
    for (const auto& name : batch.uploads) {
        if (CloudIntercept::IsReservedBlobFilename(name)) continue;
        FileRef ref;
        auto mit = batch.uploadMeta.find(name);
        if (mit != batch.uploadMeta.end() && mit->second.sha.size() == 20) {
            ref = mit->second;
        } else {
            auto entry = LocalStorage::GetFileEntry(accountId, appId, name);
            if (!entry) continue;
            if (entry->sha.empty()) return false;     // can't be read now
            ref.sha = entry->sha;
            ref.size = entry->rawSize;
            ref.timestamp = entry->timestamp;
        }
        files[name] = std::move(ref);
    }
    // One entry that can't be in a snapshot must not keep the others out.
    for (auto it = files.begin(); it != files.end();)
        it = it->second.sha.size() == 20 && IsSafeSaveName(it->first) ? std::next(it) : files.erase(it);
    if (files.empty()) return true;

    CaptureRequest req;
    req.kind = Kind::Auto;
    req.cn = batch.cn;
    req.label = "Not uploaded yet";
    req.files = std::move(files);
    AttachLocalFileTokens(accountId, appId, req.files);
    req.rootTokens = LocalRootTokens(accountId, appId);
    req.allowMissing = true;
    auto r = Capture(accountId, appId, req, CacheThenCloudSource(accountId, appId));
    if (!r.ok && !r.notNow) {
        req.allowUnreadable = true;   // better than none
        r = Capture(accountId, appId, req, CacheThenCloudSource(accountId, appId));
    }
    if (!r.ok)
        LOG("[Snapshots] app %u: offline snapshot of CN %llu failed: %s",
            appId, (unsigned long long)batch.cn, r.error.c_str());
    PruneAuto(accountId, appId, KeepAuto());
    return !r.notNow;
}

RestoreResult Restore(uint32_t accountId, uint32_t appId, const std::string& id,
                      const RestoreOptions& opts) {
    RestoreResult r;
    r.dryRun = opts.dryRun;
    auto fail = [&r](const char* code, const std::string& msg) {
        r.ok = false;
        r.errorCode = code;
        r.error = msg;
        LOG("[Snapshots] restore failed (%s): %s", code, msg.c_str());
        return r;
    };
    if (!IsInitialized()) return fail("not_initialized", "Snapshots are not initialized");

    auto appMutex = AppMutex(accountId, appId);
    std::lock_guard<std::mutex> lock(*appMutex);

    // 0. The snapshot must be complete and intact before anything changes.
    Snapshot snap;
    if (!IsValidId(id)) return fail("snapshot_not_found", "No snapshot with that id");
    if (!Load(accountId, appId, id, snap)) {
        return Exists(accountId, appId, id)
            ? fail("snapshot_corrupt", "The snapshot's index can't be read")
            : fail("snapshot_not_found", "No snapshot with that id");
    }
    if (snap.files.empty()) return fail("snapshot_corrupt", "The snapshot has no files");
    for (const auto& [name, ref] : snap.files) {
        std::vector<uint8_t> data;
        if (!ReadObject(accountId, appId, ref.sha, data))
            return fail("snapshot_corrupt", "The stored copy of " + name + " is missing or damaged");
    }
    r.files = snap.files.size();

    // 1. Current state: the cloud is authoritative when there is one.
    const bool cloud = CloudStorage::IsCloudActive();
    r.localOnly = !cloud;
    CloudStorage::CloudAppState base;
    std::unordered_map<std::string, CloudStorage::FileEntry> current;
    if (cloud) {
        auto fetched = CloudStorage::FetchCloudState(accountId, appId);
        if (fetched.status == CloudStorage::StateFetchStatus::Ok) {
            base = std::move(fetched.state);
        } else if (fetched.status != CloudStorage::StateFetchStatus::NotFound) {
            return fail("cloud_unavailable",
                        "Couldn't read the current cloud save; check your connection and try again");
        }
        current = base.files;
        r.sessionActiveElsewhere = base.hasActiveSession();
    } else {
        // Local-only: the files in the cache are the current save.
        bool complete = false;
        const FileMap cached = LocalCacheFiles(accountId, appId, &complete);
        if (!complete)
            return fail("local_unavailable",
                        "Some of this device's save files are in use right now; try again");
        for (const auto& [name, ref] : cached) {
            CloudStorage::FileEntry fe;
            fe.sha = ref.sha;
            fe.timestamp = ref.timestamp;
            fe.size = ref.size;
            current.emplace(name, std::move(fe));
        }
    }
    r.prevCloudCn = base.cn;
    r.prevLocalCn = LocalStorage::GetChangeNumber(accountId, appId);
    // Steam has the number of the last upload, even if that was cut short.
    if (!LocalStorage::IsChangeNumberKnown(accountId, appId) ||
        !PendingOpsJournal::IsReadable(accountId, appId))
        return fail("local_unavailable",
                    "CloudRedirect's notes on this game are in use right now; try again");
    if (const auto cutOff = PendingOpsJournal::InterruptedUpload(accountId, appId))
        r.prevLocalCn = (std::max)(r.prevLocalCn, cutOff->cn);

    // 2. Diff and the new change number (above anything Steam may have seen).
    for (const auto& [name, ref] : snap.files) {
        auto it = current.find(name);
        if (it == current.end()) ++r.added;
        else if (it->second.sha != ref.sha) ++r.changed;
    }
    for (const auto& [name, fe] : current)
        if (!snap.files.count(name)) ++r.removed;
    r.newCn = (std::max)({r.prevLocalCn, r.prevCloudCn,
                          HighestManifestSnapshotCn(accountId, appId)}) + 1;
    if (opts.dryRun) {
        r.ok = true;
        return r;
    }

    // 3. Keep what is there now, so this restore can be undone.
    FileMap cloudPreFiles;
    if (cloud && !base.files.empty()) {
        auto c = CaptureCloudState(accountId, appId, base, Kind::PreRestore, "Before restore",
                                   /*allowMissing=*/true, /*skipIfSameAsNewest=*/false);
        if (!c.ok)
            return fail("pre_restore_failed", "Couldn't save the current cloud save first: " + c.error);
        r.preRestoreIds.push_back(c.id);
        for (const auto& name : c.droppedMissing)
            r.warnings.push_back(name + " had no content in the cloud and isn't in the 'Before restore' snapshot");
        Snapshot pre;
        if (Load(accountId, appId, c.id, pre)) cloudPreFiles = std::move(pre.files);
    }
    {
        bool complete = false;
        FileMap localFiles = LocalCacheFiles(accountId, appId, &complete);
        if (!complete)
            return fail("local_unavailable",
                        "Some of this device's save files are in use right now; try again");
        if (!localFiles.empty() && !SameFiles(localFiles, cloudPreFiles)) {
            auto l = CaptureLocalCache(accountId, appId, Kind::PreRestore,
                                       "Before restore (this device)", /*skipIfSameAsNewest=*/false);
            if (!l.ok)
                return fail("pre_restore_failed", "Couldn't save this device's current save first: " + l.error);
            r.preRestoreIds.push_back(l.id);
        }
    }

    // Unchanged files keep their timestamp; replaced and added files get the
    // restore time so they never look older than what they replace.
    const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
    FileMap restored = snap.files;
    for (auto& [name, ref] : restored) {
        auto it = current.find(name);
        if (it != current.end() && it->second.sha == ref.sha) ref.timestamp = it->second.timestamp;
        else ref.timestamp = now;
    }

    // 4. Cloud: content first, then the state that points at it.
    if (cloud) {
        std::vector<std::pair<std::string, std::vector<uint8_t>>> chunk;
        size_t chunkBytes = 0;
        auto flush = [&]() -> bool {
            if (chunk.empty()) return true;
            bool ok = CloudStorage::UploadCasBlobs(accountId, appId, std::move(chunk));
            chunk.clear();
            chunkBytes = 0;
            return ok;
        };
        for (const auto& [name, ref] : restored) {
            std::vector<uint8_t> data;
            if (!ReadObject(accountId, appId, ref.sha, data))
                return fail("snapshot_corrupt", "The stored copy of " + name + " is missing or damaged");
            chunkBytes += data.size();
            chunk.emplace_back(name, std::move(data));
            if (chunkBytes >= kUploadChunkBytes && !flush())
                return fail("upload_failed", "Uploading the restored files failed; nothing was changed");
        }
        if (!flush())
            return fail("upload_failed", "Uploading the restored files failed; nothing was changed");

        CloudStorage::CloudAppState state = base;   // keeps quota, build id, machines, session
        state.files.clear();
        for (const auto& [name, ref] : restored) {
            CloudStorage::FileEntry fe;
            fe.sha = ref.sha;
            fe.timestamp = ref.timestamp;
            fe.size = ref.size;
            fe.persistState = ref.persistState;
            fe.platformsToSync = ref.platformsToSync;
            state.files.emplace(name, std::move(fe));
        }
        state.cn = r.newCn;
        CloudStorage::CloudAppState published;
        if (!CloudStorage::PublishCloudState(accountId, appId, state, /*lockOnly=*/false, &published))
            return fail("publish_failed",
                        "Publishing the restored save failed; the cloud save was not changed");
        if (published.files.size() != state.files.size())
            r.warnings.push_back(std::to_string(state.files.size() - published.files.size()) +
                                 " file(s) couldn't be confirmed in the cloud and were left out");
    }

    // 5. This device's cache and metadata. Best effort: the cloud is already right.
    {
        std::unordered_set<std::string> keep;
        for (const auto& [name, ref] : restored) keep.insert(FoldName(name));
        std::unordered_map<std::string, std::vector<uint8_t>> cacheShas;
        for (auto& fe : LocalStorage::GetFileList(accountId, appId)) {
            if (!keep.count(FoldName(fe.filename))) {
                if (!CloudStorage::DeleteBlobStaged(accountId, appId, fe.filename))
                    r.warnings.push_back("Couldn't remove " + fe.filename + " from this device's cache");
                continue;
            }
            cacheShas[fe.filename] = std::move(fe.sha);
        }
        for (const auto& [name, ref] : restored) {
            auto cit = cacheShas.find(name);
            if (cit == cacheShas.end() || cit->second != ref.sha) {
                std::vector<uint8_t> data;
                if (!ReadObject(accountId, appId, ref.sha, data) ||
                    !LocalStorage::WriteFileNoIncrement(accountId, appId, name,
                                                        data.empty() ? nullptr : data.data(),
                                                        data.size())) {
                    if (!cloud)
                        return fail("local_write_failed", "Couldn't write " + name +
                                    "; the save from before is still among the snapshots");
                    r.warnings.push_back("Couldn't write " + name + " to this device's cache");
                    continue;
                }
            }
            if (ref.timestamp) LocalStorage::SetFileTimestamp(accountId, appId, name, ref.timestamp);
        }

        // Tokens map files to their save folders; merge, never remove.
        auto rootTokens = CloudStorage::LoadRootTokens(accountId, appId);
        auto mergedRoots = rootTokens;
        for (const auto& t : snap.rootTokens) mergedRoots.insert(t);
        for (const auto& [name, ref] : restored)
            if (!ref.rootToken.empty()) mergedRoots.insert(ref.rootToken);
        if (mergedRoots != rootTokens && !CloudStorage::SaveRootTokens(accountId, appId, mergedRoots))
            r.warnings.push_back("Couldn't save the restored save folders' root tokens");
        auto fileTokens = CloudStorage::LoadFileTokens(accountId, appId);
        auto mergedFiles = fileTokens;
        for (const auto& [name, ref] : restored)
            if (!ref.rootToken.empty()) mergedFiles[name] = ref.rootToken;
        if (mergedFiles != fileTokens && !CloudStorage::SaveFileTokens(accountId, appId, mergedFiles))
            r.warnings.push_back("Couldn't save the restored files' folder tokens");

        CloudStorage::Manifest manifest;
        for (const auto& [name, ref] : restored) {
            CloudStorage::ManifestEntry me;
            me.sha = ref.sha;
            me.timestamp = ref.timestamp;
            me.size = ref.size;
            if (cloud) me.cloudCn = r.newCn;
            manifest.emplace(name, std::move(me));
        }
        if (!CloudStorage::SaveManifestLocal(accountId, appId, manifest))
            r.warnings.push_back("Couldn't save this device's manifest");
        LocalStorage::SetChangeNumber(accountId, appId, r.newCn);
        if (!LocalStorage::IsChangeNumberSaved(accountId, appId))
            r.warnings.push_back("Couldn't save this device's change number");
        // Steam diffs its last-seen change number against this new one: the
        // restored files download, files not in the snapshot are deleted.
        CloudStorage::SaveManifestSnapshot(accountId, appId, r.newCn);
        // An interrupted upload marker would make the next launch serve nothing.
        PendingOpsJournal::RecordUploadBatchEnd(accountId, appId);
        // Nor may a save that is still waiting for the cloud, or a file held back as
        // outdated, stand in the way of what was just restored.
        for (const char* file : {CloudIntercept::kPendingPublishFilename,
                                 CloudIntercept::kOutdatedCopiesFilename})
            Notes::Remove(LocalStorage::GetAppPath(accountId, appId) + file);
        // Nobody else would do it once this program has ended.
        bool settled = Notes::CatchUp();
        for (int i = 0; i < 5 && !settled; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            settled = Notes::CatchUp();
        }
        if (!settled)
            r.warnings.push_back("Something keeps this device's list of saves in use; if the game "
                                 "doesn't get the restored save, restore it again");
    }

    // The restored state is the newest save now.
    {
        CaptureRequest req;
        req.kind = Kind::Auto;
        req.cn = r.newCn;
        req.label = "Restored from " + FormatLocalTime(snap.createdUnix);
        req.files = restored;
        req.rootTokens = snap.rootTokens;
        req.skipIfSameAsNewest = false;
        auto c = Capture(accountId, appId, req, StoreOnlySource(accountId, appId));
        if (!c.ok) r.warnings.push_back("Couldn't record the restored state as a snapshot: " + c.error);
    }

    if (cloud && !CloudWorkQueue::DrainQueueForApp(accountId, appId))
        r.warnings.push_back("Some metadata uploads didn't finish; they'll be retried");

    LOG("[Snapshots] app %u: restored snapshot %s as CN %llu (%zu file(s), +%zu ~%zu -%zu)",
        appId, id.c_str(), (unsigned long long)r.newCn, r.files, r.added, r.changed, r.removed);
    r.ok = true;
    return r;
}

} // namespace SaveSnapshots
