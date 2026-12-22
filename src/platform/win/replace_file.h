#pragma once
// The last step of an atomic write: the finished file takes the place of the old one.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>

namespace FileUtil {

// Windows refuses while something has either file open: another thread of ours reading
// it, a virus scanner, a sync client. That mostly takes milliseconds, so this tries again
// for about 0.6 s. GetLastError() tells why it failed.
inline bool ReplaceFileWhenFree(const std::filesystem::path& finished,
                                const std::filesystem::path& target) {
    for (DWORD waitMs = 5;; waitMs *= 2) {
        if (MoveFileExW(finished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        const DWORD error = GetLastError();
        const DWORD attributes = GetFileAttributesW(target.c_str());
        // "Access denied" also stands for a folder or a write-protected file in its place.
        const bool neverFree = attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) != 0;
        const bool inUse = error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION ||
                           error == ERROR_LOCK_VIOLATION;
        if (neverFree || !inUse || waitMs > 320) {
            SetLastError(error);
            return false;
        }
        Sleep(waitMs);
    }
}

} // namespace FileUtil
