# Verified Linux64 Steam bindings

`Linux64::kProfiles` holds one profile per supported Steam build. The first was
derived from the Linux x86-64 `steamclient.so` running on the Steam Deck during
the November 2026 port, and the sections below describe it. The values for the
newer build are under [Steam build 1797451042](#steam-build-1797451042). The
binaries are not included in this repository. Addresses below are ELF virtual
addresses relative to the module's load bias; they are **not file offsets** and
are not Windows offsets.

| Property | Inspected value |
| --- | --- |
| Steam client build | `1794424036` |
| GNU ELF build ID | `4deee2e046585841fb7bbc19a90e4286754be04a` |
| SHA-256 | `53bdabbbb63fff0146a459f1f40dc9208661f329810557c462404ba52318bf11` |
| ELF class / machine / byte order | ELF64 / EM_X86_64 / little endian |
| C++ object ABI | Itanium vtables and RTTI, eight-byte pointers |
| Function ABI | System V AMD64; integer/pointer arguments in RDI, RSI, RDX, RCX, R8, R9 |
| Runtime build baseline | Steam Runtime 3 (sniper), glibc 2.31 |

## Validation contract

`Linux64::ValidateBuild` requires the exact ELF build ID of a listed profile and
selects that profile's bindings. Module discovery rejects multiple
file-offset-zero `steamclient.so` mappings and uses `PT_LOAD.p_memsz` to include
anonymous BSS. The engine pointer at `0x332d0b0` lies in that BSS; sizing
the module from file-backed `/proc/self/maps` entries alone is insufficient.

Resolution checks mapped readable/executable ranges before returning an address.
The transport and cloud-enabled vtables must contain the expected relocated
function pointers. Protobuf helpers and the playtime path also check instruction
anchors or resolved type/default-object pointers. Mapping permissions are refreshed
while waiting for Steam's custom loader to finish relocations.

There is no broad signature fallback. Unknown builds, missing bindings, ambiguous
module candidates, unrelocated tables, and mismatched validation anchors fail
initialization. This satisfies the missing/ambiguous-binding requirement through
an exact profile instead of selecting the first plausible byte-pattern match.
Do not update only the build ID to admit another Steam release.

## Cloud transport and protobuf

| Binding | RVA / slot | ABI or evidence |
| --- | --- | --- |
| CClientUnifiedServiceTransport vtable | `0x3167910` | First function pointer after the Itanium RTTI header |
| BYieldingSendMessageAndGetReply | slot 5, `0x11932d0` | `int(this, method, rawRequest, rawResponse, int* flags)`; full EAX result |
| NotificationDirect | slot 7, `0x1192960` | `int(this, method, rawBody, int* flags)`; full EAX result |
| SyncSend2 | slot 8, `0x11938c0` | `int(this, method, bytes, unsigned length, rawResponse, int* flags)` |
| CUserRemoteStorage vtable | `0x31b9d00` | Cloud-enabled slot checked before patching |
| IsCloudEnabledForApp | slot 24, `0x197eda0` | `bool(this, uint32_t appId)` |
| Protobuf parse | `0x297929e` | `bool(message, bytes, int length)`; normalize AL to int for shared helpers |
| Protobuf serialization | `0x297933e` | `uint8_t*(message, output)`; returned end must equal allocated buffer end |
| Raw-message ByteSizeLong | vtable slot 9 | `size_t(message)`; verified in serialization caller `0x269c9a0` |
| Raw-message Clear | vtable slot 5 | Validate executable target before invoking the parser |

For successful synthetic replies, `flags[2]` is the success indicator and
`flags[3]` is EResult. Transport slot 4 unwraps messages and delegates raw bodies
to slot 5. A `CProtoBufMsg` wrapper is 0x50 bytes: EMsg at +0x28, protobuf header
pointer at +0x30, and raw body pointer at +0x38. EMsg's high bit is masked off.

## Statistics and live playtime

| Binding | RVA | ABI or evidence |
| --- | --- | --- |
| CCMInterface::Send | `0x11a8490` | `(CCMInterface*, CProtoBufMsg*)`; observational Gum listener |
| Playtime writer | `0x19009f0` | `uint32_t(CUser*, Game**, int count)` |
| Raw-response consumer | `0x1900cd0` | `uint32_t(CUser*, rawResponse*)`; tail-calls the writer |
| CUser nondeleting destructor | `0x18f4280` | Invalidates the captured pointer before destruction |
| CUser deleting destructor | `0x18f6280` | Calls `0x18f4280`; no separate hook needed |
| CProtoBufMsg constructor | `0x269a580` | `void(wrapper*, uint32_t EMsg, uint32_t flags)` |
| CProtoBufMsg body initialization | `0x269baa0` | `void(wrapper*)`; body is written at +0x38 |
| CProtoBufMsg destructor | `0x2698fd0` | `void(wrapper*)`; used on every constructed wrapper path |
| Typed last-played response vtable | `0x31b4708` | `CProtoBufMsg<CPlayer_GetLastPlayedTimes_Response>` |
| Response default-object GOT slot | `0x32d01d8` | Relocated pointer must resolve to `0x32ec2c0` |
| Raw response default object | `0x32ec2c0` | A protobuf default object, not a vtable address |
| Raw response vtable | `0x31ffa18` | Checked against the default object's first pointer |
| Natural last-played RPC refresh | `0x1912c90` | `Player.ClientGetLastPlayedTimes#1`; embedded transport is CUser +0xd28 |

The natural GamesPlayedWithDataBlob path at `0x190fe20` calls CCM Send at
`0x19108f2`. The StoreUserStats job's RTTI vtable is `0x31bd160`; slot 17 is
`0x19e7f00`. Its send at `0x19e8424` calls `0x10f0550`, which calls CCM Send at
`0x10f05de`. Thus the observer covers both the playtime and achievement paths.
Observed EMsgs are 742, 715, 5410 (GamesPlayed variants) and 5466 (StoreUserStats2).

Frida Gum 17.26.2 C listeners preserve the original call and return value, using
ONLINE patching and CHECKED instruction relocation. No GumJS runtime is used.
Function-body anchors allow an existing plugin's entry redirect; synthetic tests
verify chaining through both E9 near jumps and FF25 absolute RIP-indirect jumps.
Gum rejects entries it cannot safely relocate; the initialization transaction then
rolls back. There is no handwritten 32-bit trampoline or signal/longjmp recovery.

Natural writer calls capture both CUser and its thread. Synthetic responses are
applied only on that thread, with account-tagged pending data, recursive-call
guards, and wrapper RAII. CUser destruction or explicit account invalidation
clears the pointer and queue. The consumer thunk owns repeated-field traversal;
CloudRedirect does not duplicate private protobuf array layouts.

Account identity comes from the live `CUser`, not the last-used account in
`loginusers.vdf`. Its primary vtable address point is `0x31b1e08`; slot 5 at
`0x18c3810` is `mov rax,[rdi+0x242]; ret`, returning the packed SteamID64.
The reader checks that type, getter instructions and individual-account SteamID
fields before extracting the low 32-bit account ID. `CCMInterface` is embedded
at CUser +`0x50` (the stats sender at `0x10f05d7`); the unified transport is at
CUser +`0xd28` (native caller `0x1912d29`) and contains CUser at +`0x8`
(native callee `0x1193309`). These relationships bind observed messages/RPCs
to their actual account before the first event is handled.

Account transitions clear active sessions and stale queued playtime and request
a fresh seed. Every stats cloud callback receives its snapshot's captured account
ID and reset markers. Store generations reject old reads even after switching
away and back. Custom Linux cloud dispatch uses a nestable thread-local account
scope, while native identity publication and live-playtime readiness explicitly
read the process's current account. The scope never spans an original Steam call;
Linux does not register a cooperative Steam scheduler yield hook. Background
cloud work captures account IDs by value. Conflict choices are keyed by both
account and app, matching the other save metadata caches.

Imported playtime baselines use optional per-platform `migration_reconcile`
records (`revision`, `writer`, `minutes`). A recorded zero retires an obsolete
baseline without erasing real device counters or other platforms' history.
Merges select the highest revision with deterministic writer ordering; unmarked
older data remains readable and plain omission never means deletion. Startup
loads cloud revisions before recalculating the local baseline and queues the
correction for upload. Regression fixtures cover the observed 689-to-541 repair,
preserved legacy residuals, repeated merges, and cross-platform history.

## App-info and KeyValues

| Binding | RVA / offset | ABI |
| --- | --- | --- |
| Global CClientEngine pointer | `0x332d0b0` | Pointer-sized global in BSS |
| Embedded app-info cache | engine +`0x13d8` | Object address, not a pointer field |
| GetAppInfo | `0x104fb20` | `void*(cache, uint32_t appId)` |
| GetSection | `0x104c5f0` | `void*(appInfo, uint32_t sectionId)`; UFS section ID is 10 |
| ReadConfigU64 | `0x104fde0` | `uint64_t(cache, appId, sectionId, keyName, uint64_t default)` |
| FindKey | `0x30643a0` | `void*(node, name, create, outChild)` |
| GetUint64 | `0x305c8b0` | `uint64_t(node, uint64_t default, outStatus)` |
| GetInt | `0x305c390` | `int(node, int default, outStatus)` |
| SetUint64 | `0x305d9b0` | `void(node, uint64_t value)`; one 64-bit argument |
| SetInt | `0x305d970` | `void(node, int value)` |
| SetString | `0x305d820` | `void(node, const char* value)` |

Use callable cache lookup instead of the old i386 tree offsets/strides. The
64-bit setter must not split its value into separate low/high arguments.

## Steam build 1797451042

| Property | Inspected value |
| --- | --- |
| Steam client build | `1797451042` (Steam Deck stable, December 2026) |
| GNU ELF build ID | `59231c0966e57d25c829dcabf89450fca53f9b37` |
| SHA-256 | `4df65bc625b14bdc14254bd9a7930d21a6df4e2c8fbd4e9b5f5a38e440cf1b54` |

| Binding | 1794424036 | 1797451042 |
| --- | --- | --- |
| CClientUnifiedServiceTransport vtable | `0x3167910` | `0x34bbb50` |
| BYieldingSendMessageAndGetReply (slot 5) | `0x11932d0` | `0x12c2f30` |
| NotificationDirect (slot 7) | `0x1192960` | `0x12c25c0` |
| SyncSend2 (slot 8) | `0x11938c0` | `0x12c3520` |
| CUserRemoteStorage vtable | `0x31b9d00` | `0x350eb80` |
| IsCloudEnabledForApp (slot 24) | `0x197eda0` | `0x1aca220` |
| Protobuf parse | `0x297929e` | `0x2aeab1e` |
| Protobuf serialization | `0x297933e` | `0x2aeabbe` |
| Serialization caller (ABI evidence) | `0x269c9a0` | `0x280b850` |
| CUser vtable | `0x31b1e08` | `0x3506c50` |
| SteamID getter (slot 5) | `0x18c3810` | `0x1a08900` |
| CCMInterface::Send | `0x11a8490` | `0x12d9330` |
| Stats sender calling it (ABI evidence) | `0x10f0550` | `0x121e420` |
| Playtime writer | `0x19009f0` | `0x1a4a710` |
| Raw-response consumer | `0x1900cd0` | `0x1a4a9f0` |
| CUser nondeleting destructor | `0x18f4280` | `0x1a3bac0` |
| CProtoBufMsg constructor | `0x269a580` | `0x28092e0` |
| CProtoBufMsg body initialization | `0x269baa0` | `0x280a830` |
| CProtoBufMsg destructor | `0x2698fd0` | `0x2807c20` |
| Typed last-played response vtable | `0x31b4708` | `0x3509570` |
| Response default-object GOT slot | `0x32d01d8` | `0x3671850` |
| Raw response default object | `0x32ec2c0` | `0x368df60` |
| Raw response vtable | `0x31ffa18` | `0x3554d28` |
| Natural last-played RPC refresh (ABI evidence) | `0x1912c90` | `0x1a5da80` |
| Global CClientEngine pointer | `0x332d0b0` | `0x36d1390` |
| GetAppInfo | `0x104fb20` | `0x116aba0` |
| GetSection | `0x104c5f0` | `0x1168350` |
| ReadConfigU64 | `0x104fde0` | `0x116ae60` |
| KeyValues FindKey | `0x30643a0` | `0x33b32c0` |
| KeyValues GetUint64 | `0x305c8b0` | `0x33acf10` |
| KeyValues GetInt | `0x305c390` | `0x33ac9f0` |
| KeyValues SetUint64 | `0x305d9b0` | `0x33adfe0` |
| KeyValues SetInt | `0x305d970` | `0x33adfa0` |
| KeyValues SetString | `0x305d820` | `0x33ade50` |
| **Unified transport inside CUser** | +`0xd28` | +`0xd98` |
| **App-info cache inside the engine** | +`0x13d8` | +`0x14a0` |

How each value was established against the first build's library:

- Vtables were found again through their RTTI type names, each with one primary
  vtable; slots 5, 7, 8 and 24 hold the functions listed above.
- Other functions were matched on their complete instruction stream with only
  relative addresses, 32-bit displacements and 32-bit immediates masked. Each had
  a single match, and the remaining differences were compared one by one: source
  line numbers and member offsets. CloudRedirect uses only the two moved offsets
  shown in bold.
- The CUser destructor grew with its class. It is slot 0 of the CUser vtable.
- `FindKey` was recompiled into a different shape. All 56 uniquely matched call
  sites of the old function call `0x33b32c0`, and it reads the same four arguments
  (RDI, RSI, DL, RCX).
- Data addresses come from the same instruction in matched functions. The GOT slot
  relocates to a default object whose first pointer is the raw response vtable.

Unchanged: every instruction anchor and its offset, CCMInterface at CUser +`0x50`,
the packed SteamID at CUser +`0x242`, CUser at transport +`0x8`, the CProtoBufMsg
fields at +`0x28` and +`0x38`, and the protobuf field tags written by all 66 Cloud,
statistics and playtime message types that were compared.

## Revalidation and tests

`tools/inspect_steam_elf.py` reads ELF load segments, relocations, RTTI references,
unwind function boundaries and disassembly without loading or executing Steam.
Keep inspected binaries outside the checkout. A future profile requires fresh
calling-convention/type/layout evidence, updated guards, and a live Steam test.

`linux64_core_tests` exercises safe memory reads, protection boundaries, malformed
ELF notes, unsupported builds, partial hook installation, failed rollback,
failed permission restoration, and conflicting slot ownership. Restoration is
reported complete only when both the pointer and original page permissions are
restored; failed cleanup retains bookkeeping for retry.

Steam can unload `steamclient.so` before the preload's process-exit cleanup.
Only in that exit path, `mincore` proving a required target page is unmapped
allows vtable bookkeeping to be cleared without touching the absent slot.
Gum listeners first stop and drain their callbacks, then retain their heap-backed
listener/interceptor references until process termination instead of detaching
from vanished code: Gum 17.26.2 aborts when its restore transaction cannot patch
an unmapped prologue. The probe covers the full 32-byte target range; `PROT_NONE`
and unknown probe failures do not qualify. Ordinary rollback still attempts and
reports restoration, and mapped exit targets are detached normally.

`linux64_stats_hooks_tests` runs the production listeners with real Gum against
synthetic native functions. It covers high-address pointers, original-send
preservation, message variants, feature toggles, observer exceptions, pre-capture
queues, thread/account isolation, CUser destruction, parse/allocation cleanup,
concurrent detach, reinstall, and existing entry redirects. Isolated subprocesses
reproduce the unsafe unmapped-target SIGABRT and verify both fixed exit retention
and mapped detach through normal C++/ELF exit handlers. These tests do not
replace a live save upload/download and playtime/achievement test on the Deck.

`linux64_account_context_tests` exercises the production native identity reader
and scoped account routing, including concurrent global account changes and
nested dispatch. `stats_account_switch_tests` checks old snapshot destinations,
reset markers, active-session resets, stale refresh/seed rejection (including
switch-away-and-back), old event/response filtering, and concurrent namespace
predicate replacement. Native listener tests also cover capture before the
global account is known and initialization before the first observed send.
