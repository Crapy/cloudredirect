// cloud_redirect_cli.exe - Windows CLI wrapper for cloud_redirect.dll
// This tiny executable loads the DLL and calls the CLI entry point.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <shellapi.h>
#include <cstdio>
#include <string>
#include <vector>

typedef int (*CliMainFn)(int argc, char** argv);

// The CLI reads every argument as UTF-8 (paths go through Utf8ToPath, labels
// are stored as-is). main()'s argv is in the ANSI code page, which mangles
// non-ASCII Steam paths and snapshot labels, so take the wide command line.
static std::string WideToUtf8(const wchar_t* w) {
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return std::string();
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

int main() {
    // Load the DLL from the same directory as this executable
    std::wstring dllPath(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, dllPath.data(), static_cast<DWORD>(dllPath.size()));
        if (len == 0) {
            fprintf(stderr, "Error: Cannot determine executable path\n");
            return 1;
        }
        if (len < dllPath.size()) { dllPath.resize(len); break; }
        dllPath.resize(dllPath.size() * 2);
    }

    // Replace exe name with dll name
    size_t lastSlash = dllPath.find_last_of(L"\\/");
    dllPath = (lastSlash == std::wstring::npos ? std::wstring() : dllPath.substr(0, lastSlash + 1))
              + L"cloud_redirect.dll";

    HMODULE hDll = LoadLibraryW(dllPath.c_str());
    if (!hDll) {
        fprintf(stderr, "Error: Cannot load %s (error %lu)\n",
                WideToUtf8(dllPath.c_str()).c_str(), GetLastError());
        return 1;
    }

    CliMainFn cliMain = (CliMainFn)GetProcAddress(hDll, "CloudRedirect_CliMain");
    if (!cliMain) {
        fprintf(stderr, "Error: Cannot find CloudRedirect_CliMain in DLL\n");
        FreeLibrary(hDll);
        return 1;
    }

    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        fprintf(stderr, "Error: Cannot read the command line (error %lu)\n", GetLastError());
        FreeLibrary(hDll);
        return 1;
    }
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(wargc) + 1);
    for (int i = 0; i < wargc; i++) args.push_back(WideToUtf8(wargv[i]));
    LocalFree(wargv);
    if (args.empty()) args.push_back("cloud_redirect_cli");

    // Prepend "--cli" to arguments if not already present
    // Allows: cloud_redirect_cli auth-status gdrive
    // Instead of: cloud_redirect_cli --cli auth-status gdrive
    if (args.size() < 2 || args[1] != "--cli")
        args.insert(args.begin() + 1, "--cli");

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int exitCode = cliMain(static_cast<int>(args.size()), argv.data());

    FreeLibrary(hDll);
    return exitCode;
}
