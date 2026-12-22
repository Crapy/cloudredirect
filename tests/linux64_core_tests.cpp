#include "linux64_profile.h"
#include "vtable_hook.h"
#include "hook_lifecycle.h"
#include "log.h"
#include <cassert>
#include <climits>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

// These tests exercise memory protection and real process reads without Steam.
void Log::Info(const char*, ...) {}
void Log::Warn(const char*, ...) {}
void Log::Error(const char*, ...) {}
void Log::Debug(const char*, ...) {}
extern "C" int hook_BYieldingSend(void*, const char*, void*, void*, int*) { return 0; }
extern "C" int hook_NotificationDirect(void*, const char*, void*, int*) { return 0; }
extern "C" int hook_SyncSend2(void*, const char*, void*, unsigned, void*, int*) { return 0; }
extern "C" bool hook_IsCloudEnabledForApp(void*, unsigned) { return false; }

namespace {
// Deterministic syscall failure injection, confined to this test executable.
void* denyWritePage = nullptr;
void* denyRollbackPage = nullptr;
void* denyRestorePage = nullptr;
int rollbackPageWrites = 0;
bool denyMincore = false;
}
extern "C" int mincore(void* address, size_t length, unsigned char* resident) noexcept {
    if (denyMincore) { errno = EACCES; return -1; }
    return static_cast<int>(syscall(SYS_mincore, address, length, resident));
}
extern "C" int mprotect(void* address, size_t length, int protection) noexcept {
    if (((protection & PROT_WRITE) && address == denyWritePage) ||
        ((protection & PROT_WRITE) && address == denyRollbackPage && ++rollbackPageWrites > 1) ||
        (protection == PROT_READ && address == denyRestorePage)) {
        errno = EACCES;
        return -1;
    }
    return static_cast<int>(syscall(SYS_mprotect, address, length, protection));
}

static void TestTransactions(size_t page) {
    auto* memory = static_cast<unsigned char*>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(memory != MAP_FAILED);
    // Slot 5 is on page 0; slots 7 and 8 are on page 1.
    auto** table = reinterpret_cast<void**>(memory + page - 7 * sizeof(void*));
    void* original5 = reinterpret_cast<void*>(uintptr_t(0x123456789abcdef0ULL));
    void* original7 = reinterpret_cast<void*>(uintptr_t(0x23456789abcdef01ULL));
    void* original8 = reinterpret_cast<void*>(uintptr_t(0x3456789abcdef012ULL));
    table[5] = original5; table[7] = original7; table[8] = original8;
    assert(mprotect(memory, page * 2, PROT_READ) == 0);
    VtableHook::VtableInfo info;

    // A later slot failure must undo the earlier successful swap.
    denyWritePage = memory + page;
    assert(!VtableHook::InstallHooks(table, info));
    assert(!info.vtable && table[5] == original5 && table[7] == original7);
    assert(!Linux64::Contains(Linux64::ReadMappings(), reinterpret_cast<uintptr_t>(memory), page, PROT_WRITE));

    // Force rollback itself to fail. The still-installed hook and its original
    // pointer must remain tracked, so removal can be retried after recovery.
    denyRollbackPage = memory;
    rollbackPageWrites = 0;
    assert(!VtableHook::InstallHooks(table, info));
    assert(info.vtable == table && info.patches[0].ownsPointer);
    assert(table[5] == reinterpret_cast<void*>(&hook_BYieldingSend));
    assert(!VtableHook::RemoveHooks(info));
    assert(info.vtable == table && table[5] == reinterpret_cast<void*>(&hook_BYieldingSend));
    denyWritePage = denyRollbackPage = nullptr;
    assert(VtableHook::RemoveHooks(info));
    assert(!info.vtable && table[5] == original5 && table[7] == original7 && table[8] == original8);

    // Restoring only the pointer is insufficient when the read-only page cannot
    // be restored. Preserve that pending work and report incomplete rollback.
    denyRestorePage = memory;
    assert(!VtableHook::InstallHooks(table, info));
    assert(info.vtable == table && !info.patches[0].ownsPointer && info.patches[0].restoreProtection);
    assert(table[5] == original5);
    assert(Linux64::Contains(Linux64::ReadMappings(), reinterpret_cast<uintptr_t>(memory), page, PROT_WRITE));
    assert(!VtableHook::RemoveHooks(info));
    denyRestorePage = nullptr;
    assert(VtableHook::RemoveHooks(info));
    assert(!info.vtable);
    assert(!Linux64::Contains(Linux64::ReadMappings(), reinterpret_cast<uintptr_t>(memory), page, PROT_WRITE));

    // A subsequent owner must not be overwritten during removal. Restore the
    // other slots, retain the conflict, and allow a later successful retry.
    assert(VtableHook::InstallHooks(table, info));
    void* foreign = reinterpret_cast<void*>(uintptr_t(0x456789abcdef0123ULL));
    assert(VtableHook::SwapSlot(table + 7, reinterpret_cast<void*>(&hook_NotificationDirect), foreign));
    assert(!VtableHook::RemoveHooks(info));
    assert(table[5] == original5 && table[7] == foreign && table[8] == original8 && info.vtable == table);
    assert(VtableHook::SwapSlot(table + 7, foreign, original7));
    assert(VtableHook::RemoveHooks(info));
    assert(!info.vtable);
    assert(munmap(memory, page * 2) == 0);
}

static void TestModuleDiscovery(size_t page) {
    char directory[] = "/tmp/cloudredirect-elf-test-XXXXXX";
    assert(mkdtemp(directory));
    const std::string path = std::string(directory) + "/steamclient.so";
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && ftruncate(fd, page) == 0);
    Elf64_Ehdr header{};
    memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS64;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_type = ET_DYN; header.e_machine = EM_X86_64;
    header.e_phoff = sizeof(header); header.e_phnum = 1;
    header.e_phentsize = sizeof(Elf64_Phdr);
    Elf64_Phdr segment{};
    segment.p_type = PT_LOAD; segment.p_filesz = page;
    segment.p_memsz = 3 * page; // BSS extends beyond the file-backed mapping.
    assert(pwrite(fd, &header, sizeof(header), 0) == sizeof(header));
    assert(pwrite(fd, &segment, sizeof(segment), sizeof(header)) == sizeof(segment));
    void* first = mmap(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 0);
    assert(first != MAP_FAILED);
    size_t size = 0;
    assert(VtableHook::FindSteamclient(size) == reinterpret_cast<uintptr_t>(first));
    assert(size == 3 * page);
    void* duplicate = mmap(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 0);
    assert(duplicate != MAP_FAILED);
    assert(VtableHook::FindSteamclient(size) == 0 && size == 0);
    assert(munmap(duplicate, page) == 0);
    header.e_ident[EI_CLASS] = ELFCLASS32;
    assert(pwrite(fd, &header, sizeof(header), 0) == sizeof(header));
    assert(VtableHook::FindSteamclient(size) == 0);
    assert(munmap(first, page) == 0);
    close(fd);
    assert(unlink(path.c_str()) == 0 && rmdir(directory) == 0);
}

static void TestUnmappedExit(size_t page) {
    auto* memory = static_cast<unsigned char*>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(memory != MAP_FAILED);
    auto** table = reinterpret_cast<void**>(memory);
    for (size_t i : {size_t(5), size_t(7), size_t(8)})
        table[i] = reinterpret_cast<void*>(uintptr_t(0x1234567812345600ULL + i));
    VtableHook::VtableInfo info;
    assert(VtableHook::InstallHooks(table, info));
    assert(mprotect(memory, page, PROT_NONE) == 0);
    assert(!LinuxHookLifecycle::HasUnmappedPage(memory, 32));
    assert(!VtableHook::RemoveHooks(info, true) && info.vtable == table);
    assert(mprotect(memory, page, PROT_READ) == 0);
    assert(munmap(memory + page, page) == 0);
    assert(!LinuxHookLifecycle::HasUnmappedPage(memory + page - 16, 8));
    assert(LinuxHookLifecycle::HasUnmappedPage(memory + page - 16, 32));
    assert(munmap(memory, page) == 0);
    assert(!VtableHook::RemoveHooks(info) && info.vtable == table);
    denyMincore = true; // An unknown mapping state is not evidence of unloading.
    assert(!VtableHook::RemoveHooks(info, true) && info.vtable == table);
    denyMincore = false;
    assert(VtableHook::RemoveHooks(info, true) && !info.vtable);
}

int main() {
    static_assert(sizeof(void*) == 8);
    const size_t page = sysconf(_SC_PAGESIZE);
    TestTransactions(page);
    TestUnmappedExit(page);
    TestModuleDiscovery(page);
    auto memory = static_cast<unsigned char*>(mmap(nullptr, page * 3, PROT_READ | PROT_WRITE,
                                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(memory != MAP_FAILED);
    const uintptr_t base = reinterpret_cast<uintptr_t>(memory);
    assert(base > UINT32_MAX);
    memory[0] = 42;
    unsigned char value = 0;
    assert(Linux64::Read(memory, &value, 1) && value == 42);
    assert(!Linux64::Read(reinterpret_cast<void*>(1), &value, 1));
    assert(!Linux64::Read(reinterpret_cast<void*>(UINTPTR_MAX - 1), &value, 8));
    assert(mprotect(memory + page, page, PROT_NONE) == 0);
    unsigned char pair[2];
    assert(!Linux64::Read(memory + page - 1, pair, 2));
    const auto ranges = Linux64::ReadMappings();
    assert(Linux64::Contains(ranges, base, page, PROT_READ));
    assert(!Linux64::Contains(ranges, base, page + 1, PROT_READ));
    assert(!Linux64::Contains(ranges, UINTPTR_MAX - 1, 8, PROT_READ));

    auto slot = reinterpret_cast<void**>(memory + 128);
    void* first = reinterpret_cast<void*>(uintptr_t(0x123456789abcdef0ULL));
    void* next = reinterpret_cast<void*>(uintptr_t(0x23456789abcdef01ULL));
    *slot = first;
    assert(mprotect(memory, page, PROT_READ) == 0);
    assert(VtableHook::SwapSlot(slot, first, next));
    assert(*slot == next);
    assert(!Linux64::Contains(Linux64::ReadMappings(), reinterpret_cast<uintptr_t>(slot), sizeof(*slot), PROT_WRITE));
    assert(!VtableHook::SwapSlot(slot, first, nullptr)); // another owner must not be overwritten
    assert(*slot == next);
    assert(VtableHook::SwapSlot(slot, next, first));
    assert(*slot == first);
    assert(!VtableHook::SwapSlot(reinterpret_cast<void**>(memory + page), first, next));

    assert(mprotect(memory, page, PROT_READ | PROT_WRITE) == 0);
    memset(memory, 0, page);
    auto header = reinterpret_cast<Elf64_Ehdr*>(memory);
    memcpy(header->e_ident, ELFMAG, SELFMAG);
    header->e_ident[EI_CLASS] = ELFCLASS64;
    header->e_ident[EI_DATA] = ELFDATA2LSB;
    header->e_machine = EM_X86_64;
    header->e_phoff = sizeof(*header);
    header->e_phnum = 1;
    header->e_phentsize = sizeof(Elf64_Phdr);
    auto ph = reinterpret_cast<Elf64_Phdr*>(memory + header->e_phoff);
    ph->p_type = PT_NOTE; ph->p_vaddr = 256; ph->p_memsz = 36;
    auto note = reinterpret_cast<Elf64_Nhdr*>(memory + 256);
    note->n_type = NT_GNU_BUILD_ID; note->n_namesz = 4; note->n_descsz = 20;
    memcpy(memory + 268, "GNU", 4);
    memset(memory + 272, 0xaa, 20);
    assert(Linux64::BuildId(base) == std::string(40, 'a'));
    assert(!Linux64::ValidateBuild(base, page));
    assert(!Linux64::Resolve(0));
    assert(!Linux64::Active());
    // Each supported build ID selects its own bindings. A different size makes
    // ValidateBuild inspect the note again instead of using its cached result.
    size_t moduleSize = page;
    for (const auto& profile : Linux64::kProfiles) {
        for (size_t i = 0; i < 20; ++i) {
            unsigned byte = 0;
            assert(sscanf(profile.buildId + i * 2, "%2x", &byte) == 1);
            memory[272 + i] = static_cast<unsigned char>(byte);
        }
        assert(Linux64::ValidateBuild(base, moduleSize));
        assert(Linux64::Active() == &profile);
        moduleSize += page;
    }
    // One changed byte is a different, unsupported build.
    memory[272] ^= 1;
    assert(!Linux64::ValidateBuild(base, moduleSize));
    note->n_descsz = UINT_MAX;
    assert(Linux64::BuildId(base).empty());
    munmap(memory, page * 3);
    puts("Linux64 memory, architecture, build rejection and slot protection tests passed");
}
