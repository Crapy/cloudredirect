// MergeBatchIntoPublishState: how a commit's files land on the cloud state.
#include "batch_merge.h"

#include <cassert>
#include <cstdio>

using CloudIntercept::BatchFileMeta;
using CloudIntercept::BatchMergeInputs;
using CloudIntercept::MergeBatchIntoPublishState;
using CloudStorage::FileEntry;

namespace {

FileEntry Entry(uint8_t sha) {
    FileEntry fe;
    fe.sha = {sha};
    fe.size = 10;
    return fe;
}

BatchFileMeta Meta(uint8_t sha) {
    BatchFileMeta m;
    m.sha = {sha};
    m.size = 10;
    return m;
}

std::unordered_map<std::string, FileEntry> CloudAt28() {
    return {{"save0.dat", Entry(0x51)}, {"save1.dat", Entry(0xa6)}, {"prefs.dat", Entry(0x11)}};
}

// A normal publish applies its upload list on top of the cloud state.
void uploadsReplaceCloudEntries() {
    BatchMergeInputs in;
    in.cloudCn = 28;
    in.localCn = 29;
    in.uploads = {"save0.dat"};
    in.uploadMeta["save0.dat"] = Meta(0xb0);
    auto out = MergeBatchIntoPublishState(CloudAt28(), in);
    assert(out.at("save0.dat").sha[0] == 0xb0);
    assert(out.at("save1.dat").sha[0] == 0xa6);
}

// Without an upload list (publish resumed after it was cut off) and without
// the flag, files the cloud already has keep the cloud version: the gap that
// published DRG Survivor's CN 29 with its old saves.
void localManifestOnlyFillsGapsByDefault() {
    BatchMergeInputs in;
    in.cloudCn = 28;
    in.localCn = 29;
    in.localManifest = {{"save0.dat", Meta(0xb0)}, {"save1.dat", Meta(0xa3)},
                        {"prefs.dat", Meta(0x11)}, {"new.dat", Meta(0x77)}};
    auto out = MergeBatchIntoPublishState(CloudAt28(), in);
    assert(out.at("save0.dat").sha[0] == 0x51);
    assert(out.at("new.dat").sha[0] == 0x77);
}

// The local manifest can be older than the cloud for files another device
// changed (DRG Survivor: 7 of 15 files), so it never replaces cloud entries.
void staleLocalManifestNeverOverridesCloud() {
    BatchMergeInputs in;
    in.cloudCn = 28;
    in.localCn = 29;
    in.localManifest = {{"save0.dat", Meta(0x01)}, {"save1.dat", Meta(0x02)},
                        {"prefs.dat", Meta(0x03)}};
    in.uploads = {"save0.dat"};
    in.uploadMeta["save0.dat"] = Meta(0xb0);
    auto out = MergeBatchIntoPublishState(CloudAt28(), in);
    assert(out.at("save0.dat").sha[0] == 0xb0);      // the upload
    assert(out.at("save1.dat").sha[0] == 0xa6);      // cloud, not the stale local 0x02
    assert(out.at("prefs.dat").sha[0] == 0x11);
}

// The cloud not behind: nothing from the local manifest is applied.
void cloudNotBehindIgnoresLocalManifest() {
    BatchMergeInputs in;
    in.cloudCn = 29;
    in.localCn = 29;
    in.localManifest = {{"save0.dat", Meta(0xb0)}};
    auto out = MergeBatchIntoPublishState(CloudAt28(), in);
    assert(out.at("save0.dat").sha[0] == 0x51);
}

}  // namespace

int main() {
    uploadsReplaceCloudEntries();
    localManifestOnlyFillsGapsByDefault();
    staleLocalManifestNeverOverridesCloud();
    cloudNotBehindIgnoresLocalManifest();
    std::puts("batch_merge_tests passed");
}
