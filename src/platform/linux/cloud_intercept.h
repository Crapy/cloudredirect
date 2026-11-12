#pragma once
// Linux cloud_intercept.h - matches Windows API surface for common/ code

#include "cloud_metadata_paths.h"
#include "common.h"

namespace CloudIntercept {

// Initialize the Linux intercept layer (reads SLSsteam config, loginusers.vdf)
void InitLinux();

// Check if an appId is a managed namespace app (from SLSsteam AdditionalApps)
bool IsNamespaceApp(uint32_t appId);
bool HasNamespaceApps();

// Snapshot of all managed namespace app IDs.
std::vector<uint32_t> GetNamespaceApps();

// Dynamically register an app as a namespace app
void RegisterNamespaceApp(uint32_t appId);

// Get the Steam installation path (with trailing slash)
std::string GetSteamPath();

// Get the 32-bit account ID from the captured SteamID
uint32_t GetAccountId();
uint32_t GetCurrentAccountId();
// Bind synchronous cloud work to the native request's account, including nested
// dispatch, while other threads are free to publish a newly logged-in account.
class AccountScope {
public:
    explicit AccountScope(uint32_t accountId);
    ~AccountScope();
    AccountScope(const AccountScope&) = delete;
    AccountScope& operator=(const AccountScope&) = delete;
private:
    uint32_t previous_;
};
// Read a verified CUser object's native SteamID; never infer a switch from VDF.
uint32_t GetNativeAccountId(void* user);

// Set the account ID (called by Linux hook layer when first RPC is intercepted)
void SetAccountId(uint32_t id);

// Set the Steam path (called by Linux hook layer during init)
void SetSteamPath(const std::string& path);

// Signal shutdown
void Shutdown();

} // namespace CloudIntercept
