#include "vtable_hook.h"
#include "linux64_profile.h"
#include "runtime_status.h"
#include "cloud_hooks.h"
#include "gamesplayed_hook.h"
#include "live_playtime.h"
#include "cloud_intercept.h"
#include "cloud_storage.h"
#include "http_server.h"
#include "steam_kv_injector.h"
#include "json.h"
#include "log.h"
#include "xdg.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <spawn.h>
#include <string_view>
#include <unistd.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <cstdlib>
#include <vector>

extern char** environ;

#ifndef CR_VERSION_STRING
#define CR_VERSION_STRING "unknown"
#endif
extern "C" __attribute__((visibility("default")))
const char* CR_GetVersion() { return CR_VERSION_STRING; }

static VtableHook::VtableInfo g_transport{};
static VtableHook::CloudEnabledHookInfo g_cloudEnabled{};
static std::atomic<bool> g_started{false}, g_ready{false}, g_stopping{false}, g_client{false};
static pthread_t g_thread{};
static bool g_threadCreated = false;
static std::atomic<bool> g_stopped{false};
static void Shutdown();
// Per-thread context avoids racing Steam's multiple RPC threads. Diagnostic
// handling must never replace Steam's process-wide signal handlers.
static thread_local char g_context[192]{};
extern "C" void CR_SetCrashContext(const char* hook, const char* method, uint32_t appId) {
    snprintf(g_context, sizeof(g_context), "%s method=%s app=%u", hook ? hook : "?", method ? method : "?", appId);
}
extern "C" void CR_ClearCrashContext() { g_context[0] = '\0'; }

static bool ConfigBool(const char* name, bool fallback) {
    std::ifstream file(XdgConfigHome() + "/CloudRedirect/config.json");
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto config = Json::Parse(text);
    const auto& value = config[name];
    return value.type == Json::Type::Bool ? value.boolean() : fallback;
}

static void Notify(const char* message) {
    if (!ConfigBool("notifications_enabled", true)) return;
    // fork() in multithreaded Steam runs every atfork handler and leaves the
    // child holding whatever locks other threads had; posix_spawn goes straight
    // to exec. A short-lived shell backgrounds notify-send and exits at once,
    // so the wait below never depends on the notification daemon. The message
    // is passed as $1, never parsed as shell code. LD_* stays out of the child
    // so neither CloudRedirect nor SLSsteam is injected into it.
    std::vector<char*> env;
    for (char** entry = environ; entry && *entry; ++entry)
        if (!std::string_view(*entry).starts_with("LD_")) env.push_back(*entry);
    env.push_back(nullptr);
    char shell[] = "/bin/sh", flag[] = "-c", name[] = "sh";
    char script[] = "notify-send -t 5000 CloudRedirect \"$1\" >/dev/null 2>&1 &";
    char* argv[] = {shell, flag, script, name, const_cast<char*>(message), nullptr};
    pid_t child = -1;
    if (posix_spawn(&child, shell, nullptr, nullptr, argv, env.data()) != 0) return;
    int status;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
}

static void CleanPreload() {
    // Edit the value in place: setenv/unsetenv can reallocate environ while
    // Steam's other threads call getenv, which takes no lock. The loader skips
    // empty entries in its ':'/' '-separated list, so overwriting our entry
    // with ':' removes it for every child without moving any memory.
    char* env = getenv("LD_PRELOAD");
    if (!env) return;
    constexpr std::string_view kLibrary = "cloud_redirect.so";
    for (char* start = env; *start;) {
        char* end = start + strcspn(start, ": ");
        const char* name = start;
        for (const char* p = start; p < end; ++p) if (*p == '/') name = p + 1;
        if (std::string_view(name, static_cast<size_t>(end - name)) == kLibrary)
            memset(start, ':', static_cast<size_t>(end - start));
        if (!*end) break;
        start = end + 1;
    }
}

static bool Rollback(bool processExiting = false) {
    CloudHooks::SetEnabled(false);
    const bool transport = VtableHook::RemoveHooks(g_transport, processExiting);
    const bool cloud = VtableHook::RemoveCloudEnabledHook(g_cloudEnabled, processExiting);
    GamesPlayedHook::Remove(processExiting);
    LivePlaytime::RemoveUserCapture(processExiting);
    g_ready.store(false, std::memory_order_release);
    return transport && cloud;
}

static void Fail(const char* message) {
    const bool restored = Rollback();
    Log::Error("Linux64 initialization failed: %s", message);
    RuntimeStatus::Write("incompatible", restored ? message :
        "Initialization failed and hook restoration is incomplete; restart Steam. Interception is disabled.");
    Notify(message);
}

static void* Initialize(void*) {
    // Constructors start this worker while glibc still holds its loader lock.
    // Wait for every translation unit's constructors before using C++ state.
    void* loaderBarrier = dlopen(nullptr, RTLD_NOW | RTLD_LOCAL);
    if (!loaderBarrier) return nullptr;
    dlclose(loaderBarrier);
    // Registered after static construction: flush/join before static teardown.
    std::atexit(Shutdown);
    // The new client first runs a bootstrap process also named steam. Outside
    // pressure-vessel (where OnLoad could not tell them apart), retain
    // LD_PRELOAD until the process that actually maps steamclient is identified.
    size_t size = 0;
    uintptr_t base = 0;
    for (int attempt = 0; attempt < 600 && !g_stopping.load(); ++attempt) {
        base = VtableHook::FindSteamclient(size);
        if (base) break;
        usleep(100000);
    }
    if (!base || g_stopping.load()) return nullptr;
    g_client.store(true);
    Log::Init();
    Log::Info("CloudRedirect %s loaded into Linux64 Steam pid=%d", CR_VERSION_STRING, getpid());
    RuntimeStatus::Write("loaded", "Waiting for Steam loader/environment setup.");
    CleanPreload();
    RuntimeStatus::Write("loaded", "Validating Steam bindings.");
    if (access((XdgConfigHome() + "/CloudRedirect/disable").c_str(), F_OK) == 0) {
        RuntimeStatus::Write("loaded", "Disabled by the CloudRedirect kill-switch.");
        return nullptr;
    }
    if (!Linux64::ValidateBuild(base, size)) { Fail("Unsupported Steam client build; hooks were not installed."); return nullptr; }
    // Mapping precedes relocations in Steam's custom loader. Wait for the
    // expected absolute transport pointers before enabling any interception.
    void** transport = nullptr;
    for (int attempt = 0; attempt < 300 && !g_stopping.load(); ++attempt) {
        transport = VtableHook::FindTransportVtable(base, size);
        if (transport) break;
        usleep(100000);
    }
    if (g_stopping.load()) return nullptr;
    void** remoteStorage = VtableHook::FindRemoteStorageVtable(base, size);
    if (!transport || !remoteStorage ||
        !CloudHooks::ResolveProtobufHelpers(reinterpret_cast<void*>(base), size) ||
        !SteamKvInjector::Init()) {
        Fail("Steam bindings failed validation; hooks were not installed."); return nullptr;
    }
    const bool stats = ConfigBool("stats_sync_enabled", true);
    // Cloud-enabled checks can precede all transport calls, especially when
    // statistics are disabled. Load the namespace before enabling those checks.
    CloudIntercept::InitLinux();
    CloudHooks::SetOriginals(transport[5], transport[7], transport[8]);
    CloudHooks::SetOriginalIsCloudEnabled(remoteStorage[24]);
    if (stats && !CloudHooks::InstallGamesPlayedObserver(base, size)) {
        Fail("Statistics/playtime hooks failed validation; initialization rolled back."); return nullptr;
    }
    if (!VtableHook::InstallCloudEnabledHook(remoteStorage, g_cloudEnabled) ||
        !VtableHook::InstallHooks(transport, g_transport)) {
        Fail("Cloud hook installation failed; initialization rolled back."); return nullptr;
    }
    CloudHooks::SetEnabled(true);
    g_ready.store(true, std::memory_order_release);
    RuntimeStatus::Write("ready", stats ? "Cloud saves, statistics and playtime hooks are ready." : "Cloud saves are ready; statistics are disabled in settings.", true, stats, stats);
    Log::Info("Linux64 initialization complete: cloud=ready stats=%s playtime=%s", stats ? "ready" : "disabled", stats ? "ready" : "disabled");
    Notify("Loaded successfully (64-bit)");
    return nullptr;
}

// The Linux64 client runs inside Steam's pressure-vessel container. The
// bootstrap process outside it is also named steam and must keep LD_PRELOAD
// so the client inherits it; only the client carries these markers.
static bool IsContainedSteamClient() {
    const char* container = getenv("container");
    return container && strcmp(container, "pressure-vessel") == 0 &&
        access("/run/pressure-vessel", F_OK) == 0;
}

__attribute__((constructor)) static void OnLoad() {
    char comm[64]{};
    FILE* file = fopen("/proc/self/comm", "r");
    if (!file) return;
    fgets(comm, sizeof(comm), file); fclose(file);
    if (strcmp(comm, "steam\n") != 0) return;
    // In the client, drop our entry now: the process is still single-threaded
    // and Steam starts its web helpers within the first second, long before
    // steamclient is mapped. Without the markers, Initialize cleans up later.
    if (IsContainedSteamClient()) CleanPreload();
    g_started.store(true);
    g_threadCreated = pthread_create(&g_thread, nullptr, Initialize, nullptr) == 0;
}

static void Shutdown() {
    if (!g_started.load() || g_stopped.exchange(true)) return;
    g_stopping.store(true);
    if (g_threadCreated) pthread_join(g_thread, nullptr);
    if (!g_client.load()) return;
    const bool wasReady = g_ready.load();
    const bool restored = Rollback(true);
    if (wasReady) {
        CloudHooks::SetEnabled(false);
        CloudHooks::BeginShutdown();
        RuntimeStatus::Write(restored ? "loaded" : "incompatible", restored ?
            "Steam is shutting down; interception stopped." : "Steam is shutting down; hook restoration was incomplete.");
    }
    CloudIntercept::Shutdown();
    CloudStorage::Shutdown();
    HttpServer::Stop();
    Log::Info("Linux64 shutdown complete.");
}

__attribute__((destructor)) static void OnUnload() { Shutdown(); }
