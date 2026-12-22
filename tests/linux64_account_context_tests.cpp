// Exercise production Linux identity helpers and watcher using an isolated home;
// no user's Steam configuration or proprietary binary is needed.
#include "cloud_intercept.h"
#include "linux64_profile.h"
#include <array>
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {
std::array<uint8_t, 0x260> user{};
uint64_t vtable = 0;
bool matching = true;
const Linux64::Profile* profile = &Linux64::kProfiles[0];
void SetSteamId(uint64_t id) { std::memcpy(user.data() + 0x242, &id, sizeof(id)); }
constexpr uint64_t Individual = (uint64_t{1} << 56) | (uint64_t{1} << 52) | (uint64_t{1} << 32);
}
namespace Log { void Write(const char*, ...) {} }
namespace Linux64 {
const Profile* Active() { return profile; }
bool Match(uintptr_t rva, const unsigned char* bytes, size_t length) {
    constexpr unsigned char getter[] = {0x48,0x8b,0x87,0x42,0x02,0,0,0xc3};
    return matching && rva == profile->steamIdGetter && length == sizeof(getter) &&
        std::memcmp(bytes, getter, length) == 0;
}
void* Resolve(uintptr_t rva, size_t, bool executable) {
    return rva == profile->userVtable && !executable ? &vtable : nullptr;
}
bool Read(const void* source, void* target, size_t size) {
    const auto address = reinterpret_cast<uintptr_t>(source);
    const auto start = reinterpret_cast<uintptr_t>(user.data());
    if (address < start || address - start > user.size() || size > user.size() - (address - start)) return false;
    std::memcpy(target, source, size);
    return true;
}
}

int main() {
    using namespace CloudIntercept;
    SetAccountId(41);
    assert(GetCurrentAccountId() == 41 && GetAccountId() == 41);
    {
        AccountScope oldRequest(41);
        std::thread change([] {
            SetAccountId(42);
            assert(GetAccountId() == 42); // another thread never inherits a scope
            AccountScope incoming(42);
            assert(GetAccountId() == 42);
        });
        change.join();
        assert(GetCurrentAccountId() == 42 && GetAccountId() == 41);
        {
            AccountScope nested(99);
            assert(GetAccountId() == 99 && GetCurrentAccountId() == 42);
        }
        assert(GetAccountId() == 41); // pending old RPC remains in old namespace
    }
    assert(GetAccountId() == 42);
    void* type = &vtable;
    std::memcpy(user.data(), &type, sizeof(type));
    assert(reinterpret_cast<uintptr_t>(user.data()) > UINT32_MAX);
    SetSteamId(Individual | 1234);
    for (const auto& candidate : Linux64::kProfiles) {
        profile = &candidate;
        assert(GetNativeAccountId(user.data()) == 1234);
    }
    profile = nullptr; // no supported build validated yet
    assert(GetNativeAccountId(user.data()) == 0);
    profile = &Linux64::kProfiles[0];
    SetSteamId(Individual); // not logged in
    assert(GetNativeAccountId(user.data()) == 0);
    SetSteamId((uint64_t{1} << 56) | (uint64_t{2} << 52) | (uint64_t{1} << 32) | 1234);
    assert(GetNativeAccountId(user.data()) == 0);
    SetSteamId((uint64_t{1} << 56) | (uint64_t{1} << 52) | 1234);
    assert(GetNativeAccountId(user.data()) == 0);
    SetSteamId(Individual | 1234);
    matching = false;
    assert(GetNativeAccountId(user.data()) == 0);
    matching = true;
    user[0] ^= 1;
    assert(GetNativeAccountId(user.data()) == 0);
    assert(GetNativeAccountId(nullptr) == 0);
    assert(GetNativeAccountId(reinterpret_cast<void*>(0x10000)) == 0);

    char temporary[] = "/tmp/cloudredirect-account-context-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const std::filesystem::path home(directory);
    const auto config = home / ".config";
    std::filesystem::create_directories(config / "SLSsteam");
    setenv("HOME", directory, 1);
    setenv("XDG_CONFIG_HOME", config.c_str(), 1);
    auto writeConfig = [&](int app) {
        std::ofstream(config / "SLSsteam" / "config.yaml")
            << "DisableCloud: no\nAdditionalApps:\n  - " << app << "\n";
    };
    writeConfig(100);
    InitLinux();
    assert(IsNamespaceApp(100));
    // Retry writes until inotify is installed; this also proves it is running
    // before the bounded shutdown check exercises an idle poll.
    const auto watchDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!IsNamespaceApp(101) && std::chrono::steady_clock::now() < watchDeadline) {
        writeConfig(101);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    assert(IsNamespaceApp(101));
    const auto shutdownStart = std::chrono::steady_clock::now();
    Shutdown();
    Shutdown(); // idempotent; no second join or descriptor close
    assert(std::chrono::steady_clock::now() - shutdownStart < std::chrono::seconds(2));
    writeConfig(102);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    assert(!IsNamespaceApp(102));
    std::filesystem::remove_all(home);
}
