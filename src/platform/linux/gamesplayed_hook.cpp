#include "gamesplayed_hook.h"
#include "linux64_profile.h"
#include "stats_handlers.h"
#include "metadata_sync.h"
#include "live_playtime.h"
#include "log.h"
#include "hook_lifecycle.h"
#include <frida-gum.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <unistd.h>

namespace GamesPlayedHook {
namespace {
static_assert(sizeof(void*) == 8, "The Linux Steam client requires x86-64");
// CProtoBufMsg layout, identical in every Linux64 profile.
constexpr size_t kMessageType = 0x28;
constexpr size_t kMessageBody = 0x38;
// Remove() runs during Steam's exit, when a thread can stay parked inside the
// hooked Send (a blocked socket) for good. Never wait on it without a limit.
constexpr auto kDrainTimeout = std::chrono::seconds(2);

template <typename Done>
bool WaitUntil(Done done, std::chrono::steady_clock::time_point deadline) {
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        usleep(1000);
    }
    return true;
}
struct Runtime {
    std::atomic<SerializeBodyFn> serializer{nullptr};
    std::atomic<AccountContextFn> accountContext{nullptr};
    std::atomic<bool> stopping{true};
    std::atomic<unsigned> activeCallbacks{0};
    std::mutex installMutex;
    void* target = nullptr;
    bool retainedForExit = false;
    GumInterceptor* interceptor = nullptr;
    GumInvocationListener* listener = nullptr;
};
Runtime& State() {
    // Remove() releases Gum resources; this small state outlives ELF teardown.
    static Runtime* state = new Runtime;
    return *state;
}
thread_local bool g_observing = false;

struct ActiveCallback {
    ActiveCallback() { State().activeCallbacks.fetch_add(1); }
    ~ActiveCallback() { State().activeCallbacks.fetch_sub(1); }
};

void OnSend(GumInvocationContext* context, gpointer) noexcept {
    ActiveCallback active;
    if (State().stopping.load() || g_observing) return;
    const auto serializer = State().serializer.load(std::memory_order_acquire);
    if (!serializer) return;
    struct Guard {
        Guard() { g_observing = true; }
        ~Guard() { g_observing = false; }
    } guard;
    // SysV argument 0 is CCMInterface*, argument 1 is CProtoBufMsg*. Gum
    // preserves registers, stack alignment, the original call and its result.
    auto* message = static_cast<uint8_t*>(gum_invocation_context_get_nth_argument(context, 1));
    uint32_t type = 0;
    if (!message || !Linux64::Read(message + kMessageType, &type, sizeof(type))) return;
    type &= 0x7fffffff;
    const bool games = type == 742 || type == 715 || type == 5410;
    const bool stats = type == 5466;
    if (!games && !stats) return;
    uint32_t account = 0;
    try {
        if (auto contextFn = State().accountContext.load(std::memory_order_acquire)) {
            account = contextFn(gum_invocation_context_get_nth_argument(context, 0));
            if (!account) return;
        }
    } catch (...) { return; }
    if (!(games && MetadataSync::PlaytimeEnabled()) &&
        !(stats && MetadataSync::AchievementsEnabled())) return;
    void* body = nullptr;
    if (!Linux64::Read(message + kMessageBody, &body, sizeof(body)) || !body) return;
    try {
        size_t length = 0;
        const uint8_t* bytes = serializer(body, &length);
        if (!bytes || !length) return;
        if (games) {
            const auto ended = StatsHandlers::ObserveGamesPlayed(bytes, length, account);
            if (!ended.empty()) {
                const auto notice = StatsHandlers::BuildLastPlayedNotificationBody(ended, account);
                LivePlaytime::Queue(notice.Data(), account);
            }
        } else {
            StatsHandlers::ObserveStoreUserStats(bytes, length, account);
        }
        LivePlaytime::DrainOnNetThread();
    } catch (...) {
        // Optional metadata work must never unwind through Steam or block send.
        LOG("[Stats] Outgoing message observation failed (emsg=%u)", type);
    }
}
}

void SetSerializer(SerializeBodyFn fn) { State().serializer.store(fn, std::memory_order_release); }
void SetAccountContext(AccountContextFn fn) { State().accountContext.store(fn, std::memory_order_release); }

bool Install(uintptr_t base, size_t size) {
    std::lock_guard<std::mutex> lock(State().installMutex);
    if (State().retainedForExit) return false;
    if (State().listener) return true;
    if (!State().serializer.load(std::memory_order_acquire) || !Linux64::ValidateBuild(base, size)) return false;
    const auto* profile = Linux64::Active();
    if (!profile) return false;
    void* send = Linux64::Resolve(profile->ccmSend, 0x140);
    // An existing plugin may redirect the entry. Validate an unchanged body
    // anchor and let Gum's checked relocator handle the actual entry code.
    constexpr unsigned char anchor[] = {
        0x01,0x00,0x00,0x8b,0x90,0x90,0x00,0x00,
        0x00,0x85,0xd2,0x75,0x73,0x81,0x48,0x10
    };
    if (!send || !Linux64::Match(profile->ccmSend + 0x20, anchor, sizeof(anchor))) {
        LOG("[Stats] Linux64 CCMInterface::Send binding validation failed");
        return false;
    }
    Linux64::InitInstrumentation();
    State().target = send;
    State().interceptor = gum_interceptor_obtain();
    State().listener = gum_make_call_listener(OnSend, nullptr, nullptr, nullptr);
    GumAttachOptions options{};
    options.instrumentation.scenario = GUM_INTERCEPTOR_SCENARIO_ONLINE;
    options.instrumentation.relocation_policy = GUM_RELOCATION_CHECKED;
    gum_interceptor_begin_transaction(State().interceptor);
    const auto result = gum_interceptor_attach(State().interceptor, send, State().listener, &options);
    if (result == GUM_ATTACH_OK) State().stopping.store(false, std::memory_order_release);
    gum_interceptor_end_transaction(State().interceptor);
    if (result != GUM_ATTACH_OK) {
        LOG("[Stats] Linux64 send observer installation failed (Gum=%d)", result);
        g_object_unref(State().listener);
        g_object_unref(State().interceptor);
        State().listener = nullptr;
        State().interceptor = nullptr;
        return false;
    }
    LOG("[Stats] Linux64 GamesPlayed/StoreUserStats observer installed at %p", send);
    return true;
}

void Remove(bool processExiting) {
    std::lock_guard<std::mutex> lock(State().installMutex);
    State().stopping.store(true);
    if (!State().listener) return;
    const auto deadline = std::chrono::steady_clock::now() + kDrainTimeout;
    if (State().retainedForExit ||
        (processExiting && LinuxHookLifecycle::HasUnmappedPage(State().target, 32))) {
        // Gum aborts if transaction teardown tries to restore an unmapped
        // prologue. At process exit the OS owns cleanup; retain all Gum refs so
        // disposal cannot schedule that same invalid patch indirectly.
        State().retainedForExit = true;
        if (!WaitUntil([] { return State().activeCallbacks.load() == 0; }, deadline))
            LOG("[Stats] %u send observer callback(s) still active after 2 s; continuing shutdown",
                State().activeCallbacks.load());
        LOG("[Stats] Steam send target is unmapped at process exit; stopped Gum state retained");
        return;
    }
    gum_interceptor_begin_transaction(State().interceptor);
    gum_interceptor_detach(State().interceptor, State().listener);
    gum_interceptor_end_transaction(State().interceptor);
    // Called from the shutdown worker, never from an instrumented invocation.
    if (!WaitUntil([] { return gum_interceptor_flush_listener(State().interceptor, State().listener) != FALSE; },
                   deadline)) {
        // A thread is still inside the hooked Send. Releasing the listener now
        // could free it under that thread: keep the Gum state, as at exit.
        State().retainedForExit = true;
        LOG("[Stats] Send observer still in use after 2 s; detached, Gum state retained");
        return;
    }
    g_object_unref(State().listener);
    g_object_unref(State().interceptor);
    State().listener = nullptr;
    State().interceptor = nullptr;
    State().target = nullptr;
}
} // namespace GamesPlayedHook
