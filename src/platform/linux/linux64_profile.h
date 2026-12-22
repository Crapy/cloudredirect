#pragma once
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

// Bindings are valid only for the independently inspected Steam builds below.
// Unknown clients must remain unmodified; a matching architecture is not enough.
// Evidence for every value: docs/linux64-bindings.md.
namespace Linux64 {
// Everything that differs between supported steamclient.so builds. Addresses
// are ELF virtual addresses, not file offsets.
struct Profile {
    const char* steamBuild;
    const char* buildId; // GNU ELF build ID; selects the profile
    // Unified service transport vtable and the targets of slots 5, 7 and 8.
    uintptr_t transportVtable, sendMessage, notificationDirect, syncSend2;
    uintptr_t remoteStorageVtable, isCloudEnabledForApp; // slot 24
    uintptr_t protobufParse, protobufSerialize;
    uintptr_t userVtable, steamIdGetter; // slot 5
    uintptr_t ccmSend;
    uintptr_t playtimeWriter, consumeResponse, userDestructor;
    uintptr_t messageConstructor, messageInitializeBody, messageDestructor;
    uintptr_t responseVtable, responseDefaultGot, responseDefault, rawResponseVtable;
    uintptr_t enginePointer, getAppInfo, getSection, readConfigU64;
    uintptr_t kvFindKey, kvGetUint64, kvGetInt, kvSetUint64, kvSetInt, kvSetString;
    // Object layout.
    uint32_t userTransportOffset; // unified transport embedded in CUser
    uint32_t appInfoCacheOffset;  // app-info cache embedded in the engine
};
inline constexpr Profile kProfiles[] = {
    {
        .steamBuild = "1794424036",
        .buildId = "4deee2e046585841fb7bbc19a90e4286754be04a",
        .transportVtable = 0x3167910, .sendMessage = 0x11932d0,
        .notificationDirect = 0x1192960, .syncSend2 = 0x11938c0,
        .remoteStorageVtable = 0x31b9d00, .isCloudEnabledForApp = 0x197eda0,
        .protobufParse = 0x297929e, .protobufSerialize = 0x297933e,
        .userVtable = 0x31b1e08, .steamIdGetter = 0x18c3810,
        .ccmSend = 0x11a8490,
        .playtimeWriter = 0x19009f0, .consumeResponse = 0x1900cd0, .userDestructor = 0x18f4280,
        .messageConstructor = 0x269a580, .messageInitializeBody = 0x269baa0, .messageDestructor = 0x2698fd0,
        .responseVtable = 0x31b4708, .responseDefaultGot = 0x32d01d8,
        .responseDefault = 0x32ec2c0, .rawResponseVtable = 0x31ffa18,
        .enginePointer = 0x332d0b0, .getAppInfo = 0x104fb20,
        .getSection = 0x104c5f0, .readConfigU64 = 0x104fde0,
        .kvFindKey = 0x30643a0, .kvGetUint64 = 0x305c8b0, .kvGetInt = 0x305c390,
        .kvSetUint64 = 0x305d9b0, .kvSetInt = 0x305d970, .kvSetString = 0x305d820,
        .userTransportOffset = 0xd28, .appInfoCacheOffset = 0x13d8,
    },
    {
        .steamBuild = "1797451042",
        .buildId = "59231c0966e57d25c829dcabf89450fca53f9b37",
        .transportVtable = 0x34bbb50, .sendMessage = 0x12c2f30,
        .notificationDirect = 0x12c25c0, .syncSend2 = 0x12c3520,
        .remoteStorageVtable = 0x350eb80, .isCloudEnabledForApp = 0x1aca220,
        .protobufParse = 0x2aeab1e, .protobufSerialize = 0x2aeabbe,
        .userVtable = 0x3506c50, .steamIdGetter = 0x1a08900,
        .ccmSend = 0x12d9330,
        .playtimeWriter = 0x1a4a710, .consumeResponse = 0x1a4a9f0, .userDestructor = 0x1a3bac0,
        .messageConstructor = 0x28092e0, .messageInitializeBody = 0x280a830, .messageDestructor = 0x2807c20,
        .responseVtable = 0x3509570, .responseDefaultGot = 0x3671850,
        .responseDefault = 0x368df60, .rawResponseVtable = 0x3554d28,
        .enginePointer = 0x36d1390, .getAppInfo = 0x116aba0,
        .getSection = 0x1168350, .readConfigU64 = 0x116ae60,
        .kvFindKey = 0x33b32c0, .kvGetUint64 = 0x33acf10, .kvGetInt = 0x33ac9f0,
        .kvSetUint64 = 0x33adfe0, .kvSetInt = 0x33adfa0, .kvSetString = 0x33ade50,
        .userTransportOffset = 0xd98, .appInfoCacheOffset = 0x14a0,
    },
};
// An omitted designated initializer would silently be zero.
constexpr bool Complete(const Profile& p) {
    for (const uintptr_t value : {p.transportVtable, p.sendMessage, p.notificationDirect, p.syncSend2,
             p.remoteStorageVtable, p.isCloudEnabledForApp, p.protobufParse, p.protobufSerialize,
             p.userVtable, p.steamIdGetter, p.ccmSend, p.playtimeWriter, p.consumeResponse,
             p.userDestructor, p.messageConstructor, p.messageInitializeBody, p.messageDestructor,
             p.responseVtable, p.responseDefaultGot, p.responseDefault, p.rawResponseVtable,
             p.enginePointer, p.getAppInfo, p.getSection, p.readConfigU64, p.kvFindKey,
             p.kvGetUint64, p.kvGetInt, p.kvSetUint64, p.kvSetInt, p.kvSetString,
             uintptr_t{p.userTransportOffset}, uintptr_t{p.appInfoCacheOffset}})
        if (!value) return false;
    return p.steamBuild && p.buildId;
}
static_assert([] { for (const auto& p : kProfiles) if (!Complete(p)) return false; return true; }(),
              "Every Linux64 profile must define every binding");
// The profile selected by ValidateBuild; null until a supported build is found.
const Profile* Active();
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
