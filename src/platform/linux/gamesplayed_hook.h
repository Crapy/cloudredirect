#pragma once
#include <cstddef>
#include <cstdint>

// Observes CCMInterface::Send for playtime tracking and achievement capture.

namespace GamesPlayedHook {

using SerializeBodyFn = const uint8_t* (*)(void* bodyObj, size_t* outLen);
void SetSerializer(SerializeBodyFn fn);
// Initializes storage and resolves the native account before an observed event.
using AccountContextFn = uint32_t(*)(void* cmInterface);
void SetAccountContext(AccountContextFn fn);

bool Install(uintptr_t steamclientBase, size_t steamclientSize);
void Remove(bool processExiting = false);

} // namespace GamesPlayedHook
