// Windows platform adapter implementation
#include "platform.h"
#include <cstring>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <ShlObj.h>

class WindowsPlatform : public IPlatform {
public:
    std::filesystem::path Utf8ToPath(const std::string& utf8) override {
        if (utf8.empty()) return {};
        int wideLen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(),
                                          nullptr, 0);
        if (wideLen <= 0) return {};
        std::wstring wide((size_t)wideLen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(),
                            wide.data(), wideLen);
        return std::filesystem::path(std::move(wide));
    }
    
    std::string PathToUtf8(const std::filesystem::path& p) override {
        const std::wstring& wide = p.native();
        if (wide.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(),
                                      nullptr, 0, nullptr, nullptr);
        if (len <= 0) return {};
        std::string out((size_t)len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(),
                            out.data(), len, nullptr, nullptr);
        return out;
    }
    
    std::string WideToUtf8(const wchar_t* w) override {
        if (!w || !*w) return {};
        int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1,
                                      nullptr, 0, nullptr, nullptr);
        if (len <= 1) return {};
        std::string s(static_cast<size_t>(len - 1), '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1,
                                s.data(), len, nullptr, nullptr) <= 0) {
            return {};
        }
        return s;
    }
    
    std::string WideToUtf8(const wchar_t* w, size_t len) override {
        if (!w || len == 0) return {};
        int outLen = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)len,
                                         nullptr, 0, nullptr, nullptr);
        if (outLen <= 0) return {};
        std::string s(static_cast<size_t>(outLen), '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)len,
                                s.data(), outLen, nullptr, nullptr) <= 0) {
            return {};
        }
        return s;
    }
    
    bool AtomicWriteBinary(const std::string& path, const void* data, size_t len,
                           bool patient) override {
        const auto target = Long(Utf8ToPath(path));
        if (target.empty()) {
            SetLastError(ERROR_INVALID_NAME);
            return false;
        }
        const auto tmp = TemporaryBeside(target);
        // Open until it is in place: nobody who doesn't share deleting can open it meanwhile.
        HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, kShareAll, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        DWORD error = WriteAll(file, data, len);
        if (error == 0) {
            FilePatience patience(patient);
            do {
                if (CR_FILE_IN_USE(Write, path)) error = ERROR_SHARING_VIOLATION;
                else if (file == INVALID_HANDLE_VALUE) error = MoveOver(tmp, target);
                else error = PutInPlace(file, target);
                if (IsUnsupported(error)) {          // not NTFS: a USB stick, some network drives
                    CloseHandle(file);
                    file = INVALID_HANDLE_VALUE;
                    error = MoveOver(tmp, target);
                }
            } while (error != 0 && IsInUse(error, target) && patience.WaitMore());
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (error == 0) return true;
        DeleteFileW(tmp.c_str());
        SetLastError(error);
        return false;
    }

    FileRead ReadWholeFile(const std::string& path, std::vector<uint8_t>& out,
                           bool patient) override {
        const auto file = Long(Utf8ToPath(path));
        FilePatience patience(patient);
        for (;;) {
            const DWORD error = file.empty() ? ERROR_INVALID_NAME :
                CR_FILE_IN_USE(Read, path) ? ERROR_SHARING_VIOLATION : TryRead(file, out);
            if (error == 0) return FileRead::Ok;
            out.clear();
            if (IsNotThere(error) || IsFolder(file)) return FileRead::Missing;
            if (!patience.WaitMore()) {
                SetLastError(error);
                return FileRead::Unreadable;
            }
        }
    }

    bool RemoveFile(const std::string& path, bool patient) override {
        const auto file = Long(Utf8ToPath(path));
        FilePatience patience(patient);
        for (;;) {
            const DWORD error = file.empty() ? ERROR_INVALID_NAME :
                CR_FILE_IN_USE(Remove, path) ? ERROR_SHARING_VIOLATION : TryRemove(file);
            if (error == 0 || IsNotThere(error)) return true;
            if (!IsInUse(error, file) || !patience.WaitMore()) {
                SetLastError(error);
                return false;
            }
        }
    }

    bool IsPathWithin(const std::string& root, const std::string& fullPath) override {
        std::error_code ec;
        auto canonRoot = std::filesystem::weakly_canonical(Utf8ToPath(root), ec);
        if (ec) return false;
        auto canonPath = std::filesystem::weakly_canonical(Utf8ToPath(fullPath), ec);
        if (ec) return false;
        std::string rootStr = PathToUtf8(canonRoot);
        std::string pathStr = PathToUtf8(canonPath);
        if (pathStr.size() < rootStr.size()) return false;
        if (_strnicmp(pathStr.c_str(), rootStr.c_str(), rootStr.size()) != 0) return false;
        return pathStr.size() == rootStr.size() ||
               pathStr[rootStr.size()] == '\\' ||
               pathStr[rootStr.size()] == '/';
    }
    
    void CleanupEmptyDirsUpTo(const std::string& startDir, const std::string& stopAt) override {
        if (startDir.empty() || stopAt.empty()) return;
        std::error_code ec;
        auto canonStop = std::filesystem::weakly_canonical(Utf8ToPath(stopAt), ec);
        if (ec) return;
        auto cur = std::filesystem::weakly_canonical(Utf8ToPath(startDir), ec);
        if (ec) return;

        const std::string stopStr = PathToUtf8(canonStop);

        for (int i = 0; i < 256; ++i) {
            const std::string curStr = PathToUtf8(cur);
            if (curStr.size() <= stopStr.size()) break;
            if (_strnicmp(curStr.c_str(), stopStr.c_str(), stopStr.size()) != 0) break;
            const char sep = curStr[stopStr.size()];
            if (sep != '\\' && sep != '/') break;

            ec.clear();
            bool removed = std::filesystem::remove(cur, ec);
            if (ec || !removed) break;

            if (!cur.has_parent_path()) break;
            auto parent = cur.parent_path();
            if (parent == cur) break;
            cur = std::move(parent);
        }
    }
    
    bool IsPathRedirectingReparsePoint(const std::string& path) override {
        auto wpath = Utf8ToPath(path);
        if (wpath.empty()) return false;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(wpath.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return false;
        FindClose(h);
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return false;
        switch (fd.dwReserved0) {
            case IO_REPARSE_TAG_MOUNT_POINT:
            case IO_REPARSE_TAG_SYMLINK:
                return true;
            default:
                return false;
        }
    }
    
    char PathSeparator() const override { return '\\'; }
    const char* PathSeparatorStr() const override { return "\\"; }
    
    std::string NormalizePath(const std::string& path) const override {
        std::string result = path;
        std::replace(result.begin(), result.end(), '/', '\\');
        return result;
    }
    
    std::vector<uint8_t> SHA1(const void* data, size_t len) override {
        std::vector<uint8_t> hash(20, 0);
        HCRYPTPROV hProv = 0;
        HCRYPTHASH hHash = 0;
        if (!CryptAcquireContextW(&hProv, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
            return hash;
        if (!CryptCreateHash(hProv, CALG_SHA1, 0, 0, &hHash)) {
            CryptReleaseContext(hProv, 0);
            return hash;
        }
        CryptHashData(hHash, (const BYTE*)data, len > UINT32_MAX ? 0 : (DWORD)len, 0);
        if (len > UINT32_MAX) { CryptDestroyHash(hHash); CryptReleaseContext(hProv, 0); return {}; }
        DWORD hashLen = 20;
        CryptGetHashParam(hHash, HP_HASHVAL, hash.data(), &hashLen, 0);
        CryptDestroyHash(hHash);
        CryptReleaseContext(hProv, 0);
        return hash;
    }
    
    void SyncPlacement(const std::string& path) override {
        const HANDLE file = CreateFileW(Long(Utf8ToPath(path)).c_str(), GENERIC_WRITE, kShareAll,
                                        nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        FlushFileBuffers(file);             // its place in the folder included
        CloseHandle(file);
    }

private:
    // How our own threads open files: none keeps another from replacing or removing one.
    static constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    // Long paths need the prefix, and Windows then takes the rest literally.
    static std::filesystem::path Long(const std::filesystem::path& path) {
        auto normal = path.lexically_normal().make_preferred();
        const std::wstring& s = normal.native();
        if (s.size() < 200 || s[1] != L':' || s[2] != L'\\') return normal;
        return std::filesystem::path(L"\\\\?\\" + s);
    }

    // In the same folder, so that it can be renamed. The suffix is reserved for files of
    // CloudRedirect: nothing takes it for a save, and no save of a game is called that.
    static std::filesystem::path TemporaryBeside(const std::filesystem::path& path) {
        static const uint32_t ours = std::random_device{}();   // the folder can be shared
        static std::atomic<uint32_t> seq{0};
        return Long(path.parent_path() / (std::to_wstring(ours) + L"." +
            std::to_wstring(seq.fetch_add(1)) + L".tmp.cloudredirect"));
    }

    static bool IsNotThere(DWORD error) {
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ||
               error == ERROR_INVALID_NAME || error == ERROR_BAD_PATHNAME;
    }
    static bool IsFolder(const std::filesystem::path& path) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }
    // Worth another try in a moment. "Access denied" also stands for a file that is being
    // deleted, for a folder in its place, and for missing rights (those waits are bounded).
    static bool IsInUse(DWORD error, const std::filesystem::path& path) {
        switch (error) {
            case ERROR_ACCESS_DENIED: return !IsFolder(path);
            case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_USER_MAPPED_FILE:
            case ERROR_TOO_MANY_OPEN_FILES: case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY:
            case ERROR_NO_SYSTEM_RESOURCES: return true;
            default: return false;
        }
    }
    static bool IsUnsupported(DWORD error) {
        return error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED ||
               error == ERROR_INVALID_FUNCTION || error == ERROR_CALL_NOT_IMPLEMENTED ||
               error == ERROR_INVALID_LEVEL;
    }

    // The functions below return 0 or what went wrong.

    static DWORD WriteAll(HANDLE file, const void* data, size_t len) {
        const char* p = static_cast<const char*>(data);
        while (len > 0) {
            const DWORD chunk = len > 0x40000000u ? 0x40000000u : static_cast<DWORD>(len);
            DWORD written = 0;
            if (!WriteFile(file, p, chunk, &written, nullptr)) return GetLastError();
            if (written == 0) return ERROR_WRITE_FAULT;
            p += written;
            len -= written;
        }
        return FlushFileBuffers(file) ? 0 : GetLastError();
    }

    // Unlike MoveFileEx this also works while a reader that shares deleting has the target
    // open. It goes on reading the old content.
    static DWORD PutInPlace(HANDLE finished, const std::filesystem::path& target) {
        const std::wstring& name = target.native();
        const size_t bytes = name.size() * sizeof(wchar_t);
        std::vector<uint8_t> buffer(sizeof(FILE_RENAME_INFO) + bytes);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        info->FileNameLength = static_cast<DWORD>(bytes);
        memcpy(info->FileName, name.data(), bytes);
        return SetFileInformationByHandle(finished, FileRenameInfoEx, info,
                                          static_cast<DWORD>(buffer.size())) ? 0 : GetLastError();
    }

    static DWORD MoveOver(const std::filesystem::path& finished, const std::filesystem::path& target) {
        return MoveFileExW(finished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)
            ? 0 : GetLastError();
    }

    static DWORD TryRead(const std::filesystem::path& path, std::vector<uint8_t>& out) {
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        DWORD error = 0;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size)) error = GetLastError();
        else {
            try {
                out.resize(static_cast<size_t>(size.QuadPart));
            } catch (const std::exception&) {
                error = ERROR_NOT_ENOUGH_MEMORY;
            }
        }
        for (size_t have = 0; !error && have < out.size();) {
            const DWORD want = static_cast<DWORD>((std::min)(out.size() - have, size_t{0x40000000}));
            DWORD got = 0;
            if (!ReadFile(file, out.data() + have, want, &got, nullptr)) error = GetLastError();
            else if (got == 0) error = ERROR_HANDLE_EOF;       // cut short meanwhile
            else have += got;
        }
        CloseHandle(file);
        return error;
    }

    // The name is free at once, even while a reader that shares deleting has the file open.
    static DWORD TryRemove(const std::filesystem::path& path) {
        const HANDLE file = CreateFileW(path.c_str(), DELETE, kShareAll, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        FILE_DISPOSITION_INFO_EX info{};
        info.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
        const DWORD error = SetFileInformationByHandle(file, FileDispositionInfoEx, &info,
                                                       sizeof(info)) ? 0 : GetLastError();
        CloseHandle(file);
        if (!IsUnsupported(error)) return error;
        return DeleteFileW(path.c_str()) ? 0 : GetLastError();
    }
};

// Global platform instance management
static WindowsPlatform g_realPlatform;
static IPlatform* g_currentPlatform = &g_realPlatform;

IPlatform& Platform() {
    return *g_currentPlatform;
}
