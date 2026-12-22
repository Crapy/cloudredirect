#include "vtable_hook.h"
#include "linux64_profile.h"
#include "log.h"
#include "hook_lifecycle.h"
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int hook_BYieldingSend(void*, const char*, void*, void*, int*);
int hook_NotificationDirect(void*, const char*, void*, int*);
int hook_SyncSend2(void*, const char*, void*, unsigned, void*, int*);
bool hook_IsCloudEnabledForApp(void*, unsigned);
}

namespace VtableHook {
namespace {
static_assert(sizeof(void*) == 8, "Only the Linux64 Steam client is supported");
constexpr size_t kTransportSlots[] = {5, 7, 8};

std::mutex& PatchMutex() {
    static auto* mutex = new std::mutex;
    return *mutex;
}

void* PageFor(void* address) {
    const auto pageSize = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(address) & ~(pageSize - 1));
}

bool Protect(const SlotPatch& patch, int protection) {
    return mprotect(PageFor(patch.slot), static_cast<size_t>(sysconf(_SC_PAGESIZE)), protection) == 0;
}

// Keep bookkeeping until both the pointer and original page protection are
// restored. A foreign replacement is never overwritten, even during rollback.
bool Undo(SlotPatch& patch, bool processExiting = false) {
    if (!patch.slot) return true;
    if (processExiting && LinuxHookLifecycle::HasUnmappedPage(patch.slot, sizeof(void*))) {
        Log::Info("Vtable target %p was unmapped before process exit; no live slot remains", patch.slot);
        patch = {};
        return true;
    }
    bool pointerOk = true;
    if (patch.ownsPointer) {
        void* current = nullptr;
        if (!Linux64::Read(patch.slot, &current, sizeof(current))) {
            pointerOk = false;
        } else if (current == patch.original) {
            patch.ownsPointer = false;
        } else if (current != patch.replacement) {
            Log::Error("Cannot restore vtable slot %p: another owner changed its value", patch.slot);
            pointerOk = false;
        } else if (!Protect(patch, patch.protection | PROT_WRITE)) {
            pointerOk = false;
        } else {
            patch.restoreProtection = true;
            void* expected = patch.replacement;
            if (__atomic_compare_exchange_n(patch.slot, &expected, patch.original, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                patch.ownsPointer = false;
            } else {
                pointerOk = false;
            }
        }
    }
    if (patch.restoreProtection && Protect(patch, patch.protection)) patch.restoreProtection = false;
    if (!pointerOk || patch.ownsPointer || patch.restoreProtection) {
        Log::Error("Vtable restoration incomplete at %p (pointer=%s protection=%s)",
                   patch.slot, patch.ownsPointer ? "pending" : "restored",
                   patch.restoreProtection ? "pending" : "restored");
        return false;
    }
    patch = {};
    return true;
}

bool Apply(void** slot, void* expected, void* replacement, SlotPatch& patch) {
    if (patch.slot) return false;
    const auto address = reinterpret_cast<uintptr_t>(slot);
    void* current = nullptr;
    if (address % alignof(void*) || !Linux64::Read(slot, &current, sizeof(current)) || current != expected) return false;
    int protection = 0;
    for (const auto& range : Linux64::ReadMappings()) {
        if (range.begin <= address && address <= range.end - sizeof(void*)) {
            protection = range.protection;
            break;
        }
    }
    if (!(protection & PROT_READ)) return false;
    patch = {slot, expected, replacement, protection, false, false};
    if (!Protect(patch, protection | PROT_WRITE)) { patch = {}; return false; }
    patch.restoreProtection = true;
    void* observed = expected;
    patch.ownsPointer = __atomic_compare_exchange_n(slot, &observed, replacement, false,
                                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (Protect(patch, protection)) patch.restoreProtection = false;
    if (!patch.ownsPointer || patch.restoreProtection) {
        // Report installation failure even if this local cleanup succeeds.
        Undo(patch);
        return false;
    }
    return true;
}

bool RemoveTransport(VtableInfo& info, bool processExiting = false) {
    bool complete = true;
    for (auto& patch : info.patches) if (!Undo(patch, processExiting)) complete = false;
    if (complete) info = {};
    return complete;
}

bool SlotEquals(void** table, size_t index, uintptr_t target) {
    void* value = nullptr;
    return table && Linux64::Read(table + index, &value, sizeof(value)) &&
        value == Linux64::Resolve(target);
}
}

bool SwapSlot(void** slot, void* expected, void* replacement) {
    std::lock_guard<std::mutex> lock(PatchMutex());
    SlotPatch patch;
    return Apply(slot, expected, replacement, patch);
}

uintptr_t FindSteamclient(size_t& outSize) {
    outSize = 0;
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[4096], permissions[5];
    unsigned long start, end, offset;
    uintptr_t base = 0;
    while (fgets(line, sizeof(line), maps)) {
        const char* name = strstr(line, "/steamclient.so");
        if (!name || (name[15] != '\n' && name[15] != '\0' && strcmp(name + 15, " (deleted)\n")) ||
            sscanf(line, "%lx-%lx %4s %lx", &start, &end, permissions, &offset) != 4 ||
            offset != 0 || permissions[0] != 'r') continue;
        if (base && base != start) { fclose(maps); return 0; }
        base = start;
    }
    fclose(maps);
    if (!base) return 0;
    Elf64_Ehdr header{};
    if (!Linux64::Read(reinterpret_cast<void*>(base), &header, sizeof(header)) ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) || header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_machine != EM_X86_64 ||
        header.e_type != ET_DYN || !header.e_phnum || header.e_phnum > 256 ||
        header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phoff > 1024 * 1024 ||
        header.e_phoff > UINTPTR_MAX - base - 256 * sizeof(Elf64_Phdr)) return 0;
    bool zeroBased = false;
    // p_memsz includes the anonymous BSS tail: engine globals lie beyond the
    // last file-backed mapping. The profile checks actual mapping permissions.
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr ph{};
        if (!Linux64::Read(reinterpret_cast<void*>(base + header.e_phoff + i * sizeof(ph)), &ph, sizeof(ph))) return 0;
        if (ph.p_type != PT_LOAD) continue;
        if (ph.p_vaddr > 256 * 1024 * 1024 || ph.p_memsz > 256 * 1024 * 1024 ||
            ph.p_memsz > UINTPTR_MAX - ph.p_vaddr || ph.p_vaddr + ph.p_memsz > UINTPTR_MAX - base) return 0;
        if (ph.p_offset == 0 && ph.p_vaddr == 0) zeroBased = true;
        const size_t endRva = ph.p_vaddr + ph.p_memsz;
        if (endRva > outSize) outSize = endRva;
    }
    if (!zeroBased || !outSize) { outSize = 0; return 0; }
    return base;
}

void** FindTransportVtable(uintptr_t base, size_t size) {
    if (!Linux64::ValidateBuild(base, size)) return nullptr;
    const auto* profile = Linux64::Active();
    if (!profile) return nullptr;
    const uintptr_t targets[] = {profile->sendMessage, profile->notificationDirect, profile->syncSend2};
    auto** table = static_cast<void**>(Linux64::Resolve(profile->transportVtable, 11 * sizeof(void*), false));
    for (size_t i = 0; i < 3; ++i)
        if (!SlotEquals(table, kTransportSlots[i], targets[i])) return nullptr;
    return table;
}

void** FindRemoteStorageVtable(uintptr_t base, size_t size) {
    if (!Linux64::ValidateBuild(base, size)) return nullptr;
    const auto* profile = Linux64::Active();
    if (!profile) return nullptr;
    auto** table = static_cast<void**>(Linux64::Resolve(profile->remoteStorageVtable, 32 * sizeof(void*), false));
    return SlotEquals(table, 24, profile->isCloudEnabledForApp) ? table : nullptr;
}

bool InstallHooks(void** table, VtableInfo& info) {
    std::lock_guard<std::mutex> lock(PatchMutex());
    if (!table || info.vtable) return false;
    void* originals[3]{};
    for (size_t i = 0; i < 3; ++i)
        if (!Linux64::Read(table + kTransportSlots[i], &originals[i], sizeof(void*)) || !originals[i]) return false;
    void* replacements[] = {reinterpret_cast<void*>(&hook_BYieldingSend),
                           reinterpret_cast<void*>(&hook_NotificationDirect),
                           reinterpret_cast<void*>(&hook_SyncSend2)};
    for (size_t i = 0; i < 3; ++i) if (originals[i] == replacements[i]) return false;
    info.vtable = table;
    info.origSlot5 = originals[0]; info.origSlot7 = originals[1]; info.origSlot8 = originals[2];
    for (size_t i = 0; i < 3; ++i) {
        if (!Apply(table + kTransportSlots[i], originals[i], replacements[i], info.patches[i])) {
            const bool restored = RemoveTransport(info);
            Log::Error("Transport installation failed; rollback %s", restored ? "complete" : "INCOMPLETE (bookkeeping retained)");
            return false;
        }
    }
    Log::Info("Linux64 transport vtable slots 5/7/8 installed");
    return true;
}

bool RemoveHooks(VtableInfo& info, bool processExiting) {
    std::lock_guard<std::mutex> lock(PatchMutex());
    return RemoveTransport(info, processExiting);
}

bool InstallCloudEnabledHook(void** table, CloudEnabledHookInfo& info) {
    std::lock_guard<std::mutex> lock(PatchMutex());
    const auto* profile = Linux64::Active();
    if (info.vtable || !profile || !SlotEquals(table, 24, profile->isCloudEnabledForApp)) return false;
    void* original = nullptr;
    if (!Linux64::Read(table + 24, &original, sizeof(original))) return false;
    info.vtable = table; info.slotIndex = 24; info.origSlot = original;
    if (!Apply(table + 24, original, reinterpret_cast<void*>(&hook_IsCloudEnabledForApp), info.patch)) {
        const bool restored = Undo(info.patch);
        if (restored) info = {};
        Log::Error("Cloud-enabled hook installation failed; rollback %s", restored ? "complete" : "INCOMPLETE (bookkeeping retained)");
        return false;
    }
    Log::Info("Linux64 cloud-enabled vtable slot 24 installed");
    return true;
}

bool RemoveCloudEnabledHook(CloudEnabledHookInfo& info, bool processExiting) {
    std::lock_guard<std::mutex> lock(PatchMutex());
    if (!Undo(info.patch, processExiting)) return false;
    info = {};
    return true;
}
} // namespace VtableHook
