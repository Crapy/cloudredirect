#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Bindings are valid only for the independently inspected Steam build below.
// Unknown clients must remain unmodified; a matching architecture is not enough.
namespace Linux64 {
inline constexpr char kBuildId[] = "4deee2e046585841fb7bbc19a90e4286754be04a";
inline constexpr char kSteamBuild[] = "1794424036";
struct Range { uintptr_t begin, end; int protection; };
bool Read(const void* source, void* destination, size_t length);
std::vector<Range> ReadMappings();
bool Contains(const std::vector<Range>& ranges, uintptr_t address, size_t length, int protection);
bool ValidateBuild(uintptr_t base, size_t size);
void* Resolve(uintptr_t rva, size_t length = 1, bool executable = true);
bool Match(uintptr_t rva, const unsigned char* bytes, size_t length);
uintptr_t Base();
std::string BuildId(uintptr_t base);
void InitInstrumentation();
}
