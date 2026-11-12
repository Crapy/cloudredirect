#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <linux/magic.h>

// Keep inode numbers as decimal strings: Json::Number stores a double and
// cannot represent every 64-bit inode exactly. Paths may be remapped by Steam's
// container or replaced atomically while the old file remains mapped.
namespace MappedFile {
inline std::string Identity(unsigned deviceMajor, unsigned deviceMinor, uint64_t inode) {
    if (!inode) return {};
    return std::to_string(deviceMajor) + ":" + std::to_string(deviceMinor) + ":" + std::to_string(inode);
}

inline std::string IdentityAtPath(const std::string& path) {
    struct stat metadata{};
    if (stat(path.c_str(), &metadata) != 0 || !S_ISREG(metadata.st_mode)) return {};
    return Identity(major(metadata.st_dev), minor(metadata.st_dev), metadata.st_ino);
}

struct Mapping {
    uintptr_t begin = 0, end = 0;
    std::string identity;
    uint64_t inode = 0;
    std::string path;
};

inline bool Parse(const std::string& line, Mapping& result) {
    unsigned long long begin = 0, end = 0, offset = 0, inode = 0;
    unsigned deviceMajor = 0, deviceMinor = 0;
    char permissions[5]{};
    int pathOffset = 0;
    if (sscanf(line.c_str(), "%llx-%llx %4s %llx %x:%x %llu %n",
               &begin, &end, permissions, &offset, &deviceMajor, &deviceMinor, &inode, &pathOffset) != 7 || begin >= end)
        return false;
    result = {static_cast<uintptr_t>(begin), static_cast<uintptr_t>(end),
              Identity(deviceMajor, deviceMinor, inode), inode, line.substr(pathOffset)};
    return true;
}

inline bool MatchesInstalled(const Mapping& mapping, const std::string& installedIdentity,
                             const std::string& processRoot) {
    if (installedIdentity.empty()) return false;
    if (mapping.identity == installedIdentity) return true;
    // Overlayfs reports the backing file's device in maps, but the overlay
    // device in stat(). Resolve the mapped path in that process's namespace
    // and require the installed identity AND matching inode. Deleted mappings
    // never use this fallback: their pathname may now refer to a replacement.
    if (!mapping.inode || mapping.path.empty() || mapping.path[0] != '/' ||
        mapping.path.ends_with(" (deleted)")) return false;
    const std::string path = processRoot + mapping.path;
    struct statfs filesystem{};
    struct stat metadata{};
    if (statfs(path.c_str(), &filesystem) != 0 || filesystem.f_type != OVERLAYFS_SUPER_MAGIC ||
        stat(path.c_str(), &metadata) != 0 || metadata.st_ino != mapping.inode) return false;
    return Identity(major(metadata.st_dev), minor(metadata.st_dev), metadata.st_ino) == installedIdentity;
}
}
