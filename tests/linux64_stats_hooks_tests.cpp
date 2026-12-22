// Runs the production listeners against synthetic SysV x86-64 functions using
// the real Frida Gum devkit. No Steam binary, account or network is required.
#include "gamesplayed_hook.h"
#include "live_playtime.h"
#include "linux64_profile.h"
#include "cloud_intercept.h"
#include "metadata_sync.h"
#include "stats_handlers.h"
#include <frida-gum.h>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <csignal>
#include <unistd.h>

namespace {
bool supported = true, matching = true, allocateBody = true, throwObserver = false;
std::atomic<uint32_t> account{41};
std::atomic<uint32_t> nativeAccount{41};
uint32_t lastObservedAccount = 0;
int sent = 0, gamesObserved = 0, statsObserved = 0, consumed = 0;
int constructed = 0, destroyed = 0, rawAllocated = 0;
void* lastUser = nullptr;
void* expectedBody = nullptr;
bool queueEndedSession = false;
std::mutex barrierMutex;
std::condition_variable barrier;
bool holdObserver = false, observerEntered = false, releaseObserver = false;
bool removerStarted = false, removerFinished = false;
void* sendEntry = nullptr;
void* writerEntry = nullptr;
void* destroyEntry = nullptr;
std::array<void*, 8> responseVtable{}, rawVtable{};
void* defaultObject = rawVtable.data();
void* defaultPointer = &defaultObject;
std::array<uint8_t, 4> messageBytes{0x08, 0x01, 0x10, 0x02};
struct User { uint64_t marker; } user1{0x1122334455667788}, user2{0xaabbccddeeff0011};

#define NOINLINE __attribute__((noinline, optimize("O0")))
extern "C" NOINLINE bool TestSendImpl(void* cm, void* message) {
    assert(cm == &user1 && message != nullptr);
    ++sent;
    return true;
}
// Exercise a preexisting entry redirect, as may be installed by another plugin.
extern "C" bool TestSendEntry(void*, void*);
asm(".text\n.p2align 4\n.globl TestSendEntry\n.type TestSendEntry,@function\n"
    "TestSendEntry:\n.byte 0xe9\n.long TestSendImpl - . - 4\n"
    ".size TestSendEntry, . - TestSendEntry\n");
extern "C" NOINLINE uint32_t TestWriter(void* user, void**, int count) {
    assert(user == &user1 || user == &user2);
    return 10u + static_cast<uint32_t>(count);
}
extern "C" NOINLINE void TestUserDestructor(void* user) {
    assert(user == &user1 || user == &user2);
    assert(!LivePlaytime::Ready());
}
NOINLINE void TestConstructor(void* wrapper, uint32_t type, uint32_t flags) {
    assert(type == 0 && flags == 0);
    assert(reinterpret_cast<uintptr_t>(wrapper) > UINT32_MAX);
    std::memset(wrapper, 0, 0x50);
    ++constructed;
}
NOINLINE void TestInitialize(void* wrapper) {
    void* vt = nullptr;
    void* descriptor = nullptr;
    std::memcpy(&vt, wrapper, sizeof(vt));
    std::memcpy(&descriptor, static_cast<uint8_t*>(wrapper) + 8, sizeof(descriptor));
    assert(vt == responseVtable.data() && descriptor == &defaultObject);
    if (allocateBody) {
        auto* raw = new std::array<uint8_t, 64>{};
        std::memcpy(static_cast<uint8_t*>(wrapper) + 0x38, &raw, sizeof(raw));
        ++rawAllocated;
    }
}
NOINLINE void TestDestructor(void* wrapper) {
    std::array<uint8_t, 64>* raw = nullptr;
    std::memcpy(&raw, static_cast<uint8_t*>(wrapper) + 0x38, sizeof(raw));
    if (raw) { delete raw; --rawAllocated; }
    ++destroyed;
}
NOINLINE uint32_t TestConsume(void* user, void* raw) {
    assert(raw != nullptr);
    lastUser = user;
    ++consumed;
    // Reentry must not consume a pending body twice or deadlock.
    LivePlaytime::DrainOnNetThread();
    return TestWriter(user, nullptr, 1);
}
int TestParse(void* raw, const void* bytes, int length) {
    assert(raw && length > 0);
    return *static_cast<const uint8_t*>(bytes) != 0xff;
}
const uint8_t* TestSerialize(void* body, size_t* length) {
    assert(body == expectedBody);
    *length = messageBytes.size();
    return messageBytes.data();
}
}

namespace Log {
void Write(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}
}
namespace MetadataSync {
std::atomic<bool> syncPlaytime{true}, syncAchievements{true};
}
namespace CloudIntercept {
uint32_t GetAccountId() { return account.load(); }
uint32_t GetCurrentAccountId() { return account.load(); }
uint32_t GetNativeAccountId(void*) { return nativeAccount.load(); }
}
namespace Linux64 {
bool ValidateBuild(uintptr_t, size_t) { return supported; }
constexpr const Profile& kTestProfile = kProfiles[std::size(kProfiles) - 1];
const Profile* Active() { return &kTestProfile; }
bool Read(const void* source, void* destination, size_t length) {
    if (!source) return false;
    std::memcpy(destination, source, length);
    return true;
}
bool Match(uintptr_t, const unsigned char*, size_t) { return matching; }
void InitInstrumentation() {
    static std::once_flag once;
    std::call_once(once, gum_init_embedded);
}
void* Resolve(uintptr_t rva, size_t, bool) {
    switch (rva) {
    case kTestProfile.ccmSend: return sendEntry;
    case kTestProfile.playtimeWriter: return writerEntry ? writerEntry : reinterpret_cast<void*>(TestWriter);
    case kTestProfile.userDestructor: return destroyEntry ? destroyEntry : reinterpret_cast<void*>(TestUserDestructor);
    case kTestProfile.consumeResponse: return reinterpret_cast<void*>(TestConsume);
    case kTestProfile.messageConstructor: return reinterpret_cast<void*>(TestConstructor);
    case kTestProfile.messageInitializeBody: return reinterpret_cast<void*>(TestInitialize);
    case kTestProfile.messageDestructor: return reinterpret_cast<void*>(TestDestructor);
    case kTestProfile.responseVtable: return responseVtable.data();
    case kTestProfile.responseDefaultGot: return &defaultPointer;
    case kTestProfile.responseDefault: return &defaultObject;
    case kTestProfile.rawResponseVtable: return rawVtable.data();
    default: return nullptr;
    }
}
}
namespace StatsHandlers {
std::vector<uint32_t> ObserveGamesPlayed(const uint8_t* bytes, size_t length, uint32_t expectedAccount) {
    lastObservedAccount = expectedAccount;
    assert(bytes == messageBytes.data() && length == messageBytes.size());
    ++gamesObserved;
    {
        std::unique_lock<std::mutex> lock(barrierMutex);
        if (holdObserver) {
            observerEntered = true;
            barrier.notify_all();
            barrier.wait(lock, [] { return releaseObserver; });
        }
    }
    if (throwObserver) throw std::runtime_error("test observer error");
    return queueEndedSession ? std::vector<uint32_t>{100} : std::vector<uint32_t>{};
}
void ObserveStoreUserStats(const uint8_t* bytes, size_t length, uint32_t expectedAccount) {
    lastObservedAccount = expectedAccount;
    assert(bytes == messageBytes.data() && length == messageBytes.size());
    ++statsObserved;
}
PB::Writer BuildLastPlayedNotificationBody(const std::vector<uint32_t>& apps, uint32_t) {
    assert(apps == std::vector<uint32_t>{100});
    PB::Writer body;
    body.WriteVarint(1, 100);
    return body;
}
}

// A new process per case also exercises normal C++/ELF exit cleanup after Gum
// state is retained. The unsafe controls reproduce Gum's actual SIGABRT, rather
// than merely mocking its patch operation or asserting a diagnostic message.
static int ExitLifecycleChild(const char* mode) {
    alarm(30);
    const rlimit noCore{0, 0};
    assert(setrlimit(RLIMIT_CORE, &noCore) == 0);
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* code = static_cast<uint8_t*>(mmap(nullptr, page, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(code != MAP_FAILED);
    std::memset(code, 0x90, page);
    // Separate real, relocatable functions; enough padding for Gum's prologue.
    const uint8_t function[]{0x55, 0x48, 0x89, 0xe5, 0xb8, 1, 0, 0, 0, 0x5d, 0xc3};
    for (size_t offset : {size_t(0), size_t(256), size_t(512)})
        std::memcpy(code + offset, function, sizeof(function));
    assert(mprotect(code, page, PROT_READ | PROT_EXEC) == 0);
    sendEntry = code;
    writerEntry = code + 256;
    destroyEntry = code + 512;
    const bool live = std::strstr(mode, "live") != nullptr;
    const bool mapped = std::strstr(mode, "mapped") != nullptr;
    const bool safe = std::strstr(mode, "unsafe") == nullptr;
    if (live) {
        assert(LivePlaytime::Resolve(0, 0, TestParse));
        assert(LivePlaytime::InstallUserCapture());
    } else {
        GamesPlayedHook::SetSerializer(TestSerialize);
        assert(GamesPlayedHook::Install(0, 0));
    }
    if (!mapped) assert(munmap(code, page) == 0);
    if (live) {
        LivePlaytime::RemoveUserCapture(safe);
        if (!safe) _exit(86); // Only Gum's detach abort may satisfy the control.
        LivePlaytime::RemoveUserCapture(); // repeated shutdown must remain safe
        assert(!LivePlaytime::Ready());
        assert(LivePlaytime::InstallUserCapture() == mapped);
        if (mapped) LivePlaytime::RemoveUserCapture();
    } else {
        GamesPlayedHook::Remove(safe);
        if (!safe) _exit(86);
        GamesPlayedHook::Remove();
        assert(GamesPlayedHook::Install(0, 0) == mapped);
        if (mapped) GamesPlayedHook::Remove();
    }
    if (mapped) {
        assert(std::memcmp(code, function, sizeof(function)) == 0);
        assert(std::memcmp(code + 256, function, sizeof(function)) == 0);
        assert(std::memcmp(code + 512, function, sizeof(function)) == 0);
        assert(munmap(code, page) == 0);
    }
    return 0; // Deliberately NOT _exit(): allow all normal exit handlers.
}

static void TestExitLifecycle() {
    for (const char* mode : {"--send-unsafe", "--live-unsafe", "--send-safe",
                            "--live-safe", "--send-mapped", "--live-mapped"}) {
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            execl("/proc/self/exe", "linux64_stats_hooks_tests", mode, nullptr);
            _exit(127); // exec failed; not a successful regression-test exit.
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        if (std::strstr(mode, "unsafe"))
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
        else
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

int main(int argc, char** argv) {
    if (argc == 2) return ExitLifecycleChild(argv[1]);
    TestExitLifecycle();
    sendEntry = reinterpret_cast<void*>(TestSendEntry);
    assert(reinterpret_cast<uintptr_t>(&user1) > UINT32_MAX);
    GamesPlayedHook::SetSerializer(TestSerialize);
    supported = false;
    assert(!GamesPlayedHook::Install(0, 0));
    assert(!LivePlaytime::Resolve(0, 0, TestParse));
    assert(!LivePlaytime::InstallUserCapture());
    supported = true;
    matching = false;
    assert(!GamesPlayedHook::Install(0, 0));
    assert(!LivePlaytime::Resolve(0, 0, TestParse));
    matching = true;
    assert(!LivePlaytime::Resolve(0, 0, nullptr));
    assert(LivePlaytime::Resolve(0, 0, TestParse));
    assert(LivePlaytime::InstallUserCapture());
    assert(GamesPlayedHook::Install(0, 0));
    assert(!LivePlaytime::Ready());

    std::array<uint8_t, 0x50> message{};
    uint64_t bodyObject = 0xfeedbeef;
    expectedBody = &bodyObject;
    std::memcpy(message.data() + 0x38, &expectedBody, sizeof(expectedBody));
    auto send = [&](uint32_t type) {
        std::memcpy(message.data() + 0x28, &type, sizeof(type));
        auto before = message;
        const int oldSent = sent;
        assert(reinterpret_cast<bool(*)(void*, void*)>(sendEntry)(&user1, message.data()));
        assert(message == before && sent == oldSent + 1);
    };
    // The first relevant send must initialize and capture its native identity
    // before observing the event; a failed preparation only skips observation.
    GamesPlayedHook::SetAccountContext([](void*) -> uint32_t {
        account = nativeAccount.load();
        return account.load();
    });
    nativeAccount = 0;
    send(5410);
    assert(gamesObserved == 0);
    nativeAccount = 41;
    for (auto type : {742u, 715u, 5410u, 0x80001522u}) send(type);
    assert(gamesObserved == 4 && lastObservedAccount == 41);
    send(5466);
    assert(statsObserved == 1);
    send(99);
    assert(gamesObserved == 4 && statsObserved == 1);
    MetadataSync::syncPlaytime = false;
    MetadataSync::syncAchievements = false;
    send(5410); send(5466);
    assert(gamesObserved == 4 && statsObserved == 1);
    MetadataSync::syncPlaytime = true;
    MetadataSync::syncAchievements = true;
    throwObserver = true;
    send(5410); // An observer failure must not interfere with the original send.
    throwObserver = false;

    queueEndedSession = true;
    send(5410); // Retain the session end even before the first natural writer.
    queueEndedSession = false;
    assert(consumed == 0);
    account = 0;
    TestWriter(&user1, nullptr, 0);
    assert(!LivePlaytime::Ready());
    account = 41; // native capture is usable without another natural writer.
    assert(LivePlaytime::Ready());
    LivePlaytime::DrainOnNetThread();
    assert(consumed == 1 && lastUser == &user1);

    const std::vector<uint8_t> body{0x08, 1};
    LivePlaytime::Queue(body, 42);
    LivePlaytime::DrainOnNetThread();
    assert(consumed == 1); // A stale account's completed RPC cannot be queued.
    LivePlaytime::Queue(body);
    std::thread wrongThread([&] {
        LivePlaytime::DrainOnNetThread();
        LivePlaytime::Apply(body);
    });
    wrongThread.join();
    assert(consumed == 1);
    LivePlaytime::DrainOnNetThread();
    assert(consumed == 2);
    LivePlaytime::Apply({0xff});
    assert(consumed == 2 && constructed == destroyed && rawAllocated == 0);
    allocateBody = false;
    LivePlaytime::Apply(body);
    assert(consumed == 2 && constructed == destroyed && rawAllocated == 0);
    allocateBody = true;

    LivePlaytime::Queue(body);
    account = 42;
    nativeAccount = 42;
    assert(!LivePlaytime::Ready());
    TestWriter(&user2, nullptr, 0);
    LivePlaytime::DrainOnNetThread(); // Discard account 41's queued data.
    assert(consumed == 2);
    LivePlaytime::Queue(body);
    LivePlaytime::DrainOnNetThread();
    assert(consumed == 3 && lastUser == &user2);
    LivePlaytime::Queue(body);
    TestUserDestructor(&user2); // Invalidate before its original body executes.
    assert(!LivePlaytime::Ready());
    TestWriter(&user1, nullptr, 0);
    LivePlaytime::DrainOnNetThread();
    assert(consumed == 3); // No pending data survives CUser destruction.
    LivePlaytime::InvalidateUser();
    assert(!LivePlaytime::Ready());

    GamesPlayedHook::Remove();
    LivePlaytime::RemoveUserCapture();
    const auto oldGames = gamesObserved;
    send(5410);
    TestWriter(&user1, nullptr, 0);
    assert(gamesObserved == oldGames && !LivePlaytime::Ready());
    // Reinstallation must reset the stop flag and restore ordinary behavior.
    assert(LivePlaytime::InstallUserCapture());
    assert(GamesPlayedHook::Install(0, 0));
    TestWriter(&user1, nullptr, 0);
    send(5410);
    assert(LivePlaytime::Ready() && gamesObserved == oldGames + 1);
    // Detach must wait until callbacks stop using listener state.
    holdObserver = true;
    std::thread sender([&] { send(5410); });
    {
        std::unique_lock<std::mutex> lock(barrierMutex);
        assert(barrier.wait_for(lock, std::chrono::seconds(3), [] { return observerEntered; }));
    }
    std::thread remover([] {
        {
            std::lock_guard<std::mutex> lock(barrierMutex);
            removerStarted = true;
            barrier.notify_all();
        }
        GamesPlayedHook::Remove();
        std::lock_guard<std::mutex> lock(barrierMutex);
        removerFinished = true;
        barrier.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(barrierMutex);
        assert(barrier.wait_for(lock, std::chrono::seconds(3), [] { return removerStarted; }));
        assert(!barrier.wait_for(lock, std::chrono::milliseconds(30), [] { return removerFinished; }));
        releaseObserver = true;
        barrier.notify_all();
    }
    sender.join();
    remover.join();
    holdObserver = false;

    // The absolute RIP-indirect redirect also preserves a full 64-bit target.
    const auto pageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* redirect = static_cast<uint8_t*>(mmap(nullptr, pageSize,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(redirect != MAP_FAILED);
    const std::array<uint8_t, 6> jump{0xff, 0x25, 0, 0, 0, 0};
    std::memcpy(redirect, jump.data(), jump.size());
    void* destination = reinterpret_cast<void*>(TestSendImpl);
    std::memcpy(redirect + 6, &destination, sizeof(destination));
    assert(mprotect(redirect, pageSize, PROT_READ | PROT_EXEC) == 0);
    sendEntry = redirect;
    assert(GamesPlayedHook::Install(0, 0));
    const auto previous = gamesObserved;
    send(5410);
    assert(gamesObserved == previous + 1);
    GamesPlayedHook::Remove();
    assert(munmap(redirect, pageSize) == 0);
    LivePlaytime::RemoveUserCapture();
    assert(constructed == destroyed && rawAllocated == 0);
    std::puts("linux64_stats_hooks_tests: all checks passed");
}
