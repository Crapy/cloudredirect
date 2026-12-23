#pragma once
// CloudRedirect's own small files: what is waiting for the cloud, change numbers, file lists,
// folder tokens. Something else can have one open just when it is to be read, replaced or
// removed (a virus scanner, a backup), for milliseconds or for as long as Steam runs. Then
//  - reading says that it can't tell, instead of calling the note missing. What this process
//    has read or written before it still knows, though: nobody else writes these files while
//    Steam runs, except a restore from the command line, which counts once it can be read;
//  - a change that doesn't get to the disk counts here all the same, and is made up for as
//    soon as that works. Save and Remove return false then: whoever needs it to outlast this
//    process has to keep what it replaces.

#include "file_util.h"
#include "log.h"

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Notes {

// nullopt: no such file.
using Content = std::optional<std::string>;

struct Store {
    std::mutex mtx;
    std::unordered_map<std::string, Content> known;   // last read or written
    std::unordered_map<std::string, Content> owed;    // not on the disk yet
    std::chrono::steady_clock::time_point nextTry{};  // for what is owed
};
inline Store& TheStore() {
    static Store& store = *new Store();   // never destroyed: detached threads can still use it
    return store;
}

inline std::string NameOf(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Caller holds the store's lock.
inline bool Apply(const std::string& path, const Content& content, bool patient) {
    return content ? Platform().AtomicWriteText(path, *content, patient)
                   : Platform().RemoveFile(path, patient);
}

// Makes up for what is owed. Caller holds the store's lock.
inline bool SettleLocked(Store& store, bool patient) {
    if (store.owed.empty()) return true;
    const auto now = std::chrono::steady_clock::now();
    if (!patient && now < store.nextTry) return false;
    store.nextTry = now + FilePatience::Ms(500);
    for (auto it = store.owed.begin(); it != store.owed.end();) {
        if (!Apply(it->first, it->second, patient)) { ++it; continue; }
        LOG("[Notes] %s: %s after all", NameOf(it->first).c_str(), it->second ? "saved" : "removed");
        it = store.owed.erase(it);
    }
    return store.owed.empty();
}

inline bool ChangeTo(const std::string& path, Content content, bool remember) {
    Store& store = TheStore();
    std::lock_guard<std::mutex> lock(store.mtx);
    const bool done = Apply(path, content, /*patient=*/true);
    if (done) {
        store.owed.erase(path);
        SettleLocked(store, /*patient=*/false);
    } else {
        LOG("[Notes] %s can't be %s now; doing that as soon as it works", NameOf(path).c_str(),
            content ? "saved" : "removed");
        store.owed[path] = content;
    }
    if (remember) store.known[path] = std::move(content);
    return done;
}

// True when the note is on the disk. remember: keep what it says in memory, for when it
// can't be read later (not for the many copies of a game's file list).
inline bool Save(const std::string& path, const std::string& content, bool remember = true) {
    return ChangeTo(path, content, remember);
}

// Replaces the note, or leaves it as it was: on the disk and for this process.
inline bool SaveOrKeep(const std::string& path, const std::string& content) {
    Store& store = TheStore();
    std::lock_guard<std::mutex> lock(store.mtx);
    if (!Apply(path, content, /*patient=*/true)) {
        LOG("[Notes] %s can't be saved now", NameOf(path).c_str());
        return false;
    }
    Platform().SyncPlacement(path);
    store.owed.erase(path);
    store.known[path] = content;
    return true;
}

// True when the disk says the same as this process.
inline bool IsSettled(const std::string& path) {
    Store& store = TheStore();
    std::lock_guard<std::mutex> lock(store.mtx);
    return store.owed.count(path) == 0;
}

// True when the note is gone from the disk.
inline bool Remove(const std::string& path, bool remember = true) {
    return ChangeTo(path, std::nullopt, remember);
}

inline FileRead Load(const std::string& path, std::string& content, bool remember = true) {
    const auto give = [&content](const Content& c) {
        content = c.value_or(std::string());
        return c ? FileRead::Ok : FileRead::Missing;
    };
    Store& store = TheStore();
    std::lock_guard<std::mutex> lock(store.mtx);
    SettleLocked(store, /*patient=*/false);
    const auto owed = store.owed.find(path);
    if (owed != store.owed.end()) return give(owed->second);

    std::vector<uint8_t> bytes;
    const FileRead read = Platform().ReadWholeFile(path, bytes);
    if (read != FileRead::Unreadable) {
        const Content found = read == FileRead::Ok
            ? Content(std::string(bytes.begin(), bytes.end())) : std::nullopt;
        if (remember) store.known[path] = found;
        return give(found);
    }
    const auto known = store.known.find(path);
    LOG("[Notes] %s can't be read now%s", NameOf(path).c_str(),
        known == store.known.end() ? "" : "; going by what it said before");
    if (known != store.known.end()) return give(known->second);
    content.clear();
    return FileRead::Unreadable;
}

// False when neither the disk nor this process can tell what the note says.
inline bool IsKnown(const std::string& path) {
    {
        Store& store = TheStore();
        std::lock_guard<std::mutex> lock(store.mtx);
        if (store.known.count(path) || store.owed.count(path)) return true;
    }
    std::string unused;
    return Load(path, unused) != FileRead::Unreadable;
}

// Before this process ends: whatever is owed then is lost.
inline bool CatchUp() {
    Store& store = TheStore();
    std::lock_guard<std::mutex> lock(store.mtx);
    if (SettleLocked(store, /*patient=*/true)) return true;
    for (const auto& [path, content] : store.owed)
        LOG("[Notes] %s could not be %s", NameOf(path).c_str(), content ? "saved" : "removed");
    return false;
}

} // namespace Notes
