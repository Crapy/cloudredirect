// Optional manual Linux64 integration probe, never linked into CloudRedirect.
// Resubmits one existing INT or FLOAT stat with exactly its current value.
// Run only after the game closes; select the name/type from its native schema.
// No achievements, resets, AVGRATE updates or arbitrary values are supported.
// StoreStats may deduplicate unchanged data, so success is not proof of a wire
// upload. Verify Steam stats_log.txt and the CloudRedirect observer separately.
// Public ABI references (SDK headers/binaries are not redistributed here):
// https://partner.steamgames.com/doc/api/ISteamUserStats#StoreStats
// https://partner.steamgames.com/doc/api/ISteamUserStats#RequestCurrentStats
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_160/steam_api_flat.h
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_160/isteamuserstats.h
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_160/isteamutils.h
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_160/steam_api_internal.h
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_164/steam_api_flat.h
// https://github.com/ValveSoftware/Proton/blob/proton_11.0/lsteamclient/steamworks_sdk_164/steam_api.h

#include <dlfcn.h>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

struct CallbackMessage {
    int user;
    int callback;
    const uint8_t* bytes;
    int length;
};
static_assert(sizeof(void*) == 8 && offsetof(CallbackMessage, length) == 16);

template<class Fn> Fn symbol(void* library, const char* name) {
    return reinterpret_cast<Fn>(dlsym(library, name));
}

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "Usage: %s /absolute/path/libsteam_api.so APPID int|float EXISTING_STAT_API_NAME\n", argv[0]);
        return 2;
    }
    char* end = nullptr;
    const auto app = std::strtoul(argv[2], &end, 10);
    const std::string type = argv[3], name = argv[4];
    if (argv[1][0] != '/' || !app || app > UINT32_MAX || !end || *end ||
        (type != "int" && type != "float") || name.empty() || name.size() >= 128) return 2;
    setenv("SteamAppId", argv[2], 1);
    setenv("SteamGameId", argv[2], 1);
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    auto init = symbol<int(*)(char*)>(library, "SteamAPI_InitFlat");
    auto shutdown = symbol<void(*)()>(library, "SteamAPI_Shutdown");
    auto userHandle = symbol<int(*)()>(library, "SteamAPI_GetHSteamUser");
    auto findInterface = symbol<void*(*)(int,const char*)>(library, "SteamInternal_FindOrCreateUserInterface");
    auto getApp = symbol<uint32_t(*)(void*)>(library, "SteamAPI_ISteamUtils_GetAppID");
    auto statsInterface = symbol<void*(*)()>(library, "SteamAPI_SteamUserStats_v013");
    const bool legacyStats = !statsInterface;
    if (legacyStats) statsInterface = symbol<void*(*)()>(library, "SteamAPI_SteamUserStats_v012");
    auto requestStats = symbol<bool(*)(void*)>(library, "SteamAPI_ISteamUserStats_RequestCurrentStats");
    auto getInt = symbol<bool(*)(void*,const char*,int32_t*)>(library, "SteamAPI_ISteamUserStats_GetStatInt32");
    auto setInt = symbol<bool(*)(void*,const char*,int32_t)>(library, "SteamAPI_ISteamUserStats_SetStatInt32");
    auto getFloat = symbol<bool(*)(void*,const char*,float*)>(library, "SteamAPI_ISteamUserStats_GetStatFloat");
    auto setFloat = symbol<bool(*)(void*,const char*,float)>(library, "SteamAPI_ISteamUserStats_SetStatFloat");
    auto store = symbol<bool(*)(void*)>(library, "SteamAPI_ISteamUserStats_StoreStats");
    auto getPipe = symbol<int(*)()>(library, "SteamAPI_GetHSteamPipe");
    auto manualInit = symbol<void(*)()>(library, "SteamAPI_ManualDispatch_Init");
    auto runFrame = symbol<void(*)(int)>(library, "SteamAPI_ManualDispatch_RunFrame");
    auto next = symbol<bool(*)(int,CallbackMessage*)>(library, "SteamAPI_ManualDispatch_GetNextCallback");
    auto freeLast = symbol<void(*)(int)>(library, "SteamAPI_ManualDispatch_FreeLastCallback");
    if (!init || !shutdown || !userHandle || !findInterface || !getApp || !statsInterface || !store ||
        !getPipe || !manualInit || !runFrame || !next || !freeLast ||
        (legacyStats && !requestStats) ||
        (type == "int" ? (!getInt || !setInt) : (!getFloat || !setFloat))) {
        std::fputs("Required SDK012/013 flat exports unavailable; no stat access attempted.\n", stderr);
        return 1;
    }
    char error[1024]{};
    if (init(error) != 0) { std::fprintf(stderr, "Steam init failed: %.1023s\n", error); return 1; }
    struct Close { void(*fn)(); ~Close() { fn(); } } close{shutdown};
    // Use the same explicit interface lookup as Valve's C++ accessors and the
    // RemoteStorage probe, avoiding a separately cached flat accessor object.
    void* utils = findInterface(0, "SteamUtils010");
    uint32_t effective = 0, flatEffective = 0;
    if (utils) {
        const auto methods = *reinterpret_cast<void***>(utils);
        if (methods && methods[9])
            effective = reinterpret_cast<uint32_t(*)(void*)>(methods[9])(utils);
        flatEffective = getApp(utils);
    }
    std::printf("requested_app=%lu effective_app=%u flat_effective_app=%u\n", app, effective, flatEffective);
    if (effective != app || flatEffective != app) {
        std::fputs("App context mismatch; refusing stat access.\n", stderr); return 1;
    }
    const int user = userHandle();
    if (!user) { std::fputs("No current Steam user; refusing stat access.\n", stderr); return 1; }
    // Keep the interface version matched to this library's flat-method ABI.
    void* stats = findInterface(user, legacyStats ?
        "STEAMUSERSTATS_INTERFACE_VERSION012" : "STEAMUSERSTATS_INTERFACE_VERSION013");
    const int pipe = getPipe();
    if (!stats || !pipe) return 1;
    std::printf("stats_interface=%s\n", legacyStats ? "012" : "013");
    manualInit();
    auto pump = [&](int callbackId) {
        int result = 0;
        runFrame(pipe);
        CallbackMessage callback{};
        while (next(pipe, &callback)) {
            if (callback.callback == callbackId && callback.bytes && callback.length >= 12) {
                uint64_t game = 0;
                int status = 0;
                std::memcpy(&game, callback.bytes, 8);
                std::memcpy(&status, callback.bytes + 8, 4);
                if (game == app) result = status;
            }
            freeLast(pipe);
        }
        return result;
    };
    pump(0); // Drain callbacks queued before this probe's own requests.
    if (legacyStats) {
        // SDK012 requires the successful UserStatsReceived callback before any
        // GetStat/SetStat access. SDK013 removed this call and loads before launch.
        if (!requestStats(stats)) {
            std::fputs("RequestCurrentStats failed; no stat access attempted.\n", stderr); return 1;
        }
        const auto readyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int received = 0;
        while (!received && std::chrono::steady_clock::now() < readyDeadline) {
            received = pump(1101);
            if (!received) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::printf("UserStatsReceived_result=%d\n", received);
        if (received != 1) {
            std::fputs("Current stats were not received successfully; no stat access attempted.\n", stderr); return 1;
        }
    }
    bool written = false, unchanged = false;
    if (type == "int") {
        int32_t first = 0, second = 0, after = 0;
        if (!getInt(stats, name.c_str(), &first) || !getInt(stats, name.c_str(), &second) || first != second) {
            std::fputs("Stat read failed or value changed; no write attempted.\n", stderr); return 1;
        }
        written = setInt(stats, name.c_str(), first);
        unchanged = getInt(stats, name.c_str(), &after) && first == after;
        std::printf("stat=%s type=int before=%d after=%d same=%d\n", name.c_str(), first, after, unchanged);
    } else {
        float first = 0, second = 0, after = 0;
        if (!getFloat(stats, name.c_str(), &first) || !getFloat(stats, name.c_str(), &second) ||
            !std::isfinite(first) || std::memcmp(&first, &second, sizeof(first))) {
            std::fputs("Stat read failed or value changed; no write attempted.\n", stderr); return 1;
        }
        written = setFloat(stats, name.c_str(), first);
        unchanged = getFloat(stats, name.c_str(), &after) && !std::memcmp(&first, &after, sizeof(first));
        std::printf("stat=%s type=float before=%a after=%a same=%d\n", name.c_str(), first, after, unchanged);
    }
    if (!written || !unchanged) { std::fputs("Unchanged-value submission failed; StoreStats skipped.\n", stderr); return 1; }
    const bool queued = store(stats);
    std::printf("StoreStats=%d\n", queued);
    if (!queued) return 1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    int result = 0;
    while (!result && std::chrono::steady_clock::now() < deadline) {
        result = pump(1102);
        if (!result) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::printf("UserStatsStored_result=%d (0=no callback; unchanged data may be deduplicated)\n", result);
    return result == 1 ? 0 : result == 0 ? 3 : 1;
}
