#pragma once
#include "platform.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace LocalMetadataStore {

void Init(const std::string& baseRoot);
void InitApp(uint32_t accountId, uint32_t appId);

// Root tokens
bool SaveRootTokens(uint32_t accountId, uint32_t appId,
    const std::unordered_set<std::string>& tokens);
// Unreadable: there may be some. Whoever is about to save a changed set must not start from an
// empty one then.
FileRead ReadRootTokens(uint32_t accountId, uint32_t appId, std::unordered_set<std::string>& tokens);
std::unordered_set<std::string> LoadRootTokens(uint32_t accountId, uint32_t appId);

// File tokens
bool SaveFileTokens(uint32_t accountId, uint32_t appId,
    const std::unordered_map<std::string, std::string>& fileTokens,
    const std::unordered_set<std::string>& validRootTokens = {});
FileRead ReadFileTokens(uint32_t accountId, uint32_t appId,
    std::unordered_map<std::string, std::string>& tokens,
    const std::unordered_set<std::string>& validRootTokens = {});
std::unordered_map<std::string, std::string> LoadFileTokens(uint32_t accountId, uint32_t appId,
    const std::unordered_set<std::string>& validRootTokens = {});

// False while something keeps the tokens from being read and this process doesn't know them.
bool AreTokensReadable(uint32_t accountId, uint32_t appId);

} // namespace LocalMetadataStore
