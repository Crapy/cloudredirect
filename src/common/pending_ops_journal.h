#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace PendingOpsJournal {

enum class Operation : uint32_t {
    None = 0,
    AppSessionActive = 1,
    UploadInProgress = 2,
    UploadPending = 3,
    AppSessionSuspended = 4,
};

struct Entry {
    Operation operation = Operation::None;
    std::string machineName;
    uint64_t clientId = 0;
    uint32_t timeLastUpdated = 0;
    uint32_t osType = 0;
    uint32_t deviceType = 0;
    // Of an upload: the cloud's change number it is made on, and its own. 0: not known.
    uint64_t baseCn = 0;
    uint64_t cn = 0;
    std::vector<std::string> uploads, deletes;   // what Steam announced
};

void Init(const std::string& root);
void RecordPending(uint32_t accountId, uint32_t appId,
                   const std::vector<Entry>& entries);
std::vector<Entry> RecordLaunchIntent(uint32_t accountId, uint32_t appId,
                                      const Entry& currentSession,
                                      bool ignorePendingOperations);
// False: it isn't on the disk, and nothing is noted then.
bool RecordUploadBatchStart(uint32_t accountId, uint32_t appId, uint64_t baseCn = 0, uint64_t cn = 0,
                            std::vector<std::string> uploads = {},
                            std::vector<std::string> deletes = {});
// What the upload handed over could not be noted: its entry stays, whatever Steam says about
// the end of it, until RecordUploadBatchEnd.
void KeepUploadEntry(uint32_t accountId, uint32_t appId);
void RecordUploadBatchInterrupted(uint32_t accountId, uint32_t appId);
// cn: up to which one; the entry of a later upload stays. True when that is on the disk.
bool RecordUploadBatchEnd(uint32_t accountId, uint32_t appId, uint64_t cn = UINT64_MAX);
void RecordSuspendState(uint32_t accountId, uint32_t appId,
                        const Entry& session, bool uploadsCompleted);
void RecordResumeState(uint32_t accountId, uint32_t appId,
                       uint64_t clientId);
void RecordExitSyncState(uint32_t accountId, uint32_t appId,
                         bool uploadsCompleted, bool uploadsRequired,
                         uint64_t clientId);
// False while something keeps the journal from being read. The functions above leave it as it
// is then, and the questions about uploads below are answered with yes.
bool IsReadable(uint32_t accountId, uint32_t appId);
std::vector<Entry> LoadPending(uint32_t accountId, uint32_t appId);
std::optional<Entry> LoadCurrentSession(uint32_t accountId, uint32_t appId);
bool HasPendingUpload(uint32_t accountId, uint32_t appId);
// UploadInProgress or UploadPending; covers the mid-batch crash window.
bool HasInterruptedUpload(uint32_t accountId, uint32_t appId);
// The last such upload, for finding out what became of it.
std::optional<Entry> InterruptedUpload(uint32_t accountId, uint32_t appId);
void ClearUploadPending(uint32_t accountId, uint32_t appId);
void ClearPending(uint32_t accountId, uint32_t appId);

} // namespace PendingOpsJournal
