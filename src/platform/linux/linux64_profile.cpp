#include "linux64_profile.h"
#include "log.h"
#include <frida-gum.h>
#include <elf.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <atomic>
#include <climits>

namespace Linux64 {
struct ProfileState {
    std::mutex mutex;
    std::atomic<uintptr_t> base{0};
    std::atomic<const Profile*> profile{nullptr};
    size_t size = 0;
    std::vector<Range> ranges;
};
// Hook teardown can query bindings during process termination. Keep this small
// process-wide registry alive until the operating system releases the process.
static ProfileState& State() { static auto* state = new ProfileState; return *state; }

bool Read(const void* source, void* destination, size_t length) {
    if (!length) return true;
    if (!source || !destination || length > static_cast<size_t>(SSIZE_MAX)) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(source);
    if (length > std::numeric_limits<uintptr_t>::max() - start) return false;
    iovec local{destination, length}, remote{const_cast<void*>(source), length};
    return syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(length);
}

std::vector<Range> ReadMappings() {
    std::vector<Range> ranges;
    FILE* file = fopen("/proc/self/maps", "r");
    if (!file) return ranges;
    char line[4096], perms[5];
    unsigned long begin, end;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "%lx-%lx %4s", &begin, &end, perms) != 3 || end <= begin) continue;
        int prot = (perms[0] == 'r' ? PROT_READ : 0) |
                   (perms[1] == 'w' ? PROT_WRITE : 0) |
                   (perms[2] == 'x' ? PROT_EXEC : 0);
        ranges.push_back({begin, end, prot});
    }
    fclose(file);
    return ranges;
}

bool Contains(const std::vector<Range>& ranges, uintptr_t address, size_t length, int protection) {
    if (!length || length > UINTPTR_MAX - address) return false;
    const uintptr_t end = address + length;
    for (const auto& range : ranges) {
        if (range.end <= address) continue;
        if (range.begin > address || (range.protection & protection) != protection) return false;
        if (range.end >= end) return true;
        address = range.end;
    }
    return false;
}

std::string BuildId(uintptr_t base) {
    Elf64_Ehdr header{};
    if (!Read(reinterpret_cast<void*>(base), &header, sizeof(header)) ||
        memcmp(header.e_ident, ELFMAG, SELFMAG) || header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_machine != EM_X86_64 ||
        header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 256 ||
        header.e_phoff > 1024 * 1024) return {};
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr ph{};
        if (!Read(reinterpret_cast<void*>(base + header.e_phoff + i * sizeof(ph)), &ph, sizeof(ph))) return {};
        if (ph.p_type != PT_NOTE || ph.p_memsz > 1024 * 1024 || ph.p_vaddr > UINTPTR_MAX - base) continue;
        std::vector<unsigned char> data(ph.p_memsz);
        if (!Read(reinterpret_cast<void*>(base + ph.p_vaddr), data.data(), data.size())) continue;
        for (size_t offset = 0; offset + sizeof(Elf64_Nhdr) <= data.size();) {
            Elf64_Nhdr note{};
            memcpy(&note, data.data() + offset, sizeof(note));
            offset += sizeof(note);
            const size_t names = (static_cast<size_t>(note.n_namesz) + 3) & ~size_t(3);
            const size_t descs = (static_cast<size_t>(note.n_descsz) + 3) & ~size_t(3);
            if (names > data.size() - offset || descs > data.size() - offset - names) break;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                !memcmp(data.data() + offset, "GNU", 4) && note.n_descsz > 0 && note.n_descsz <= 64) {
                static constexpr char hex[] = "0123456789abcdef";
                std::string id;
                for (size_t j = 0; j < note.n_descsz; ++j) {
                    const unsigned char byte = data[offset + names + j];
                    id += hex[byte >> 4]; id += hex[byte & 15];
                }
                return id;
            }
            offset += names + descs;
        }
    }
    return {};
}

bool ValidateBuild(uintptr_t base, size_t size) {
    auto& state = State();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (base && state.base.load() == base && size == state.size) {
        state.ranges = ReadMappings(); // relocations may have changed page permissions
        return true;
    }
    const auto id = BuildId(base);
    const Profile* profile = nullptr;
    std::string supported;
    for (const auto& candidate : kProfiles) {
        if (id == candidate.buildId) profile = &candidate;
        if (!supported.empty()) supported += ", ";
        supported += candidate.steamBuild;
    }
    if (!profile) {
        Log::Error("Unsupported Linux64 steamclient build ID '%s'; supported Steam builds: %s. No hooks installed.",
                   id.c_str(), supported.c_str());
        return false;
    }
    if (!size || size > UINTPTR_MAX - base) return false;
    state.ranges = ReadMappings();
    state.size = size;
    state.profile.store(profile, std::memory_order_release);
    state.base.store(base, std::memory_order_release);
    Log::Info("Validated Linux64 Steam %s, ELF build ID %s", profile->steamBuild, profile->buildId);
    return true;
}

const Profile* Active() { return State().profile.load(std::memory_order_acquire); }
uintptr_t Base() { return State().base.load(std::memory_order_acquire); }

void* Resolve(uintptr_t rva, size_t length, bool executable) {
    auto& state = State();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto base = state.base.load();
    if (!base || !length || rva >= state.size || length > state.size - rva) return nullptr;
    const auto address = base + rva;
    if (!Contains(state.ranges, address, length, PROT_READ | (executable ? PROT_EXEC : 0))) return nullptr;
    return reinterpret_cast<void*>(address);
}

bool Match(uintptr_t rva, const unsigned char* bytes, size_t length) {
    auto ptr = Resolve(rva, length);
    if (!ptr || !bytes) return false;
    std::vector<unsigned char> actual(length);
    return Read(ptr, actual.data(), length) && !memcmp(actual.data(), bytes, length);
}

void InitInstrumentation() {
    static std::once_flag once;
    std::call_once(once, [] { gum_init_embedded(); });
}
}
