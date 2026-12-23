#pragma once
// Platform abstraction for file I/O and path encoding.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// What came of reading a file. Unreadable: something has it open, or the system is short of
// something. The file may well be there, so this must never be treated like Missing.
enum class FileRead { Ok, Missing, Unreadable };

// The pauses between attempts at a file that something else is using: 5, 10, ... 320 ms, about
// 0.6 s in all. A thread spends at most 1.5 s at a stretch on them, plus a tenth of the time
// that passes. Steam's own thread must not be held up for long, however many files are in use.
class FilePatience {
public:
    explicit FilePatience(bool patient = true) : nextMs_(patient ? 5 : kLastMs + 1) {}
    // Sleeps and returns true, or returns false when it is time to give up.
    bool WaitMore() {
        if (nextMs_ > kLastMs) return false;
        using Clock = std::chrono::steady_clock;
        thread_local double allowanceMs = kStretchMs;
        thread_local Clock::time_point updated = Clock::now();
        const auto now = Clock::now();
        allowanceMs = (std::min)(kStretchMs, allowanceMs +
            std::chrono::duration<double, std::milli>(now - updated).count() / 10);
        updated = now;
        if (allowanceMs < nextMs_) return false;
        allowanceMs -= nextMs_;
#ifdef CLOUDREDIRECT_TESTING
        WaitedForTesting() += nextMs_;
#endif
        std::this_thread::sleep_for(Ms(nextMs_));
        nextMs_ *= 2;
        return true;
    }

#ifdef CLOUDREDIRECT_TESTING
    static std::atomic<int>& MsForTesting() {   // how many microseconds "1 ms" takes
        static std::atomic<int> us{1000};
        return us;
    }
    static std::atomic<int>& WaitedForTesting() {   // in all, on any thread
        static std::atomic<int> ms{0};
        return ms;
    }
    static std::chrono::microseconds Ms(int ms) { return std::chrono::microseconds(ms * MsForTesting()); }
#else
    static std::chrono::milliseconds Ms(int ms) { return std::chrono::milliseconds(ms); }
#endif

private:
    static constexpr int kLastMs = 320;
    static constexpr double kStretchMs = 1500;
    int nextMs_;
};

#ifdef CLOUDREDIRECT_TESTING
// Tests: true when something is to be in the way of this attempt.
enum class FileOp { Read, Write, Remove };
using FileInUseHook = bool (*)(FileOp op, const std::string& path);
inline std::atomic<FileInUseHook>& FileInUseForTesting() {
    static std::atomic<FileInUseHook> hook{nullptr};
    return hook;
}
#define CR_FILE_IN_USE(op, path) \
    (FileInUseForTesting().load() && FileInUseForTesting().load()(FileOp::op, path))
#else
#define CR_FILE_IN_USE(op, path) false
#endif

struct IPlatform {
    virtual ~IPlatform() = default;
    
    // Path encoding: UTF-8 string <-> std::filesystem::path
    // On Windows, paths are wide (UTF-16); on Linux, paths are narrow (UTF-8).
    virtual std::filesystem::path Utf8ToPath(const std::string& utf8) = 0;
    virtual std::string PathToUtf8(const std::filesystem::path& p) = 0;
    
    // Wide string conversion (Windows-specific, identity on Linux)
    virtual std::string WideToUtf8(const wchar_t* w) = 0;
    virtual std::string WideToUtf8(const wchar_t* w, size_t len) = 0;
    
    // Another program can have a file open just when it is to be read, replaced or removed.
    // These wait for it for a moment (FilePatience), unless patient is false, and say so if
    // that didn't help. They never get into each other's way.

    // Atomic file write: write to a temporary file beside it, sync, rename over the target.
    // Returns true on success, else errno / GetLastError() tell why.
    virtual bool AtomicWriteBinary(const std::string& path, const void* data, size_t len,
                                   bool patient = true) = 0;
    bool AtomicWriteText(const std::string& path, const std::string& content, bool patient = true) {
        return AtomicWriteBinary(path, content.data(), content.size(), patient);
    }

    // Reads a whole file. Anything but a file at this path (a folder) counts as Missing.
    virtual FileRead ReadWholeFile(const std::string& path, std::vector<uint8_t>& out,
                                   bool patient = true) = 0;

    // Returns true once there is no such file, also when there was none.
    virtual bool RemoveFile(const std::string& path, bool patient = true) = 0;

    // Makes sure that a file that was just written is there after a power cut, and with it
    // everything that was written into its folder before.
    virtual void SyncPlacement(const std::string& path) = 0;
    
    // Path containment check: returns true if fullPath is under root.
    // Case-insensitive on Windows, case-sensitive on Linux.
    virtual bool IsPathWithin(const std::string& root, const std::string& fullPath) = 0;
    
    // Remove empty dirs from startDir up to stopAt.
    virtual void CleanupEmptyDirsUpTo(const std::string& startDir, const std::string& stopAt) = 0;
    
    // Check if path is a reparse point that redirects elsewhere (junctions, symlinks).
    // Always returns false on Linux.
    virtual bool IsPathRedirectingReparsePoint(const std::string& path) = 0;
    
    // Platform path separator: '\\' on Windows, '/' on Linux
    virtual char PathSeparator() const = 0;
    virtual const char* PathSeparatorStr() const = 0;
    
    // Normalize path separators: replace '/' with '\\' on Windows, no-op on Linux.
    virtual std::string NormalizePath(const std::string& path) const = 0;
    
    // SHA1 hash: returns 20-byte hash of input data.
    virtual std::vector<uint8_t> SHA1(const void* data, size_t len) = 0;
};

// Global platform instance - swappable for tests.
// Returns the real platform adapter by default.
IPlatform& Platform();
