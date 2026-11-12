// Optional manual integration probe; never linked into CloudRedirect.
// Uses only public, versioned ABI entrypoints. No Steam SDK headers or binaries
// are included. Slot order is documented by Valve's public Source SDK:
// https://github.com/ValveSoftware/source-sdk-2013/blob/master/src/public/steam/isteamclient.h
// https://github.com/ValveSoftware/source-sdk-2013/blob/master/src/public/steam/isteamremotestorage.h
// https://github.com/ValveSoftware/source-sdk-2013/blob/master/src/public/steam/isteamutils.h
// https://github.com/ValveSoftware/source-sdk-2013/blob/master/src/public/steam/steam_api_internal.h
// Modern dynamic initialization: https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_164/steam_api.h
// API semantics: https://partner.steamgames.com/doc/api/ISteamRemoteStorage
//
// A local read after a write does NOT prove a cloud transfer. Run write/read/
// delete as separate phases and verify Steam upload/download logs and provider
// contents between them. This connects as the selected app; Steam may record
// normal session playtime. No statistics or achievement methods are called.

#include <dlfcn.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

template<class Function>
static Function method(void *object, unsigned slot)
{
    return reinterpret_cast<Function>((*reinterpret_cast<void ***>(object))[slot]);
}

static bool isProbeName(const std::string &name)
{
    constexpr const char *prefix = "cloudredirect-probe-";
    const size_t prefixSize = std::strlen(prefix);
    if (name.size() != prefixSize + 32 + 4 || name.compare(0, prefixSize, prefix) ||
        name.compare(name.size() - 4, 4, ".bin")) return false;
    for (size_t i = prefixSize; i < prefixSize + 32; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        std::fprintf(stderr, "Usage: %s /absolute/path/steamclient.so-or-libsteam_api.so APPID check|write|read|delete cloudredirect-probe-<32 lowercase hex>.bin\n", argv[0]);
        return 2;
    }
    const std::string libraryPath = argv[1], operation = argv[3], name = argv[4];
    char *end = nullptr;
    const unsigned long app = std::strtoul(argv[2], &end, 10);
    if (libraryPath.empty() || libraryPath[0] != '/' || !app || app > UINT32_MAX || !end || *end ||
        !isProbeName(name) || (operation != "check" && operation != "write" && operation != "read" && operation != "delete")) {
        std::fputs("Invalid arguments. Only a unique CloudRedirect probe filename is accepted.\n", stderr);
        return 2;
    }
    const std::string appId = std::to_string(app);
    const std::string payload = "CloudRedirect integration probe\napp=" + appId + "\nname=" + name + "\n";
    setenv("SteamAppId", appId.c_str(), 1);
    setenv("SteamGameId", appId.c_str(), 1);
    void *library = dlopen(libraryPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    void* utils = nullptr;
    std::function<void()> close;
    std::function<void*()> getStorage;
    auto initialize = reinterpret_cast<bool (*)()>(dlsym(library, "SteamAPI_Init"));
    auto initializeFlat = reinterpret_cast<int (*)(char*)>(dlsym(library, "SteamAPI_InitFlat"));
    if (initialize || initializeFlat) {
        auto shutdown = reinterpret_cast<void (*)()>(dlsym(library, "SteamAPI_Shutdown"));
        auto userHandle = reinterpret_cast<int (*)()>(dlsym(library, "SteamAPI_GetHSteamUser"));
        auto findInterface = reinterpret_cast<void *(*)(int, const char *)>(
            dlsym(library, "SteamInternal_FindOrCreateUserInterface"));
        if (!shutdown || !userHandle || !findInterface) {
            std::fprintf(stderr, "SteamAPI required exports missing: Shutdown=%d GetHSteamUser=%d FindOrCreateUserInterface=%d\n",
                         shutdown != nullptr, userHandle != nullptr, findInterface != nullptr);
            return 1;
        }
        char error[1024] = {};
        const int initializeResult = initializeFlat ? initializeFlat(error) : (initialize() ? 0 : 1);
        if (initializeResult != 0) {
            std::fprintf(stderr, "SteamAPI initialization failed (result=%d): %.1023s\n", initializeResult, error);
            std::fputs("Use the selected app's steam_appid.txt in the working directory.\n", stderr);
            return 1;
        }
        close = [shutdown] { shutdown(); };
        const int user = userHandle();
        utils = findInterface(0, "SteamUtils010");
        getStorage = [findInterface, user] {
            return findInterface(user, "STEAMREMOTESTORAGE_INTERFACE_VERSION016");
        };
    } else {
        using Factory = void *(*)(const char *, int *);
        auto factory = reinterpret_cast<Factory>(dlsym(library, "CreateInterface"));
        if (!factory) { std::fputs("Neither SteamAPI_InitFlat, SteamAPI_Init nor CreateInterface is available.\n", stderr); return 1; }
        int result = -1;
        void *client = factory("SteamClient020", &result);
        if (!client) { std::fputs("SteamClient020 is unavailable.\n", stderr); return 1; }
        const int pipe = method<int (*)(void *)>(client, 0)(client);
        if (!pipe) { std::fputs("Steam pipe creation failed. Steam must be running.\n", stderr); return 1; }
        const int user = method<int (*)(void *, int)>(client, 2)(client, pipe);
        close = [client, user, pipe] {
            if (user) method<void (*)(void *, int, int)>(client, 4)(client, pipe, user);
            method<bool (*)(void *, int)>(client, 1)(client, pipe);
        };
        if (!user) { std::fputs("No logged-in global Steam user.\n", stderr); close(); return 1; }
        utils = method<void *(*)(void *, int, const char *)>(client, 9)(client, pipe, "SteamUtils010");
        getStorage = [client, user, pipe] {
            return method<void *(*)(void *, int, int, const char *)>(client, 17)(
                client, user, pipe, "STEAMREMOTESTORAGE_INTERFACE_VERSION016");
        };
    }
    // Never trust environment variables as evidence of the actual pipe context.
    // GetAppID is slot 9 of the public SteamUtils010 interface.
    if (!utils) { std::fputs("SteamUtils010 is unavailable; no storage access attempted.\n", stderr); close(); return 1; }
    const uint32_t effectiveApp = method<uint32_t (*)(void *)>(utils, 9)(utils);
    std::printf("requested_app=%s effective_app=%u\n", appId.c_str(), effectiveApp);
    if (effectiveApp != app) {
        std::fputs("App context mismatch; refusing all storage operations.\n", stderr);
        close();
        return 1;
    }
    if (operation == "check") { close(); return 0; }
    // Do not dlclose: Steam owns worker threads until normal process exit.
    void *storage = getStorage();
    if (!storage) { std::fputs("RemoteStorage016 is unavailable.\n", stderr); close(); return 1; }
    auto exists = method<bool (*)(void *, const char *)>(storage, 13);
    auto read = method<int32_t (*)(void *, const char *, void *, int32_t)>(storage, 1);
    auto size = method<int32_t (*)(void *, const char *)>(storage, 15);
    auto matches = [&]() {
        if (size(storage, name.c_str()) != static_cast<int32_t>(payload.size())) return false;
        std::vector<char> bytes(payload.size());
        return read(storage, name.c_str(), bytes.data(), static_cast<int32_t>(bytes.size())) ==
                   static_cast<int32_t>(bytes.size()) &&
               std::memcmp(bytes.data(), payload.data(), bytes.size()) == 0;
    };
    bool okay = false;
    if (operation == "write") {
        if (exists(storage, name.c_str())) {
            std::fputs("Probe filename already exists; refusing to overwrite it.\n", stderr);
        } else {
            auto write = method<bool (*)(void *, const char *, const void *, int32_t)>(storage, 0);
            okay = write(storage, name.c_str(), payload.data(), static_cast<int32_t>(payload.size())) && matches();
        }
    } else if (!exists(storage, name.c_str()) || !matches()) {
        std::fputs("Probe payload is missing or differs; refusing further changes.\n", stderr);
    } else if (operation == "read") {
        okay = true;
    } else {
        auto remove = method<bool (*)(void *, const char *)>(storage, 6);
        okay = remove(storage, name.c_str()) && !exists(storage, name.c_str());
    }
    close();
    std::printf("operation=%s app=%s file=%s result=%s\n", operation.c_str(), appId.c_str(), name.c_str(), okay ? "ok" : "failed");
    return okay ? 0 : 1;
}
