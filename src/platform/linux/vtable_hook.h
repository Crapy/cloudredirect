#pragma once

#include <cstdint>
#include <cstddef>

namespace VtableHook
{
    // Compare/exchange one aligned pointer and restore page permissions. False
    // means the change or its cleanup failed; transactional callers use the
    // tracked patches below so incomplete cleanup can be retried.
    bool SwapSlot(void** slot, void* expected, void* replacement);
    struct SlotPatch {
        void** slot = nullptr;
        void* original = nullptr;
        void* replacement = nullptr;
        int protection = 0;
        bool ownsPointer = false;
        bool restoreProtection = false;
    };
    // Resolved vtable state
    struct VtableInfo
    {
        void** vtable = nullptr;    // First function pointer after the RTTI header
        void*  origSlot5 = nullptr; // BYieldingSendMessageAndGetReply
        void*  origSlot7 = nullptr; // NotificationDirect
        void*  origSlot8 = nullptr; // SyncSend2
        SlotPatch patches[3];
    };

    struct CloudEnabledHookInfo
    {
        void** vtable = nullptr;
        void*  origSlot = nullptr;
        size_t slotIndex = 0;
        SlotPatch patch;
    };

    // Find steamclient.so in memory via /proc/self/maps.
    // Returns base address, sets size. Returns 0 on failure.
    uintptr_t FindSteamclient(size_t& outSize);

    // Resolve the verified CClientUnifiedServiceTransport vtable profile.
    // steamBase/steamSize from FindSteamclient().
    // Returns pointer to function pointer array (slot 0), or nullptr.
    void** FindTransportVtable(uintptr_t steamBase, size_t steamSize);

    // Resolve the verified CUserRemoteStorage vtable profile.
    void** FindRemoteStorageVtable(uintptr_t steamBase, size_t steamSize);

    // Swap vtable slots 5, 7, 8 with our hooks. Saves originals into `info`.
    bool InstallHooks(void** vtable, VtableInfo& info);

    // Hook slot 24 (IsCloudEnabledForApp) on CUserRemoteStorage.
    bool InstallCloudEnabledHook(void** vtable, CloudEnabledHookInfo& info);

    // Clear bookkeeping only after every pointer and page protection is restored.
    // On false, retain info and keep the containing module loaded for safe retry.
    // At process exit, a proven-unmapped slot has no remaining hook to restore.
    bool RemoveHooks(VtableInfo& info, bool processExiting = false);
    bool RemoveCloudEnabledHook(CloudEnabledHookInfo& info, bool processExiting = false);
}
