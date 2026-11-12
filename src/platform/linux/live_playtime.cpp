#include "live_playtime.h"
#include "linux64_profile.h"
#include "cloud_intercept.h"
#include "metadata_sync.h"
#include "log.h"
#include "hook_lifecycle.h"
#include <frida-gum.h>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace LivePlaytime {
namespace {
static_assert(sizeof(void*) == 8, "The Linux Steam client requires x86-64");
// From Player.ClientGetLastPlayedTimes#1 and CUser RTTI in the exact build
// guarded by Linux64::ValidateBuild. All addresses are ELF virtual addresses.
constexpr uintptr_t kWriter = 0x19009f0, kConsumeResponse = 0x1900cd0;
constexpr uintptr_t kUserDestructor = 0x18f4280, kConstructor = 0x269a580;
constexpr uintptr_t kInitializeBody = 0x269baa0, kDestructor = 0x2698fd0;
constexpr uintptr_t kResponseVtable = 0x31b4708, kResponseDefaultGot = 0x32d01d8;
constexpr uintptr_t kResponseDefault = 0x32ec2c0, kRawResponseVtable = 0x31ffa18;
constexpr size_t kWrapperSize = 0x50, kBodyOffset = 0x38;
using ConstructorFn = void(*)(void*, uint32_t, uint32_t);
using InitializeBodyFn = void(*)(void*);
using DestructorFn = void(*)(void*);
using ConsumeResponseFn = uint32_t(*)(void*, void*);
struct Pending { uint32_t account; std::vector<uint8_t> body; };
struct Runtime {
    ConstructorFn constructor = nullptr;
    InitializeBodyFn initializeBody = nullptr;
    DestructorFn destructor = nullptr;
    ConsumeResponseFn consume = nullptr;
    ParseFromArrayFn parse = nullptr;
    void* responseVtable = nullptr;
    void* responseDefault = nullptr;
    void* writer = nullptr;
    void* userDestructor = nullptr;
    std::atomic<bool> stopping{true};
    std::atomic<unsigned> activeCallbacks{0};
    bool retainedForExit = false;
    std::mutex installMutex;
    // Also serializes application with CUser destruction. Steam can reenter
    // hooks during consumption; the TLS guard prevents a second application.
    std::recursive_mutex stateMutex;
    void* user = nullptr;
    uint32_t account = 0;
    std::thread::id userThread;
    bool resolved = false, installed = false;
    GumInterceptor* interceptor = nullptr;
    GumInvocationListener* captureListener = nullptr;
    GumInvocationListener* destroyListener = nullptr;
    std::deque<Pending> queue;
};
Runtime& State() {
    // A preload's worker can precede other TU constructors. Keep state lazy and
    // process-lived so ELF/C++ destructor ordering cannot invalidate callbacks.
    // RemoveUserCapture releases Gum resources while their targets remain mapped;
    // at process exit an already-unloaded target requires retaining those refs.
    static Runtime* state = new Runtime;
    return *state;
}
thread_local bool g_applying = false;
struct ActiveCallback {
    ActiveCallback() { State().activeCallbacks.fetch_add(1); }
    ~ActiveCallback() { State().activeCallbacks.fetch_sub(1); }
};

bool ReadyLocked() {
    const uint32_t account = CloudIntercept::GetCurrentAccountId();
    return !State().stopping.load(std::memory_order_acquire) && State().resolved &&
        State().installed && State().user && account && State().account == account;
}

void CaptureUser(GumInvocationContext* context, gpointer) noexcept {
    ActiveCallback active;
    if (State().stopping.load() || g_applying) return;
    void* user = gum_invocation_context_get_nth_argument(context, 0);
    if (!user) return;
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    const auto account = CloudIntercept::GetNativeAccountId(user);
    if (!account) return;
    if (State().user != user || State().account != account)
        LOG("[Stats] Captured Linux64 CUser=%p for account %u", user, account);
    State().user = user;
    State().account = account;
    State().userThread = std::this_thread::get_id();
}

void DestroyUser(GumInvocationContext* context, gpointer) noexcept {
    ActiveCallback active;
    if (State().stopping.load()) return;
    void* user = gum_invocation_context_get_nth_argument(context, 0);
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    if (user == State().user) {
        State().user = nullptr;
        State().account = 0;
        State().userThread = {};
        State().queue.clear();
    }
}

struct Response {
    alignas(16) std::array<uint8_t, kWrapperSize> storage{};
    Response() {
        State().constructor(storage.data(), 0, 0);
        std::memcpy(storage.data(), &State().responseVtable, sizeof(void*));
        std::memcpy(storage.data() + sizeof(void*), &State().responseDefault, sizeof(void*));
    }
    ~Response() { State().destructor(storage.data()); }
    Response(const Response&) = delete;
    Response& operator=(const Response&) = delete;
};

bool ApplyLocked(const std::vector<uint8_t>& body) {
    if (body.empty() || body.size() > INT_MAX || !ReadyLocked() || g_applying ||
        !MetadataSync::PlaytimeEnabled() || State().userThread != std::this_thread::get_id()) return false;
    struct Guard {
        Guard() { g_applying = true; }
        ~Guard() { g_applying = false; }
    } guard;
    Response response;
    State().initializeBody(response.storage.data());
    void* raw = nullptr;
    std::memcpy(&raw, response.storage.data() + kBodyOffset, sizeof(raw));
    if (!raw || !State().parse(raw, body.data(), static_cast<int>(body.size()))) {
        LOG("[Stats] Live playtime response parse failed (%zu bytes)", body.size());
        return false;
    }
    // The verified thunk understands Steam's repeated-field layout and calls
    // its natural writer. Avoid traversing private protobuf arrays ourselves.
    State().consume(State().user, raw);
    LOG("[Stats] Applied live playtime response on Steam's captured writer thread");
    return true;
}
}

bool Resolve(uintptr_t base, size_t size, ParseFromArrayFn parse) {
    std::lock_guard<std::mutex> installLock(State().installMutex);
    std::lock_guard<std::recursive_mutex> stateLock(State().stateMutex);
    if (State().retainedForExit) return false;
    if (State().installed) return State().resolved;
    State().resolved = false;
    if (!parse || !Linux64::ValidateBuild(base, size)) return false;
    auto resolve = [](uintptr_t rva) { return Linux64::Resolve(rva, 32); };
    State().writer = resolve(kWriter);
    State().userDestructor = resolve(kUserDestructor);
    State().consume = reinterpret_cast<ConsumeResponseFn>(resolve(kConsumeResponse));
    State().constructor = reinterpret_cast<ConstructorFn>(resolve(kConstructor));
    State().initializeBody = reinterpret_cast<InitializeBodyFn>(resolve(kInitializeBody));
    State().destructor = reinterpret_cast<DestructorFn>(resolve(kDestructor));
    State().responseVtable = Linux64::Resolve(kResponseVtable, 8 * 8, false);
    void* got = Linux64::Resolve(kResponseDefaultGot, sizeof(void*), false);
    void* rawVtable = nullptr;
    if (!State().writer || !State().userDestructor || !State().consume || !State().constructor ||
        !State().initializeBody || !State().destructor || !State().responseVtable || !got ||
        !Linux64::Read(got, &State().responseDefault, sizeof(void*)) ||
        State().responseDefault != Linux64::Resolve(kResponseDefault, sizeof(void*), false) ||
        !Linux64::Read(State().responseDefault, &rawVtable, sizeof(void*)) ||
        rawVtable != Linux64::Resolve(kRawResponseVtable, 8 * 7, false)) {
        LOG("[Stats] Linux64 live playtime type/function binding validation failed");
        return false;
    }
    constexpr unsigned char consume[] = {
        0x8b,0x56,0x18,0x48,0x8b,0x76,0x20,0x48,0x8d,0x46,0x08,
        0x48,0x85,0xf6,0x48,0x0f,0x45,0xf0,0xe9,0x09,0xfd,0xff,0xff
    };
    // Check outside the entry bytes an existing plugin may have redirected.
    constexpr unsigned char writerAnchor[] = {
        0x0f,0x8e,0x8a,0x02,0x00,0x00,0x48,0x63,
        0xd2,0x49,0x89,0xfe,0x48,0x89,0xf3,0x48
    };
    constexpr unsigned char destroyAnchor[] = {
        0x48,0x8d,0x50,0x70,0x48,0x83,0xc0,0x10,
        0x66,0x48,0x0f,0x6e,0xc8,0x66,0x48,0x0f
    };
    if (!Linux64::Match(kConsumeResponse, consume, sizeof(consume)) ||
        !Linux64::Match(kWriter + 0x20, writerAnchor, sizeof(writerAnchor)) ||
        !Linux64::Match(kUserDestructor + 0x20, destroyAnchor, sizeof(destroyAnchor))) {
        LOG("[Stats] Linux64 live playtime instruction validation failed");
        return false;
    }
    State().parse = parse;
    State().resolved = true;
    return true;
}

bool InstallUserCapture() {
    std::lock_guard<std::mutex> installLock(State().installMutex);
    if (State().retainedForExit) return false;
    if (State().captureListener) return true;
    {
        std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
        if (!State().resolved) return false;
    }
    Linux64::InitInstrumentation();
    State().interceptor = gum_interceptor_obtain();
    State().captureListener = gum_make_call_listener(CaptureUser, nullptr, nullptr, nullptr);
    State().destroyListener = gum_make_call_listener(DestroyUser, nullptr, nullptr, nullptr);
    GumAttachOptions options{};
    options.instrumentation.scenario = GUM_INTERCEPTOR_SCENARIO_ONLINE;
    options.instrumentation.relocation_policy = GUM_RELOCATION_CHECKED;
    gum_interceptor_begin_transaction(State().interceptor);
    const auto capture = gum_interceptor_attach(State().interceptor, State().writer, State().captureListener, &options);
    const auto destroy = gum_interceptor_attach(State().interceptor, State().userDestructor, State().destroyListener, &options);
    if (capture != GUM_ATTACH_OK || destroy != GUM_ATTACH_OK) {
        if (capture == GUM_ATTACH_OK) gum_interceptor_detach(State().interceptor, State().captureListener);
        if (destroy == GUM_ATTACH_OK) gum_interceptor_detach(State().interceptor, State().destroyListener);
        gum_interceptor_end_transaction(State().interceptor);
        LOG("[Stats] Linux64 CUser observer installation failed (capture=%d destroy=%d)", capture, destroy);
        g_object_unref(State().captureListener);
        g_object_unref(State().destroyListener);
        g_object_unref(State().interceptor);
        State().captureListener = State().destroyListener = nullptr;
        State().interceptor = nullptr;
        return false;
    }
    {
        std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
        State().installed = true;
        State().stopping.store(false, std::memory_order_release);
    }
    gum_interceptor_end_transaction(State().interceptor);
    LOG("[Stats] Linux64 CUser lifetime and live playtime observers installed");
    return true;
}

void InvalidateUser(uint32_t preserveAccount) {
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    if (!preserveAccount || State().account != preserveAccount) {
        State().user = nullptr;
        State().account = 0;
        State().userThread = {};
    }
    State().queue.clear();
}

void RemoveUserCapture(bool processExiting) {
    std::lock_guard<std::mutex> installLock(State().installMutex);
    State().stopping.store(true);
    const bool retain = State().retainedForExit || (processExiting && State().captureListener &&
        (LinuxHookLifecycle::HasUnmappedPage(State().writer, 32) ||
         LinuxHookLifecycle::HasUnmappedPage(State().userDestructor, 32)));
    if (retain) {
        // No detach/unref: Gum's transaction aborts when its original target
        // was unloaded first. This branch is exclusive to process teardown.
        State().retainedForExit = true;
        while (State().activeCallbacks.load() != 0) usleep(1000);
        LOG("[Stats] Steam CUser target is unmapped at process exit; stopped Gum state retained");
    } else if (State().captureListener) {
        gum_interceptor_begin_transaction(State().interceptor);
        gum_interceptor_detach(State().interceptor, State().captureListener);
        gum_interceptor_detach(State().interceptor, State().destroyListener);
        gum_interceptor_end_transaction(State().interceptor);
        while (!gum_interceptor_flush_listener(State().interceptor, State().captureListener) ||
               !gum_interceptor_flush_listener(State().interceptor, State().destroyListener)) usleep(1000);
        g_object_unref(State().captureListener);
        g_object_unref(State().destroyListener);
        g_object_unref(State().interceptor);
        State().captureListener = State().destroyListener = nullptr;
        State().interceptor = nullptr;
    }
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    State().installed = false;
    InvalidateUser();
}

bool Ready() {
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    return ReadyLocked();
}
void Apply(const std::vector<uint8_t>& body) {
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    try {
        ApplyLocked(body);
    } catch (...) {
        LOG("[Stats] Live playtime application failed");
    }
}
void Queue(const std::vector<uint8_t>& body, uint32_t expectedAccount) {
    if (body.empty() || body.size() > INT_MAX ||
        State().stopping.load(std::memory_order_acquire) || !MetadataSync::PlaytimeEnabled()) return;
    const auto account = CloudIntercept::GetCurrentAccountId();
    if (!account || (expectedAccount && expectedAccount != account)) return;
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    if (State().stopping.load(std::memory_order_acquire)) return;
    State().queue.push_back({account, body});
}
void DrainOnNetThread() {
    std::lock_guard<std::recursive_mutex> lock(State().stateMutex);
    if (!ReadyLocked() || g_applying || State().userThread != std::this_thread::get_id()) return;
    while (!State().queue.empty()) {
        auto pending = std::move(State().queue.front());
        State().queue.pop_front();
        if (pending.account == State().account) {
            try {
                ApplyLocked(pending.body);
            } catch (...) {
                LOG("[Stats] Queued live playtime application failed");
            }
        }
    }
}
} // namespace LivePlaytime
