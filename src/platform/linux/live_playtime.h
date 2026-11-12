#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Pushes another device's playtime into the running client's tracking map +
// library UI. Parses a CPlayer_GetLastPlayedTimes_Response and drives the writer
// in the verified Linux64 client, which updates m_mapAppMinutesPlayed, the
// localconfig keys, and posts the 1020046 AppMinutesPlayedDataNotice callback --
// the same write performed after its ClientGetLastPlayedTimes RPC.
//
// PlayerClient.NotifyLastPlayedTimes#1 is a service-method listener, not a
// job-name route, so a synthesized packet cannot be routed to it; the direct
// write is the only path to a live update.
namespace LivePlaytime {

using ParseFromArrayFn = int(*)(void* msg, const void* data, int len);

// Validate the ELF build and resolve every required Linux64 binding. Unsupported
// clients fail without installing hooks; callers must report initialization failure.
bool Resolve(uintptr_t steamclientBase, size_t steamclientSize, ParseFromArrayFn parseFromArray);

// Observe natural writes and CUser destruction. Natural writes capture both the
// current pointer and its thread; destruction invalidates it before memory is freed.
bool InstallUserCapture();
void RemoveUserCapture(bool processExiting = false);
// Clear the current account's pointer and pending bodies on logout/account change.
void InvalidateUser(uint32_t preserveAccount = 0);

// Apply a serialized CPlayer_GetLastPlayedTimes_Response (repeated Game games)
// to the running client. No-op until the CUser has been captured. Must run on
// Steam's network thread.
void Apply(const std::vector<uint8_t>& respBody);

// Queue a serialized response body from any thread; the net-thread drain applies
// it. The background cloud poller uses this so the writer (which touches Steam's
// minutes-played map and posts callbacks) only runs on the network thread.
void Queue(const std::vector<uint8_t>& respBody, uint32_t expectedAccount = 0);

// Apply queued bodies only on the captured writer thread; other callers leave
// the queue intact. Entries are associated with their originating account.
void DrainOnNetThread();

// True once the CUser pointer has been captured and updates can be applied.
bool Ready();

} // namespace LivePlaytime
