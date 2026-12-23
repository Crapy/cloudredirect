// A save upload the cloud doesn't take must still reach it later, and must never
// cost the player progress in the meantime. See simulated_steam.h for how this is tested.
#include "simulated_steam.h"

namespace {

void ForgetCachedCopy(uint32_t app, const std::string& name) {
    const fs::path copy = NoteOf(app, name);
    CHECK(fs::exists(copy));
    // Windows refuses while a snapshot is being taken of it in the background.
    for (int i = 0; i < 1000 && fs::exists(copy); ++i) {
        std::error_code ec;
        if (!fs::remove(copy, ec)) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(!fs::exists(copy));
}
// The folder of each save file, for other devices.
std::string CloudFileTokens(uint32_t app) {
    return ReadAll(g_tmp / g_cloud / std::to_string(kAccount) / std::to_string(app) /
                   "file_tokens.cloudredirect");
}

// Leaves CloudRedirect with a different cached version of a save than Steam handed over.
void ReplaceCachedCopy(uint32_t app, const std::string& name, const std::string& content) {
    CHECK(LocalStorage::WriteFileNoIncrement(kAccount, app, name,
        reinterpret_cast<const uint8_t*>(content.data()), content.size()));
}
// Exactly these files. They are taken in the background: waits up to two minutes.
bool GetsSnapshotOf(uint32_t app, const Files& files) {
    for (int i = 0; i < 6000; ++i) {
        for (const auto& s : SaveSnapshots::List(kAccount, app))
            if (s.files.size() == files.size() &&
                std::all_of(files.begin(), files.end(), [&](const auto& f) {
                    const auto it = s.files.find(f.first);
                    return it != s.files.end() && Hex(it->second.sha) == ShaOf(f.second);
                })) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

// From now on nothing more can be written.
void FillTheDisk() {
    Obstacle full;
    full.file = "/cr/";
    full.reading = full.removing = false;
    PutInTheWay({full});
}
// The notes of 2.7.1 don't say which files the cloud has.
void ForgetWhatIsInTheCloud(uint32_t app) {
    int changed = 0;
    for (const auto& entry : fs::directory_iterator(NoteOf(app, ""))) {
        if (entry.path().filename().string().rfind("manifest.", 0) != 0) continue;
        std::string text = ReadAll(entry.path());
        for (size_t at; (at = text.find("\"cloud_cn\"")) != std::string::npos; ++changed)
            text.replace(at, 10, "\"unknown\"");
        WriteAll(entry.path(), text);
    }
    CHECK(changed > 0);
}

// Steam asks for the list and ends before it has done anything with it.
void AskOnly(uint32_t app, uint64_t cn) {
    LocalStorage::InitApp(kAccount, app);
    LocalMetadataStore::InitApp(kAccount, app);
    PB::Writer request;
    request.WriteVarint(1, app);
    request.WriteVarint(2, cn);
    CHECK(Call(CloudIntercept::HandleGetChangelist, app, request).eresult == CloudIntercept::kEResultOK);
}

// ── Sessions, in order ─────────────────────────────────────────────────────

struct Session {
    std::string name;
    std::string device;
    std::function<void()> run;
    std::string cloud = "cloud";   // its folder, or one of the above
    bool onlyDuringAnother = false;
};
void RunDuringThis(const std::string& name);   // another device's session, right now

const std::vector<Session>& Sessions() {
    static const std::vector<Session> sessions = {
    // 1. A game's very first save: the cloud has nothing for it yet.
    {"first save: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(1);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "v1"}, {"cfg.ini", "c1"}}) ==
              CloudIntercept::kEResultFail);
        WaitForPublish(1);
        CHECK(CloudFiles(1).empty());
        CHECK(CommitIsWaiting(1));
    }},
    {"first save: still failing after a restart", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(1);
        CHECK(steam.Sync());
        CHECK(steam.Syncs("save.dat") && steam.Syncs("cfg.ini"));   // not forgotten
        CHECK((steam.Game() == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
        WaitForPublish(1);
        CHECK(CommitIsWaiting(1));
    }},
    {"first save: arrives once the cloud works, without playing", "deck", [] {
        FakeSteam steam(1);
        CHECK(steam.Sync());
        WaitForPublish(1);
        uint64_t cn = 0;
        CHECK((CloudFiles(1, &cn) == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
        CHECK(cn == 1);
        CHECK(!CommitIsWaiting(1));
        CHECK(CloudFileTokens(1).find("save.dat") != std::string::npos);
    }},
    {"first save: in sync afterwards", "deck", [] {
        FakeSteam steam(1);
        steam.Launch();
        CHECK(steam.Syncs("save.dat") && steam.Syncs("cfg.ini") && !steam.conflict);
        CHECK((steam.Game() == Files{{"save.dat", "v1"}, {"cfg.ini", "c1"}}));
    }},

    // 2. The cloud holds an older copy: it must never replace the newer save.
    {"older copy: uploaded", "deck", [] {
        FakeSteam steam(2);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "old"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(2);
        CHECK((CloudFiles(2) == Files{{"save.dat", "old"}}));
        CHECK(!CommitIsWaiting(2));
    }},
    {"older copy: newer save fails to upload", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"save.dat", "new"}}) == CloudIntercept::kEResultFail);
        WaitForPublish(2);
    }},
    {"older copy: first launch after that", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},
    {"older copy: second launch after that", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(2);
        steam.Launch();
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},
    {"older copy: newer save arrives", "deck", [] {
        FakeSteam steam(2);
        steam.Launch();
        WaitForPublish(2);
        CHECK((CloudFiles(2) == Files{{"save.dat", "new"}}));
        CHECK((steam.Game() == Files{{"save.dat", "new"}}));
    }},

    // 3. The next save goes through: the failed one goes with it.
    {"next save: three files uploaded", "deck", [] {
        FakeSteam steam(3);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(3);
        CHECK(CloudFiles(3).size() == 3);
    }},
    {"next save: changing a and deleting c fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(3);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}}, {"c"});
        WaitForPublish(3);
        CHECK(CloudFiles(3).size() == 3);
    }},
    {"next save: changing b works", "deck", [] {
        Cloud::refusesUploads = true;         // the resumed upload fails once more
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(3);
        steam.Launch();
        WaitForPublish(3);
        Cloud::refusesUploads = false;
        Cloud::stateUploads = 0;
        CHECK(steam.PlayAndQuit({{"b", "b2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(3);
        CHECK((CloudFiles(3) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(Cloud::stateUploads == 1);      // one publish, not one per commit
        CHECK(!CommitIsWaiting(3));
    }},
    {"next save: nothing is lost at the next launch", "deck", [] {
        FakeSteam steam(3);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},

    // 4. Another device saved while this one's save was waiting: that save stands.
    {"other device: deck uploads", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(4);
    }},
    {"other device: deck's next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"only-on-deck", "x"}});
        WaitForPublish(4);
    }},
    {"other device: pc plays on", "pc", [] {
        FakeSteam steam(4);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(4);
        CHECK((CloudFiles(4) == Files{{"a", "pc"}}));
    }},
    {"other device: deck must not replace the pc's save", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        WaitForPublish(4);
        CHECK((CloudFiles(4) == Files{{"a", "pc"}}));
        CHECK(!CommitIsWaiting(4));
        CHECK(steam.Game().count("only-on-deck") == 1);
        CHECK(HasUnsentSnapshot(4, "a", "deck"));          // still restorable
        CHECK(HasUnsentSnapshot(4, "only-on-deck", "x"));
    }},
    {"other device: pc plays again", "pc", [] {
        FakeSteam steam(4);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(4);
    }},
    {"other device: a file only the deck has is not deleted", "deck", [] {
        FakeSteam steam(4);
        steam.Launch();
        CHECK(steam.Game().count("only-on-deck") == 1);
        CHECK(steam.Game()["a"] == "pc2");
    }},

    // 5. Two failed saves, with another device's save in between.
    {"two failed: deck uploads", "deck", [] {
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(5);
    }},
    {"two failed: first", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck1"}});
        WaitForPublish(5);
    }},
    {"two failed: second", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(5);
        CHECK((steam.Game() == Files{{"a", "deck2"}}));
    }},
    {"two failed: pc saves", "pc", [] {
        FakeSteam steam(5);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(5);
    }},
    {"two failed: the pc's save survives the deck's next one", "deck", [] {
        FakeSteam steam(5);
        steam.Launch();
        WaitForPublish(5);
        CHECK((CloudFiles(5) == Files{{"a", "pc"}}));
        CHECK((steam.Game() == Files{{"a", "pc"}}));       // right away, not next session
        CHECK(HasUnsentSnapshot(5, "a", "deck2"));
        CHECK(steam.PlayAndQuit({{"a", "deck3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(5);
        CHECK((CloudFiles(5) == Files{{"a", "deck3"}}));
    }},

    // 6. The files can't be sent again by this device: the save still isn't replaced.
    {"unsendable: uploaded", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(6);
    }},
    {"unsendable: upload fails and the cached copy is another version", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(6);
        steam.Launch();
        steam.reportsFailure = true;
        steam.beforeComplete = [] { ReplaceCachedCopy(6, "a", "a0"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(6);
        CHECK(!CommitIsWaiting(6));
    }},
    {"unsendable: that version isn't offered while offline", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(6);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        PendingOpsJournal::RecordExitSyncState(kAccount, 6, true, true, kClientId);
    }},
    {"unsendable: first launch after that", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(steam.operationsAtLaunch.empty());           // nothing for Steam to ask about
    }},
    {"unsendable: second launch after that", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},
    {"unsendable: the next save is uploaded", "deck", [] {
        FakeSteam steam(6);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(6);
        CHECK((CloudFiles(6) == Files{{"a", "a3"}}));
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 6));
    }},

    // 7. The cloud can't even be read while a save is waiting.
    {"unreachable: uploaded", "deck", [] {
        FakeSteam steam(7);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(7);
    }},
    {"unreachable: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(7);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(7);
    }},
    {"unreachable: launch", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(7);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "a2"}}) && steam.Syncs("a"));
    }},

    // 8. A short hiccup: finished in the same session.
    {"hiccup: finished in the background", "deck", [] {
        FakeSteam steam(8);
        steam.Launch();
        steam.beforeComplete = [] { Cloud::refuseNext = 1000; };
        CHECK(steam.PlayAndQuit({{"a", "a1"}}) == CloudIntercept::kEResultFail);
        Cloud::refuseNext = 0;
        WaitForPublish(8);
        // The retries may have run out before the cloud recovered; the next check
        // in this session picks it up.
        CHECK(steam.Sync());
        WaitForPublish(8);
        CHECK((CloudFiles(8) == Files{{"a", "a1"}}));
        CHECK(!CommitIsWaiting(8));
    }},

    // 9. The files arrived but publishing the new list was cut off, by a version
    // that saved neither the base CN nor whether the files were sent.
    {"cut off: uploaded", "deck", [] {
        FakeSteam steam(9);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(9);
    }},
    {"cut off: only the list is missing", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(9);
        steam.Launch();
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(9);
        CHECK((CloudFiles(9) == Files{{"a", "a1"}}));
        auto list = Json::Parse(ReadAll(WaitingList(9)));
        CHECK(list["cn"].integer() == 2 && list["base"].integer() == 1 && !list.has("unsent"));
        list.objVal.erase("base");
        WriteAll(WaitingList(9), Json::Stringify(list));
    }},
    {"cut off: resumed at the next start", "deck", [] {
        FakeSteam steam(9);
        CHECK(steam.Sync());
        WaitForPublish(9);
        CHECK((CloudFiles(9) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(!CommitIsWaiting(9));
    }},

    // 10. The publish landed, but Steam was killed before that was noted.
    {"landed: upload fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(10);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(10);
    }},
    {"landed: arrives, but the note about it stays", "deck", [] {
        const std::string list = ReadAll(WaitingList(10));
        FakeSteam steam(10);
        steam.Sync();
        WaitForPublish(10);
        CHECK((CloudFiles(10) == Files{{"a", "a1"}}));
        WriteAll(WaitingList(10), list);
    }},
    {"landed: not mistaken for another device's save", "deck", [] {
        FakeSteam steam(10);
        steam.Launch();
        CHECK(!CommitIsWaiting(10));
        CHECK(LocalStorage::GetChangeNumber(kAccount, 10) == 1);
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(10);
        uint64_t cn = 0;
        CHECK((CloudFiles(10, &cn) == Files{{"a", "a2"}}));
        CHECK(cn == 2 && !steam.conflict && !steam.uploadRefused);
    }},

    // 11. Steam gives up partway: what it did send must not be lost, and must not
    // reach the cloud as half a save.
    {"partial: two files uploaded", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(11);
    }},
    {"partial: Steam stops after the first of two", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.stopsAfter = 1;
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}});
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},
    {"partial: the next upload brings both", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        WaitForPublish(11);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(11) == Files{{"a", "a1"}, {"b", "b1"}}));   // still whole
        CHECK(steam.PlayAndQuit({}) == CloudIntercept::kEResultOK);   // Steam sends b only
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(!CommitIsWaiting(11));
    }},
    {"partial: nothing is lost at the next launch", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},
    {"partial: a complete set is published even if Steam reports a failure", "deck", [] {
        FakeSteam steam(11);
        steam.Launch();
        steam.reportsFailure = true;
        steam.PlayAndQuit({{"a", "a3"}, {"b", "b3"}, {"c", "c3"}});
        WaitForPublish(11);
        CHECK((CloudFiles(11) == Files{{"a", "a3"}, {"b", "b3"}, {"c", "c3"}}));
        CHECK(CloudFileTokens(11).find("c") != std::string::npos);
    }},

    // 12. The other device saves while the deck's game is running, or while the deck
    // is uploading: its save is never replaced unseen.
    {"pc saves on app 12", "pc", [] {
        FakeSteam steam(12);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(12);
    }, "cloud", true},
    {"pc saves on app 13", "pc", [] {
        FakeSteam steam(13);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(13);
    }, "cloud", true},
    {"pc saves on app 14", "pc", [] {
        FakeSteam steam(14);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(14);
    }, "cloud", true},
    {"pc saves on app 15", "pc", [] {
        FakeSteam steam(15);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(15);
    }, "cloud", true},
    {"meanwhile: during the game", "deck", [] {
        FakeSteam steam(12);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(12);
        steam.Launch();
        RunDuringThis("pc saves on app 12");
        steam.PlayAndQuit({{"a", "deck"}});
        CHECK(steam.conflict);                       // Steam asks the player
        WaitForPublish(12);
        CHECK((CloudFiles(12) == Files{{"a", "pc"}}));
    }},
    {"meanwhile: during the upload", "deck", [] {
        FakeSteam steam(13);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(13);
        steam.beforeComplete = [] { RunDuringThis("pc saves on app 13"); };
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(13);
        CHECK((CloudFiles(13) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(13, "a", "deck"));
    }},
    {"meanwhile: during the upload, with an earlier save waiting", "deck", [] {
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(14);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(14);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck1"}});
        WaitForPublish(14);
        steam.Sync();                                // resumed once, still refused
        WaitForPublish(14);
        Cloud::refusesUploads = false;
        steam.beforeComplete = [&steam] {
            RunDuringThis("pc saves on app 14");
            steam.Sync();                            // Steam reconnected, say
        };
        CHECK(steam.PlayAndQuit({{"a", "deck2"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(14);
        CHECK((CloudFiles(14) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(14, "a", "deck2"));
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
    }},
    {"meanwhile: uploaded", "deck", [] {
        FakeSteam steam(15);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(15);
    }},
    {"meanwhile: right before the list is written", "deck", [] {
        FakeSteam steam(15);
        steam.Launch();
        // The publish reads the list to merge into it, and once more before writing.
        steam.beforeComplete = [] {
            Cloud::interruption = [] { RunDuringThis("pc saves on app 15"); };
            Cloud::readsUntilInterruption = 2;
        };
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(15);
        CHECK(Cloud::readsUntilInterruption == 0);
        CHECK((CloudFiles(15) == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(15, "a", "deck"));
    }},

    // 16. The cloud provider is switched while a save is waiting.
    {"switched: two saves, the next one fails", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(16);
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(16);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(16);
    }},
    {"switched: the other provider has a save of its own", "pc-b", [] {
        FakeSteam steam(16);
        steam.Launch();
        steam.PlayAndQuit({{"a", "other"}});
        WaitForPublish(16);
    }, "cloud-b"},
    {"switched: neither save is replaced", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        WaitForPublish(16);
        CHECK((CloudFiles(16) == Files{{"a", "other"}}));
        CHECK((steam.Game() == Files{{"a", "deck"}}));
    }, "cloud-b"},
    {"switched: an empty provider gets the waiting save", "deck", [] {
        FakeSteam steam(16);
        steam.Launch();
        WaitForPublish(16);
        CHECK((CloudFiles(16) == Files{{"a", "deck"}}));
    }, "cloud-c"},

    // 17. One long Steam session: a Deck sleeps rather than restarts.
    {"long session: resumed without a restart", "deck", [] {
        FakeSteam steam(17);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(17);
        steam.Launch();                              // the answer is cached from here on
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(17);
        Cloud::refusesUploads = false;
        CHECK(steam.Sync());
        WaitForPublish(17);
        CHECK((CloudFiles(17) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},

    // 18. The cloud is unreachable first, and has another device's save afterwards.
    {"pc saves on app 18", "pc", [] {
        FakeSteam steam(18);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(18);
    }, "cloud", true},
    {"outage: a save is waiting", "deck", [] {
        FakeSteam steam(18);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(18);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(18);
    }},
    {"outage: the other save isn't hidden for the rest of the session", "deck", [] {
        FakeSteam steam(18);
        Cloud::unreachable = true;
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "deck"}}));
        Cloud::unreachable = false;
        RunDuringThis("pc saves on app 18");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(18, "a", "deck"));
        CHECK((CloudFiles(18) == Files{{"a", "pc"}}));
    }},

    // 19. The list of waiting files can't be written. The save still isn't replaced by
    // the cloud's older copy, and goes up again after the next game.
    {"no list: uploaded", "pc", [] {
        FakeSteam steam(19);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(19);
    }},
    {"no list: upload fails and can't be remembered", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(19);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(19) / "in-the-way", "x"); };
        CHECK(steam.PlayAndQuit({{"a", "a2"}}) == CloudIntercept::kEResultFail);
        WaitForPublish(19);
        CHECK(LocalStorage::GetChangeNumber(kAccount, 19) == 1);   // the pc's, not one of its own
        fs::remove_all(WaitingList(19));
    }},
    {"no list: signed out in between", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }, kSignedOut},
    {"no list: another file is uploaded", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.stopsAfter = 0;                        // before Steam gets to a
        steam.PlayAndQuit({});
        steam.stopsAfter = SIZE_MAX;
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"no list: goes up after the next game", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({});                       // without a new save
        WaitForPublish(19);
        CHECK((CloudFiles(19) == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"no list: the pc saves", "pc", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"a", "a1"}});            // the same content as the outdated copy
        WaitForPublish(19);
    }},
    {"no list: the deck gets that", "deck", [] {
        FakeSteam steam(19);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b1"}}));
    }},

    // 20. Waiting files can't be sent any more: their cached copies are gone. The player
    // keeps them, and nobody is told that they were deleted.
    {"lost: uploaded", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}, {"old", "o1"}});
        WaitForPublish(20);
    }},
    {"lost: the upload fails and the cached copies disappear", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(20);
        steam.Launch();
        steam.PlayAndQuit({{"new", "n1"}, {"old", "o2"}});
        WaitForPublish(20);
        ForgetCachedCopy(20, "new");
        ForgetCachedCopy(20, "old");
    }},
    {"lost: an older cached copy isn't offered while offline", "deck", [] {
        ReplaceCachedCopy(20, "old", "o1");
        Cloud::unreachable = true;
        FakeSteam steam(20);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"b", "b1"}, {"new", "n1"}, {"old", "o2"}}));
    }},
    {"lost: the next upload's publish is cut off", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b1"}, {"old", "o1"}}));
        Cloud::refusesState = true;
        steam.reportsFailure = true;                 // Steam's own CN stays where it was
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b1"}, {"old", "o1"}}));
    }},
    {"lost: it arrives after a restart, without an answer", "deck", [] {
        Cloud::losesAnswer = true;
        const auto records = g_device / "steam" / "20.json";
        const std::string before = ReadAll(records);
        FakeSteam steam(20);
        steam.Launch();
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "b2"}, {"old", "o1"}}));
        CHECK((steam.Game() == Files{{"b", "b2"}, {"new", "n1"}, {"old", "o2"}}));
        WriteAll(records, before);                   // killed before it saved what it was told
    }},
    {"lost: the pc saves", "pc", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "b2"}, {"old", "o1"}}));
        steam.PlayAndQuit({{"b", "pc"}});
        WaitForPublish(20);
    }},
    {"lost: the deck keeps its files and uploads them after the next game", "deck", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
        CHECK(steam.PlayAndQuit({}) == CloudIntercept::kEResultOK);
        WaitForPublish(20);
        CHECK((CloudFiles(20) == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
    }},
    {"lost: the pc gets them", "pc", [] {
        FakeSteam steam(20);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "pc"}, {"new", "n1"}, {"old", "o2"}}));
    }},

    // 21. A game must start while a waiting save is still being sent slowly.
    {"slow cloud: a save is waiting", "deck", [] {
        FakeSteam steam(21);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(21);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(21);
    }},
    {"slow cloud: starting the game doesn't wait for it", "deck", [] {
        Cloud::holdsUploads = true;
        g_steamWaits = std::chrono::seconds(10);
        FakeSteam steam(21);
        steam.Sync();                                // starts sending
        steam.SignalLaunch();
        CHECK(steam.Sync());
        CHECK(CloudStorage::IsPublishPending(kAccount, 21));   // answered before that ended
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        Cloud::holdsUploads = false;
        WaitForPublish(21);
        CHECK((CloudFiles(21) == Files{{"a", "a2"}}));
    }},

    // 22. No cloud provider at all: nothing is waiting and nothing is in the way.
    {"local only", "deck", [] {
        FakeSteam steam(22);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        CHECK(!CommitIsWaiting(22));
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 22));
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }, kNoCloud},

    // 23. The other device saves in the same Steam session in which this device was
    // already told the full list.
    {"pc saves on app 23", "pc", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(23);
    }, "cloud", true},
    {"same session: uploaded", "deck", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(23);
    }},
    {"same session: the other device's save isn't hidden", "deck", [] {
        FakeSteam steam(23);
        steam.Launch();
        steam.Sync();                                // told everything there is
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(23);
        Cloud::refusesUploads = false;
        RunDuringThis("pc saves on app 23");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(23, "a", "deck"));
    }},

    // 24. A waiting file can't be sent any more and another device has saved: that must
    // not keep the game from ever uploading again.
    {"stuck: uploaded", "deck", [] {
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(24);
    }},
    {"stuck: upload fails and the cached copy disappears", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(24);
        ForgetCachedCopy(24, "a");
    }},
    {"stuck: the pc saves", "pc", [] {
        FakeSteam steam(24);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(24);
    }},
    {"stuck: the deck goes on from there", "deck", [] {
        // Nor is there a snapshot of it: nothing is left to keep.
        fs::remove_all(g_device / "cr" / "snapshots");
        FakeSteam steam(24);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(24);
        CHECK((CloudFiles(24) == Files{{"a", "a3"}}));
    }},

    // 25. Signed out of the cloud for a while.
    {"signed out: uploaded before", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(25);
    }},
    {"signed out: two saves", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"b", "b2"}});
        CHECK(CommitIsWaiting(25));
    }, kSignedOut},
    {"signed out: both arrive once signed in again", "deck", [] {
        FakeSteam steam(25);
        steam.Launch();
        WaitForPublish(25);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(25) == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(!CommitIsWaiting(25));
    }},

    // 26. A save is waiting and Steam knows nothing about the game's files any more.
    {"records lost: uploaded", "deck", [] {
        FakeSteam steam(26);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(26);
    }},
    {"records lost: a save and a deletion are waiting", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(26);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}}, {"c"});
        WaitForPublish(26);
    }},
    {"records lost: the older copies don't come back", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam::DeleteRecords(26);
        FakeSteam steam(26);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK(steam.Syncs("a") && steam.Syncs("b"));
    }},
    {"records lost: nor with the game's folder gone too", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam::DeleteRecords(26);
        FakeSteam::DeleteGameFolder(26);
        FakeSteam steam(26);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},
    {"records lost: the waiting save arrives", "deck", [] {
        FakeSteam steam(26);
        steam.Launch();
        WaitForPublish(26);
        CHECK((CloudFiles(26) == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},

    // 27. A dropped commit goes as a whole: the player gets all of the other device's
    // files, also those that device didn't change. Never a mix of two saves.
    {"dropped: uploaded", "deck", [] {
        FakeSteam steam(27);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(27);
    }},
    {"dropped: the next save fails and Steam knows", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(27);
        steam.Launch();
        steam.reportsFailure = true;                 // Steam's own CN stays where it was
        steam.PlayAndQuit({{"a", "deck"}, {"b", "deck"}});
        WaitForPublish(27);
    }},
    {"dropped: the pc saves only b", "pc", [] {
        FakeSteam steam(27);
        steam.Launch();
        steam.PlayAndQuit({{"b", "pc"}});
        WaitForPublish(27);
    }},
    {"dropped: the deck gets both", "deck", [] {
        FakeSteam steam(27);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "pc"}}));
        CHECK(HasUnsentSnapshot(27, "a", "deck") && HasUnsentSnapshot(27, "b", "deck"));
    }},

    // 28. No room for the snapshot of a save that is to be dropped: then it isn't yet.
    {"no snapshot: uploaded", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(28);
    }},
    {"no snapshot: a save is waiting", "deck", [] {
        WriteAll(SnapshotObject(28, "deck") / "in-the-way", "x");
        Cloud::refusesUploads = true;
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(28);
    }},
    {"no snapshot: the pc saves", "pc", [] {
        FakeSteam steam(28);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(28);
    }},
    {"no snapshot: the deck keeps its own for now", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "deck"}}));
        CHECK(CommitIsWaiting(28));
        fs::remove_all(SnapshotObject(28, "deck"));
    }},
    {"no snapshot: until there is room", "deck", [] {
        FakeSteam steam(28);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(28, "a", "deck"));
        // Both saves had CN 2. The pc's is kept as well once the deck goes on from it.
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(28);
        CHECK(GetsSnapshotOf(28, {{"a", "pc"}}));
    }},

    // 29. The cloud takes the files, but neither its list nor ours can be written.
    {"neither list: uploaded", "pc", [] {
        FakeSteam steam(29);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(29);
    }},
    {"neither list: written", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(29);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(29) / "in-the-way", "x"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(29);
        fs::remove_all(WaitingList(29));
    }},
    {"neither list: the save goes up after the next game", "deck", [] {
        FakeSteam steam(29);
        steam.Launch();
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        steam.PlayAndQuit({});
        WaitForPublish(29);
        CHECK((CloudFiles(29) == Files{{"a", "a2"}}));
    }},

    // 30. Signed out on a device that had only downloaded so far: the save made there is
    // newer than what it downloaded.
    {"downloaded only: the pc saves", "pc", [] {
        FakeSteam steam(30);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(30);
    }},
    {"downloaded only: the deck gets it", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }},
    {"downloaded only: and saves while signed out", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        CHECK(CommitIsWaiting(30));
    }, kSignedOut},
    {"downloaded only: that arrives", "deck", [] {
        FakeSteam steam(30);
        steam.Launch();
        WaitForPublish(30);
        CHECK((CloudFiles(30) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},

    // 31. Something throws while a waiting save is being sent: Steam survives it, and
    // the save still gets there.
    {"exception: a save is waiting", "deck", [] {
        FakeSteam steam(31);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(31);
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(31);
    }},
    {"exception: while sending it", "deck", [] {
        CloudIntercept::SetPublishTimingForTesting(1, 60 * 60 * 1000);
        FakeSteam steam(31);
        // The changelist reads the cloud's list first, then the thread that sends.
        Cloud::interruption = [] { throw std::runtime_error("out of memory"); };
        Cloud::readsUntilInterruption = 2;
        steam.Sync();
        WaitForPublish(31);
        CHECK(Cloud::readsUntilInterruption == 0);
        CHECK(CommitIsWaiting(31));
    }},
    {"exception: it arrives later", "deck", [] {
        FakeSteam steam(31);
        steam.Sync();
        WaitForPublish(31);
        CHECK((CloudFiles(31) == Files{{"a", "a2"}}));
    }},

    // 32. Another device is playing. Steam has to ask about that even when a save is
    // just being published and the app is locked.
    {"pc plays app 32", "pc", [] {
        FakeSteam steam(32);
        steam.SignalLaunch(kClientId + 1);
    }, "cloud", true},
    {"other session: still reported", "deck", [] {
        FakeSteam steam(32);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(32);
        steam.operationsAtLaunch.clear();
        RunDuringThis("pc plays app 32");
        const auto app = CloudStorage::AcquireAppSyncMutex(kAccount, 32);
        std::lock_guard<std::mutex> publishing(*app);
        g_steamWaits = std::chrono::seconds(1);      // it stays locked
        steam.SignalLaunch();
        CHECK(!steam.operationsAtLaunch.empty());
    }},

    // 33. A save arrives, but its answer doesn't and the connection drops. The next one
    // must not take it for another device's.
    {"no answer: the next save builds on it", "deck", [] {
        FakeSteam steam(33);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(33);
        Cloud::goesDown = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(33);
        CHECK(CommitIsWaiting(33));
        Cloud::goesDown = false;
        steam.beforeBatch = [] { Cloud::unreachable = false; };   // back just in time
        steam.PlayAndQuit({{"a", "a3"}});
        CHECK(!steam.uploadRefused);
        WaitForPublish(33);
        CHECK((CloudFiles(33) == Files{{"a", "a3"}}));
        CHECK((steam.Game() == Files{{"a", "a3"}}));
    }},

    // 34. Switched off in the middle of an upload, on a device that had only downloaded
    // so far: later uploads must still work.
    {"switched off: the pc saves", "pc", [] {
        FakeSteam steam(34);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(34);
    }},
    {"switched off: during the deck's upload", "deck", [] {
        FakeSteam steam(34);
        steam.Launch();
        steam.beforeComplete = [] {
            CloudStorage::Shutdown();
            std::_Exit(g_failures ? 1 : 0);          // Steam's own records aren't saved
        };
        steam.PlayAndQuit({{"a", "a2"}});
    }},
    {"switched off: the next upload works", "deck", [] {
        FakeSteam steam(34);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK(steam.PlayAndQuit({{"a", "a3"}}) == CloudIntercept::kEResultOK);
        WaitForPublish(34);
        CHECK((CloudFiles(34) == Files{{"a", "a3"}}));
    }},

    // 35. A file is lost, the publish arrives without an answer, and another device
    // builds on it before this one finds out. The lost file must still get there.
    {"blocked: uploaded", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(35);
    }},
    {"blocked: a is lost", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(35);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(35);
        ForgetCachedCopy(35, "a");
    }},
    {"blocked: b arrives unnoticed", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        WaitForPublish(35);
        steam.beforeComplete = [] { Cloud::goesDown = true; };
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(35);
        CHECK(CommitIsWaiting(35));
    }},
    {"blocked: the pc adds a file", "pc", [] {
        FakeSteam steam(35);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b2"}}));
        steam.PlayAndQuit({{"c", "pc"}});
        WaitForPublish(35);
    }},
    {"blocked: a goes up after the next game", "deck", [] {
        FakeSteam steam(35);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}, {"c", "pc"}}));
        steam.PlayAndQuit({});
        CHECK(!steam.uploadRefused);
        WaitForPublish(35);
        CHECK((CloudFiles(35) == Files{{"a", "a2"}, {"b", "b2"}, {"c", "pc"}}));
    }},

    // 36. More files than the game may keep in the cloud: the one that is left out of it
    // stays on the player's disk.
    {"over quota: a third file", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(36);
        CHECK((CloudFiles(36) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},
    {"over quota: the pc saves", "pc", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(36);
    }},
    {"over quota: the deck still has it", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(36);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b1"}, {"c", "c1"}}));
    }},

    // 37. Cut off (or the disk full) right after the list was written, before anything
    // else on this device was.
    {"cut off: the pc saves first", "pc", [] {
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(37);
    }},
    {"cut off: the deck's save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"new", "deck"}});
        WaitForPublish(37);
        LocalStorage::SetChangeNumber(kAccount, 37, 0);
        CloudStorage::SaveManifestLocal(kAccount, 37, {});
        CloudStorage::RemoveManifestSnapshots(kAccount, 37, 0, 2);
    }},
    {"cut off: still protected", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(37);
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "deck"}, {"new", "deck"}}));
        CHECK(CommitIsWaiting(37));
        WaitForPublish(37);
    }},
    {"cut off: the pc saves again", "pc", [] {
        FakeSteam steam(37);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(37);
    }},
    {"cut off: the deck's save is kept as a snapshot", "deck", [] {
        fs::remove_all(g_device / "cr" / "snapshots");   // none was taken before
        FakeSteam steam(37);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"new", "deck"}}));   // never deleted
        CHECK(GetsSnapshotOf(37, {{"a", "deck"}, {"new", "deck"}}));
    }},

    // 38. The snapshot of a dropped save is what the player had, not a mix with older
    // files: the deck had got new versions from the pc since its own last upload.
    {"whole snapshot: uploaded", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(38);
        CHECK(GetsSnapshotOf(38, {{"a", "a1"}, {"b", "b1"}}));
    }},
    {"whole snapshot: the pc goes on", "pc", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}, {"c", "c2"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the deck gets that, its next save fails", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        Cloud::refusesUploads = true;
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the pc saves again", "pc", [] {
        FakeSteam steam(38);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(38);
    }},
    {"whole snapshot: the deck's is complete", "deck", [] {
        FakeSteam steam(38);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b2"}, {"c", "c2"}}));
        CHECK(GetsSnapshotOf(38, {{"a", "a3"}, {"b", "b2"}, {"c", "c2"}}));
    }},

    // 39. A save arrives without an answer and another device builds on it, all within
    // one Steam session of this device: what that device added isn't held back.
    {"pc adds a file on app 39", "pc", [] {
        FakeSteam steam(39);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        steam.PlayAndQuit({{"c", "pc"}});
        WaitForPublish(39);
    }, "cloud", true},
    {"built on: uploaded", "deck", [] {
        FakeSteam steam(39);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(39);
    }},
    {"built on: the deck gets the new file at once", "deck", [] {
        FakeSteam steam(39);
        steam.Launch();
        steam.Sync();                                // told everything there is
        Cloud::goesDown = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(39);
        Cloud::goesDown = Cloud::unreachable = false;
        RunDuringThis("pc adds a file on app 39");
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"c", "pc"}}));
    }},

    // 40. Windows refuses to replace a file that something has open, a virus scanner for
    // example. That mostly takes milliseconds: a note of ours must not be lost over it.
    {"in use: replaced once it is free", "deck", [] {
        const fs::path note = g_device / "note";
        WriteAll(note, "old");
        static std::ifstream scanner;
        scanner.open(note, std::ios::binary);
        FileInUseForTesting() = [](FileOp, const std::string&) {
            static int attempts = 0;
            if (++attempts == 3) scanner.close();
            return false;
        };
        CHECK(FileUtil::AtomicWriteText(FileUtil::PathToUtf8(note), "new"));
        scanner.close();
        CHECK(ReadAll(note) == "new");
    }},
    {"in use: or else left as it was", "deck", [] {
        const fs::path note = g_device / "note";
        std::ifstream scanner(note, std::ios::binary);
        const bool replaced = FileUtil::AtomicWriteText(FileUtil::PathToUtf8(note), "newer");
#ifdef _WIN32
        const DWORD why = GetLastError();
        CHECK(replaced || why == ERROR_SHARING_VIOLATION || why == ERROR_ACCESS_DENIED);
#endif
        scanner.close();
        CHECK(ReadAll(note) == (replaced ? "newer" : "new"));
        int files = 0;
        for (const auto& entry : fs::directory_iterator(g_device)) files += entry.is_regular_file();
        CHECK(files == 1);                           // nothing half-written beside it
    }},
    {"in use: by two writers and a reader of our own", "deck", [] {
        FilePatience::MsForTesting() = 1000;         // as in real life
        const std::string note = FileUtil::PathToUtf8(g_device / "note");
        const std::string x(20000, 'x'), y(30000, 'y');
        std::atomic<int> failed{0};
        std::atomic<bool> done{false};
        const auto write = [&](const std::string& content) {
            for (int i = 0; i < 100; ++i) failed += !FileUtil::AtomicWriteText(note, content);
        };
        CHECK(FileUtil::AtomicWriteText(note, x));
        std::thread reader([&] {
            std::vector<uint8_t> bytes;
            while (!done)
                failed += FileUtil::ReadWholeFile(note, bytes) != FileRead::Ok ||
                          (std::string(bytes.begin(), bytes.end()) != x &&
                           std::string(bytes.begin(), bytes.end()) != y);
        });
        std::thread one(write, x), two(write, y);
        one.join();
        two.join();
        done = true;
        reader.join();
        CHECK(failed == 0);
        int files = 0;
        for (const auto& entry : fs::directory_iterator(g_device)) files += entry.is_regular_file();
        CHECK(files == 1);
    }},

    // 41. A power cut left files of ours half-written: they are no saves. A game's own
    // file with such a name is.
    {"leftovers: uploaded", "deck", [] {
        FakeSteam steam(41);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"own.tmp", "x"}});
        WaitForPublish(41);
        CHECK((CloudFiles(41) == Files{{"a", "a1"}, {"own.tmp", "x"}}));
    }},
    {"leftovers: aren't taken for saves", "deck", [] {
        FakeSteam steam(41);
        for (const char* name : {"manifest.cloudredirect.tmp", "publish_pending.cloudredirect.tmp.12.3"})
            WriteAll(WaitingList(41).parent_path() / name, "{");
        std::set<std::string> saves;
        for (const auto& file : LocalStorage::GetFileList(kAccount, 41)) saves.insert(file.filename);
        CHECK((saves == std::set<std::string>{"a", "own.tmp"}));
    }},

    // Below, something has one of CloudRedirect's files open: a backup or a virus scanner, for
    // a moment or for as long as Steam runs. That must never cost a save.

    // 42. A save has arrived, but its list can't be removed. That must not make the next ones
    // look as if they were made on an older cloud state.
    {"own list: published, but still there", "deck", [] {
        Obstacle o = InUse(42, "publish_pending.cloudredirect");
        o.writing = false;
        PutInTheWay({o});
        FakeSteam steam(42);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(42);
        CHECK((CloudFiles(42) == Files{{"a", "a1"}, {"b", "b1"}}));
        EndHere();                         // not even at the end
    }},
    {"own list: a save while signed out", "deck", [] {
        CHECK(CommitIsWaiting(42));
        FakeSteam steam(42);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
    }, kSignedOut},
    {"own list: and another", "deck", [] {
        FakeSteam steam(42);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b2"}});
    }, kSignedOut},
    {"own list: both arrive", "deck", [] {
        FakeSteam steam(42);
        steam.Launch();
        WaitForPublish(42);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(42) == Files{{"a", "a2"}, {"b", "b2"}}));
    }},

    // 43. The list of what is waiting can't be read just when the next save is uploaded: it
    // must not be replaced by a list without the older ones.
    {"unread list: uploaded", "deck", [] {
        FakeSteam steam(43);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(43);
    }},
    {"unread list: a save and a deletion are waiting", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(43);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}}, {"c"});
        WaitForPublish(43);
    }},
    {"unread list: another save", "deck", [] {
        Obstacle o = Locked(43, "publish_pending.cloudredirect");
        o.times = 12;
        PutInTheWay({o});
        FakeSteam steam(43);
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(43);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},
    {"unread list: all of it arrives", "deck", [] {
        FakeSteam steam(43);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(43);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(43) == Files{{"a", "a2"}, {"b", "b2"}}));
    }},

    // 44. Another device's save stands, but the notes about this device's own can't be
    // changed. It must neither be published later nor get files deleted.
    {"notes stay: uploaded", "deck", [] {
        FakeSteam steam(44);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(44);
    }},
    {"notes stay: the deck's next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(44);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"only-on-deck", "x"}});
        WaitForPublish(44);
    }},
    {"notes stay: the pc saves", "pc", [] {
        FakeSteam steam(44);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(44);
    }},
    {"notes stay: the deck gets that", "deck", [] {
        PutInTheWay({InUse(44, "manifest."), InUse(44, "cn."), InUse(44, "outdated_copies.")});
        FakeSteam steam(44);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"only-on-deck", "x"}}));
        CHECK(HasUnsentSnapshot(44, "only-on-deck", "x"));
        WaitForPublish(44);
        EndHere();
    }},
    {"notes stay: the pc saves again", "pc", [] {
        FakeSteam steam(44);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(44);
        CHECK((CloudFiles(44) == Files{{"a", "pc2"}}));
    }},
    {"notes stay: nothing is deleted, and nothing dropped is published", "deck", [] {
        FakeSteam steam(44);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc2"}, {"only-on-deck", "x"}}));
        steam.PlayAndQuit({{"a", "deck2"}}, {"only-on-deck"});
        WaitForPublish(44);
        CHECK((CloudFiles(44) == Files{{"a", "deck2"}}));
    }},

    // 45. Another device's save stands, but part of this device's own can't be read for the
    // snapshot. Then it isn't given up yet.
    {"unread save: uploaded", "deck", [] {
        FakeSteam steam(45);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(45);
    }},
    {"unread save: the deck's next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(45);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"b", "deck"}});
        WaitForPublish(45);
    }},
    {"unread save: the pc saves", "pc", [] {
        FakeSteam steam(45);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(45);
    }},
    {"unread save: the deck keeps its own as long as it has no snapshot", "deck", [] {
        fs::remove_all(g_device / "cr" / "snapshots");   // none was taken before
        PutInTheWay({Locked(45, "a")});
        FakeSteam steam(45);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(45);
        CHECK((steam.Game() == Files{{"a", "deck"}, {"b", "deck"}}));
        CHECK((CloudFiles(45) == Files{{"a", "pc"}}));
    }},
    {"unread save: then it is kept as a snapshot", "deck", [] {
        FakeSteam steam(45);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "deck"}}));
        CHECK(HasUnsentSnapshot(45, "a", "deck") && HasUnsentSnapshot(45, "b", "deck"));
    }},

    // 46. Steam knows nothing of the game any more, and the list of what is waiting can't be
    // read. Steam must not be offered the cloud's older files then.
    {"nothing known: uploaded", "deck", [] {
        FakeSteam steam(46);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(46);
    }},
    {"nothing known: the next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(46);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(46);
    }},
    {"nothing known: no older files", "deck", [] {
        FakeSteam::DeleteRecords(46);
        PutInTheWay({Locked(46, "publish_pending.cloudredirect")});
        FakeSteam steam(46);
        steam.Launch();
        steam.PlayAndQuit({});
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},
    {"nothing known: it arrives", "deck", [] {
        FakeSteam steam(46);
        steam.Launch();
        WaitForPublish(46);
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK((CloudFiles(46) == Files{{"a", "a2"}}));
    }},

    // 47. Cut off right after the list was written, and the change number can't be corrected.
    {"old number: uploaded", "deck", [] {
        FakeSteam steam(47);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(47);
    }},
    {"old number: the next save fails", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(47);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(47);
        LocalStorage::SetChangeNumber(kAccount, 47, 1);
    }},
    {"old number: still protected", "deck", [] {
        Cloud::refusesUploads = true;
        PutInTheWay({InUse(47, "cn.cloudredirect")});
        FakeSteam steam(47);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        WaitForPublish(47);
        EndHere();
    }},
    {"old number: and once more", "deck", [] {
        Cloud::refusesUploads = true;
        PutInTheWay({InUse(47, "cn.cloudredirect")});
        FakeSteam steam(47);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        WaitForPublish(47);
        EndHere();
    }},
    {"old number: it arrives", "deck", [] {
        FakeSteam steam(47);
        steam.Launch();
        WaitForPublish(47);
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK((CloudFiles(47) == Files{{"a", "a2"}}));
    }},

    // 48. Files that can't be sent any more, and the list of this device's files can't be read
    // or written when the next save is uploaded. The older versions still aren't offered.
    {"unread files: uploaded", "deck", [] {
        FakeSteam steam(48);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}, {"old", "o1"}});
        WaitForPublish(48);
    }},
    {"unread files: the upload fails and the cached copies disappear", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(48);
        steam.Launch();
        steam.PlayAndQuit({{"new", "n1"}, {"old", "o2"}});
        WaitForPublish(48);
        ForgetCachedCopy(48, "new");
        ForgetCachedCopy(48, "old");
    }},
    {"unread files: the next save", "deck", [] {
        PutInTheWay({Locked(48, "manifest.cloudredirect")});
        FakeSteam steam(48);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(48);
        CHECK((steam.Game() == Files{{"b", "b2"}, {"new", "n1"}, {"old", "o2"}}));
        EndHere();
    }},
    {"unread files: all of them arrive after the next game", "deck", [] {
        FakeSteam steam(48);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(48);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(48);
        CHECK((steam.Game() == Files{{"b", "b2"}, {"new", "n1"}, {"old", "o2"}}));
        CHECK((CloudFiles(48) == Files{{"b", "b2"}, {"new", "n1"}, {"old", "o2"}}));
    }},

    // 49. The note about outdated copies in the cloud can't be read, or not removed.
    {"outdated: uploaded", "deck", [] {
        FakeSteam steam(49);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(49);
    }},
    {"outdated: the next save fails and its cached copy disappears", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(49);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(49) / "in-the-way", "x"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(49);
        fs::remove_all(WaitingList(49));
    }},
    {"outdated: the note can't be read", "deck", [] {
        PutInTheWay({Locked(49, "outdated_copies.cloudredirect")});
        FakeSteam steam(49);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},
    {"outdated: the save arrives, but the note can't be removed", "deck", [] {
        PutInTheWay({InUse(49, "outdated_copies.cloudredirect")});
        FakeSteam steam(49);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(49);
        CHECK((CloudFiles(49) == Files{{"a", "a2"}}));
        EndHere();
    }},
    {"outdated: the pc saves what the outdated copy had", "pc", [] {
        FakeSteam steam(49);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(49);
    }},
    {"outdated: the deck gets that", "deck", [] {
        FakeSteam steam(49);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }},

    // 50. A save was transferred to CloudRedirect and can't be read back then. It is not an
    // empty save.
    {"not empty: uploaded", "deck", [] {
        FakeSteam steam(50);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(50);
    }},
    {"not empty: the next one can't be read back", "deck", [] {
        FakeSteam steam(50);
        steam.Launch();
        PutInTheWay({Locked(50, "a")});
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}});
        WaitForPublish(50);
        PutInTheWay({});
        CHECK((CloudFiles(50) == Files{{"a", "a1"}, {"b", "b1"}}));   // not half of it either
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK(CommitIsWaiting(50));
    }},
    {"not empty: it arrives after the next game", "deck", [] {
        FakeSteam steam(50);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        steam.PlayAndQuit({});
        WaitForPublish(50);
        CHECK((CloudFiles(50) == Files{{"a", "a2"}, {"b", "b2"}}));
    }},

    // 51. The cached copy of a deleted save can't be removed: the save doesn't come back.
    {"deleted: uploaded", "deck", [] {
        FakeSteam steam(51);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(51);
    }},
    {"deleted: the cached copy stays", "deck", [] {
        PutInTheWay({InUse(51, "a")});
        FakeSteam steam(51);
        steam.Launch();
        steam.PlayAndQuit({}, {"a"});
        WaitForPublish(51);
        CHECK(CloudFiles(51).empty());
        CHECK(fs::exists(NoteOf(51, "a")));
    }},
    {"deleted: it isn't offered without the cloud", "deck", [] {
        FakeSteam steam(51);
        steam.Launch();
        CHECK(steam.Game().empty());
    }, kSignedOut},
    {"deleted: nor when the cloud doesn't answer", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(51);
        steam.Launch();
        CHECK(steam.Game().empty());
    }},
    {"deleted: and another save doesn't bring it back", "deck", [] {
        FakeSteam steam(51);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}});
        WaitForPublish(51);
        CHECK((CloudFiles(51) == Files{{"b", "b1"}}));
    }},

    // 52. Each new folder that a game saves to is noted. Steam's thread must not wait for each
    // of them again.
    {"many folders: one wait for all", "deck", [] {
        PutInTheWay({InUse(52, "root_token.cloudredirect")});
        FakeSteam steam(52);
        steam.Launch();
        FilePatience::WaitedForTesting() = 0;
        const auto before = std::chrono::steady_clock::now();
        PB::Writer begin;
        begin.WriteVarint(1, 52);
        for (int i = 0; i < 40; ++i)
            begin.WriteString(3, "%Folder" + std::to_string(i) + "%save" + std::to_string(i));
        Call(CloudIntercept::HandleBeginBatch, 52, begin);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - before).count();
        CHECK(FilePatience::WaitedForTesting() <= 1500 + took / 10);
    }},

    // 53. A game may give its saves names that look like ours or like temporary ones.
    {"odd names: uploaded", "deck", [] {
        FakeSteam steam(53);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}, {"b.tmp", "t1"}, {"slot.cloudredirect.tmp7", "s1"}});
        WaitForPublish(53);
        CHECK((CloudFiles(53) == Files{{"b", "b1"}, {"b.tmp", "t1"}, {"slot.cloudredirect.tmp7", "s1"}}));
        CHECK(GetsSnapshotOf(53, {{"b", "b1"}, {"b.tmp", "t1"}, {"slot.cloudredirect.tmp7", "s1"}}));
    }},
    {"odd names: one is waiting", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(53);
        steam.Launch();
        steam.PlayAndQuit({{"b.tmp", "t2"}});
        WaitForPublish(53);
    }},
    {"odd names: another one is cached again", "deck", [] {
        Cloud::refusesUploads = true;
        ForgetCachedCopy(53, "b");
        FakeSteam::DeleteRecords(53);
        FakeSteam::DeleteGameFolder(53);
        FakeSteam steam(53);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "b1"}, {"b.tmp", "t2"}, {"slot.cloudredirect.tmp7", "s1"}}));
    }},
    {"odd names: all of them arrive", "pc", [] {
        FakeSteam steam(53);
        steam.Launch();
        CHECK((steam.Game() == Files{{"b", "b1"}, {"b.tmp", "t1"}, {"slot.cloudredirect.tmp7", "s1"}}));
    }},
    {"odd names: the waiting one too", "deck", [] {
        FakeSteam steam(53);
        steam.Launch();
        WaitForPublish(53);
        CHECK((CloudFiles(53) == Files{{"b", "b1"}, {"b.tmp", "t2"}, {"slot.cloudredirect.tmp7", "s1"}}));
    }},

    // 54. A snapshot is restored while something has this device's notes open: they must not
    // keep the restored save from the game.
    {"restore: uploaded", "deck", [] {
        FakeSteam steam(54);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(54);
        CHECK(GetsSnapshotOf(54, {{"a", "a1"}}));
    }},
    {"restore: a newer save can't be sent", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(54);
        steam.Launch();
        steam.beforeComplete = [] { WriteAll(WaitingList(54) / "in-the-way", "x"); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(54);
        fs::remove_all(WaitingList(54));
        CHECK(fs::exists(NoteOf(54, "outdated_copies.cloudredirect")));
    }},
    {"restore: the older one", "deck", [] {
        LocalStorage::InitApp(kAccount, 54);
        LocalMetadataStore::InitApp(kAccount, 54);
        Obstacle o = InUse(54, "outdated_copies.cloudredirect");
        o.times = 10;                                // longer than the first try takes
        PutInTheWay({o});
        std::string id;
        for (const auto& s : SaveSnapshots::List(kAccount, 54))
            if (s.files.count("a") && Hex(s.files.at("a").sha) == ShaOf("a1")) id = s.id;
        const auto restored = SaveSnapshots::Restore(kAccount, 54, id, {});
        CHECK(restored.ok && restored.warnings.empty());
        CHECK(!fs::exists(NoteOf(54, "outdated_copies.cloudredirect")));
    }},
    {"restore: the game gets it", "deck", [] {
        FakeSteam steam(54);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }},

    // 55. The clean-up that follows a publish still runs when the next save is uploaded.
    {"quick: many saves in a row", "deck", [] {
        FakeSteam steam(55);
        steam.Launch();
        for (int i = 1; i <= 12; ++i)
            steam.PlayAndQuit({{"a", i % 3 ? "a" + std::to_string(i) : "again"}});
        WaitForPublish(55);
        CHECK((CloudFiles(55) == Files{{"a", "again"}}));
    }},
    {"quick: the pc gets the last one", "pc", [] {
        FakeSteam steam(55);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "again"}}));
    }},

    // 56. A save that was deleted on one device doesn't come back from the other one's cache.
    {"gone: uploaded", "deck", [] {
        FakeSteam steam(56);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(56);
    }},
    {"gone: deleted on the pc", "pc", [] {
        FakeSteam steam(56);
        steam.Launch();
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(56);
        CHECK((CloudFiles(56) == Files{{"a", "a1"}}));
    }},
    {"gone: the deck saves something else", "deck", [] {
        FakeSteam steam(56);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(56);
        CHECK((CloudFiles(56) == Files{{"a", "a2"}}));
    }},

    // 58. The disk is full from one moment on: Steam has handed over a save, but nothing about
    // that can be written down any more.
    {"disk full: uploaded", "deck", [] {
        FakeSteam steam(58);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(58);
    }},
    {"disk full: in the middle of an upload", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(58);
        steam.Launch();
        steam.beforeComplete = [] {
            Obstacle full;
            full.file = "/cr/";
            full.reading = full.removing = false;
            PutInTheWay({full});
        };
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}});
        WaitForPublish(58);
        CHECK(steam.Syncs("b") && !CommitIsWaiting(58));
        EndHere();
    }},
    {"disk full: nobody else has saved, so it goes up now", "deck", [] {
        FakeSteam steam(58);
        steam.SignalLaunch();
        for (uint32_t operation : steam.operationsAtLaunch)      // nothing for Steam to ask about
            CHECK(operation != static_cast<uint32_t>(PendingOpsJournal::Operation::UploadInProgress) &&
                  operation != static_cast<uint32_t>(PendingOpsJournal::Operation::UploadPending));
        steam.Sync();
        WaitForPublish(58);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
        CHECK((CloudFiles(58) == Files{{"a", "a2"}, {"b", "b2"}}));
    }},
    {"disk full: once more", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(58);
        steam.Launch();
        steam.beforeComplete = [] {
            Obstacle full;
            full.file = "/cr/";
            full.reading = full.removing = false;
            PutInTheWay({full});
        };
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(58);
        EndHere();
    }},
    {"disk full: then the pc saves", "pc", [] {
        FakeSteam steam(58);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(58);
    }},
    {"disk full: the deck's is kept as a snapshot", "deck", [] {
        FakeSteam steam(58);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b2"}}));
        CHECK(HasUnsentSnapshot(58, "a", "a3"));
    }},

    // 59. The cloud is a folder on a drive that is unplugged while Steam runs: that isn't an
    // empty cloud.
    {"unplugged: uploaded", "deck", [] {
        FakeSteam steam(59);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(59);
    }},
    {"unplugged: in the middle of a game", "deck", [] {
        FakeSteam steam(59);
        steam.Launch();
        fs::rename(g_tmp / "cloud", g_tmp / "unplugged");
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(59);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK(steam.Syncs("a") && steam.Syncs("b"));
        CHECK(!fs::exists(g_tmp / "cloud"));
        fs::rename(g_tmp / "unplugged", g_tmp / "cloud");
    }},
    {"unplugged: the save arrives when it is back", "deck", [] {
        FakeSteam steam(59);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(59);
        CHECK((CloudFiles(59) == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},

    // 57. A game's very first save is published while the game is being started: between
    // looking for the list and for what versions before it left in the cloud.
    {"the pc's first save on app 57", "pc", [] {
        FakeSteam steam(57);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(57);
    }, "cloud", true},
    {"first one: started at the same time", "deck", [] {
        Cloud::beforeNumber = [] { RunDuringThis("the pc's first save on app 57"); };
        FakeSteam steam(57);
        steam.SignalLaunch();
        uint64_t cn = 0;
        CHECK((CloudFiles(57, &cn) == Files{{"a", "a1"}, {"b", "b1"}}));
        CHECK(cn == 1);
        steam.Sync();
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b1"}}));
    }},

    // 60. Steam was told of another device's save, but couldn't download it. Its own must not
    // replace that.
    {"not received: uploaded", "deck", [] {
        FakeSteam steam(60);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(60);
    }},
    {"not received: the pc saves", "pc", [] {
        FakeSteam steam(60);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(60);
    }},
    {"not received: the deck can't get it", "deck", [] {
        fs::rename(CloudBlob(60, "a", ShaOf("pc")), g_tmp / "away");
        FakeSteam steam(60);
        CHECK(!steam.Sync());
        CHECK(BeginUploadOf(60, "a") != CloudIntercept::kEResultOK);
        fs::rename(g_tmp / "away", CloudBlob(60, "a", ShaOf("pc")));
        CHECK(steam.Sync());                                  // later in the same session
        CHECK((steam.Game() == Files{{"a", "pc"}}));
    }},

    // 61. The game goes back to older saves while the clean-up after the last publish is about
    // to delete just those from the cloud.
    {"reverted: during the clean-up", "deck", [] {
        static std::mutex mtx;
        static std::condition_variable changed;
        static std::string first;                             // what it deletes first
        static bool goesOn = false;
        FakeSteam steam(61);
        steam.Launch();
        const Files old{{"a", "a-old"}, {"b", "b-old"}, {"c", "c-old"}, {"d", "d-old"}};
        steam.PlayAndQuit(old);
        WaitForPublish(61);
        Cloud::beforeRemove = [](const std::string& path) {
            std::unique_lock<std::mutex> lock(mtx);
            if (!first.empty()) return;
            first = path;
            changed.notify_all();
            changed.wait_for(lock, std::chrono::minutes(1), [] { return goesOn; });
        };
        steam.PlayAndQuit({{"a", "a-new"}, {"b", "b-new"}, {"c", "c-new"}, {"d", "d-new"}});
        std::unique_lock<std::mutex> lock(mtx);
        CHECK(changed.wait_for(lock, std::chrono::minutes(1), [] { return !first.empty(); }));
        Files back = old;
        for (const auto& [name, content] : old)
            if (first.find("/blobs/" + name + "/") != std::string::npos) back.erase(name);
        CHECK(back.size() == 3);
        lock.unlock();
        steam.PlayAndQuit(back);
        WaitForPublish(61);
        lock.lock();
        goesOn = true;
        changed.notify_all();
    }},
    {"reverted: the pc gets them", "pc", [] {
        int old = 0;
        for (const auto& [name, content] : CloudFiles(61)) {
            CHECK(content != "<missing>");
            old += content == name + "-old";
        }
        CHECK(old == 3);
        FakeSteam steam(61);
        CHECK(steam.Sync());
        CHECK(steam.Game().size() == 4);
    }},

    // 62. An upload is cut short, and there are cached copies it had nothing to do with: of a
    // save that was deleted on another device, and an older one that couldn't be replaced.
    {"not part of it: uploaded", "deck", [] {
        FakeSteam steam(62);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(62);
    }},
    {"not part of it: the pc deletes one and changes one", "pc", [] {
        FakeSteam steam(62);
        steam.Launch();
        steam.PlayAndQuit({{"c", "c2"}}, {"b"});
        WaitForPublish(62);
    }},
    {"not part of it: the deck saves", "deck", [] {
        PutInTheWay({InUse(62, "c")});
        FakeSteam steam(62);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(62);
        CHECK((CloudFiles(62) == Files{{"a", "a2"}, {"c", "c2"}}));
        CHECK(ReadAll(NoteOf(62, "b")) == "b1" && ReadAll(NoteOf(62, "c")) == "c1");
    }},
    {"not part of it: cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(62);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(62);
        EndHere();
    }},
    {"not part of it: only the upload is made up for", "deck", [] {
        FakeSteam steam(62);
        steam.Launch();
        WaitForPublish(62);
        CHECK((CloudFiles(62) == Files{{"a", "a3"}, {"c", "c2"}}));
        CHECK((steam.Game() == Files{{"a", "a3"}, {"c", "c2"}}));
    }},

    // 63. An upload that also deletes saves is cut short. They stay deleted.
    {"deletes too: uploaded", "deck", [] {
        FakeSteam steam(63);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(63);
    }},
    {"deletes too: cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(63);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a2"}}, {"b"});
        WaitForPublish(63);
        EndHere();
    }},
    {"deletes too: made up for", "deck", [] {
        FakeSteam steam(63);
        steam.Launch();
        WaitForPublish(63);
        CHECK((CloudFiles(63) == Files{{"a", "a2"}, {"c", "c1"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}, {"c", "c1"}}));
    }},
    {"deletes too: nothing but a delete, cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(63);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({}, {"c"});
        WaitForPublish(63);
        EndHere();
    }},
    {"deletes too: made up for as well", "deck", [] {
        FakeSteam steam(63);
        steam.Launch();
        WaitForPublish(63);
        CHECK((CloudFiles(63) == Files{{"a", "a2"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}}));
    }},

    // 64. A save has arrived, but the end of its upload can't be noted in the journal. The
    // next one, made without the cloud, is still the newest.
    {"no end: uploaded", "deck", [] {
        FakeSteam steam(64);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(64);
    }},
    {"no end: the pc deletes one", "pc", [] {
        FakeSteam steam(64);
        steam.Launch();
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(64);
    }},
    {"no end: the next save arrives", "deck", [] {
        FakeSteam steam(64);
        steam.Launch();
        steam.beforeComplete = [] { PutInTheWay({InUse(64, "pending_ops.")}); };
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(64);
        CHECK((CloudFiles(64) == Files{{"a", "a2"}}));
        EndHere();
    }},
    {"no end: one more, signed out", "deck", [] {
        CHECK(PendingOpsJournal::HasInterruptedUpload(kAccount, 64));
        FakeSteam steam(64);
        steam.Launch();
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 64));
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(64);
    }, kSignedOut},
    {"no end: that one arrives", "deck", [] {
        FakeSteam steam(64);
        steam.Launch();
        WaitForPublish(64);
        CHECK((steam.Game() == Files{{"a", "a3"}}));
        CHECK((CloudFiles(64) == Files{{"a", "a3"}}));
    }},

    // 65. An upload doesn't start because that can't be noted. Then there was none.
    {"not started: uploaded", "deck", [] {
        FakeSteam steam(65);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(65);
    }},
    {"not started: refused", "deck", [] {
        FakeSteam steam(65);
        steam.Launch();
        steam.beforeBatch = [] { PutInTheWay({InUse(65, "pending_ops.")}); };
        steam.PlayAndQuit({{"a", "a2"}});
        CHECK(steam.uploadRefused);
        PutInTheWay({});
        steam.beforeBatch = nullptr;
        CHECK(!PendingOpsJournal::HasInterruptedUpload(kAccount, 65));
        steam.PlayAndQuit({});
        CHECK(!steam.uploadRefused);
        WaitForPublish(65);
        CHECK((CloudFiles(65) == Files{{"a", "a2"}}));
    }},

    // 66. More files than the game may keep in the cloud, and no answer to the publish. What
    // is there is still this device's own, not another's newer save.
    {"left out: no answer", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        Cloud::goesDown = true;
        FakeSteam steam(66);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(66);
        CHECK(CommitIsWaiting(66));
    }},
    {"left out: the next save, signed out", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(66);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(66);
    }, kSignedOut},
    {"left out: that one arrives", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        CHECK((CloudFiles(66) == Files{{"a", "a1"}, {"b", "b1"}}));
        FakeSteam steam(66);
        steam.Launch();
        WaitForPublish(66);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}, {"c", "c1"}}));
        CHECK(CloudFiles(66)["a"] == "a2");
    }},
    {"left out: arrived, but the list of what is waiting stays", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(66);
        steam.Launch();
        steam.beforeComplete = [] {
            Obstacle o = InUse(66, "publish_pending.");
            o.writing = false;
            PutInTheWay({o});
        };
        steam.PlayAndQuit({{"a", "a4"}, {"b", "b4"}, {"c", "c4"}});
        WaitForPublish(66);
        CHECK(CloudFiles(66)["a"] == "a4");
        EndHere();
    }},
    {"left out: nothing waits", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        uint64_t before = 0, after = 0;
        CloudFiles(66, &before);
        FakeSteam steam(66);
        steam.Launch();
        WaitForPublish(66);
        CHECK(!CommitIsWaiting(66));
        CloudFiles(66, &after);
        CHECK(after == before && LocalStorage::GetChangeNumber(kAccount, 66) == after);
        CHECK((steam.Game() == Files{{"a", "a4"}, {"b", "b4"}, {"c", "c4"}}));
    }},

    // 67. A dropped save: its change number stays on the disk for the whole session, whatever
    // happens in there. It must not pass for the cloud's afterwards.
    {"number stays: uploaded", "deck", [] {
        FakeSteam steam(67);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(67);
    }},
    {"number stays: three saves, signed out", "deck", [] {
        FakeSteam steam(67);
        steam.Launch();
        for (const char* save : {"d1", "d2", "d3"}) steam.PlayAndQuit({{"a", save}});
        WaitForPublish(67);
    }, kSignedOut},
    {"number stays: the pc saves", "pc", [] {
        FakeSteam steam(67);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(67);
    }},
    {"number stays: the deck gets that", "deck", [] {
        PutInTheWay({InUse(67, "cn.cloudredirect")});
        FakeSteam steam(67);
        steam.Launch();
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        EndHere();
    }},
    {"number stays: the pc saves again", "pc", [] {
        FakeSteam steam(67);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(67);
    }},
    {"number stays: the deck can't replace what it hasn't seen", "deck", [] {
        FakeSteam steam(67);
        CHECK(BeginUploadOf(67, "a") != CloudIntercept::kEResultOK);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc2"}}));
    }},

    // 68. A save made without the cloud is about to be sent, but the note that it was tried
    // can't be written. If there is no answer, nobody would know later whose save that is.
    {"not tried: uploaded", "deck", [] {
        FakeSteam steam(68);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(68);
    }},
    {"not tried: signed out", "deck", [] {
        FakeSteam steam(68);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(68);
    }, kSignedOut},
    {"not tried: the note can't be written", "deck", [] {
        Cloud::goesDown = true;
        PutInTheWay({InUse(68, "publish_pending.")});
        FakeSteam steam(68);
        steam.Launch();
        WaitForPublish(68);
        EndHere();
    }},
    {"not tried: signed out again", "deck", [] {
        FakeSteam steam(68);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(68);
    }, kSignedOut},
    {"not tried: the newest arrives", "deck", [] {
        FakeSteam steam(68);
        steam.Launch();
        WaitForPublish(68);
        CHECK((steam.Game() == Files{{"a", "a3"}}));
        CHECK((CloudFiles(68) == Files{{"a", "a3"}}));
    }},

    // 69. A save that another device deletes after the update from 2.7.1 doesn't come back.
    {"updated: uploaded before", "deck", [] {
        FakeSteam steam(69);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(69);
    }},
    {"updated: from 2.7.1", "deck", [] { ForgetWhatIsInTheCloud(69); }},
    {"updated: the pc deletes one", "pc", [] {
        FakeSteam steam(69);
        steam.Launch();
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(69);
    }},
    {"updated: the deck saves", "deck", [] {
        FakeSteam steam(69);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(69);
        CHECK((CloudFiles(69) == Files{{"a", "a2"}}));
    }},

    // 70. The answer to a publish got lost, and then another device saved. That the cloud has
    // these files is noted all the same.
    {"no answer: no answer", "deck", [] {
        Cloud::goesDown = true;
        FakeSteam steam(70);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(70);
    }},
    {"no answer: the pc saves", "pc", [] {
        FakeSteam steam(70);
        steam.Launch();
        steam.PlayAndQuit({{"c", "c1"}});
        WaitForPublish(70);
    }},
    {"no answer: the deck gets that", "deck", [] {
        FakeSteam steam(70);
        steam.Launch();
        WaitForPublish(70);
        CHECK(!CommitIsWaiting(70) && steam.Game().size() == 3);
        const auto manifest = CloudStorage::LoadLocalManifest(kAccount, 70);
        CHECK(manifest.at("a").cloudCn == 2 && manifest.at("b").cloudCn == 2);
    }},

    // 71. Steam needs all of the cloud's files, but is ended before it has taken the list.
    {"list not taken: uploaded", "deck", [] {
        FakeSteam steam(71);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(71);
    }},
    {"list not taken: two saves, signed out", "deck", [] {
        FakeSteam steam(71);
        steam.Launch();
        steam.PlayAndQuit({{"a", "d1"}});
        steam.PlayAndQuit({{"a", "d2"}});
        WaitForPublish(71);
    }, kSignedOut},
    {"list not taken: the pc saves", "pc", [] {
        FakeSteam steam(71);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(71);
    }},
    {"list not taken: the deck's Steam ends", "deck", [] {
        AskOnly(71, 3);
        WaitForPublish(71);
        EndHere();
    }},
    {"list not taken: it gets it the next time", "deck", [] {
        FakeSteam steam(71);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b1"}}));
        steam.Launch();
        CHECK(!fs::exists(NoteOf(71, "outdated_copies.cloudredirect")));
    }},

    // 72. Something on this device can't be read when a snapshot is restored: it would be
    // replaced without having been kept. And a game's own temporary file is kept, too.
    {"kept first: uploaded", "deck", [] {
        FakeSteam steam(72);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(72);
        CHECK(GetsSnapshotOf(72, {{"a", "a1"}}));
    }},
    {"kept first: a newer one, signed out", "deck", [] {
        FakeSteam steam(72);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}, {"own.tmp", "t2"}});
        WaitForPublish(72);
    }, kSignedOut},
    {"kept first: not restored with an unknown change number", "deck", [] {
        PutInTheWay({Locked(72, "cn.")});
        const auto all = SaveSnapshots::List(kAccount, 72);
        CHECK(!all.empty() && !SaveSnapshots::Restore(kAccount, 72, all.front().id, {}).ok);
    }},
    {"kept first: not restored over it", "deck", [] {
        LocalStorage::InitApp(kAccount, 72);
        LocalMetadataStore::InitApp(kAccount, 72);
        std::string id;
        for (const auto& s : SaveSnapshots::List(kAccount, 72))
            if (s.files.size() == 1 && s.files.count("a") && Hex(s.files.at("a").sha) == ShaOf("a1")) id = s.id;
        PutInTheWay({Locked(72, "a")});
        CHECK(!SaveSnapshots::Restore(kAccount, 72, id, {}).ok);
        PutInTheWay({});
        CHECK((CloudFiles(72) == Files{{"a", "a1"}}));
        CHECK(SaveSnapshots::Restore(kAccount, 72, id, {}).ok);
        CHECK(GetsSnapshotOf(72, {{"a", "a2"}, {"own.tmp", "t2"}}));
    }},

    // 73. The pc saves while the deck's Steam runs: the deck gets that when the game is started
    // again, whichever of them the list before was from.
    {"the pc saves on app 73", "pc", [] {
        FakeSteam steam(73);
        steam.Launch();
        steam.PlayAndQuit({{"a", steam.Game()["a"] + "+"}});
        WaitForPublish(73);
    }, "cloud", true},
    {"meanwhile: twice", "deck", [] {
        FakeSteam steam(73);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"b", "b1"}});
        WaitForPublish(73);
        for (const char* now : {"deck+", "deck++"}) {
            RunDuringThis("the pc saves on app 73");
            steam.Launch();
            CHECK(steam.Game()["a"] == now);
        }
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(73);
        CHECK((CloudFiles(73) == Files{{"a", "deck2"}, {"b", "b1"}}));
    }},

    // 74. One save waits, and the upload of the next is cut short. The older one must not be
    // published first, by itself: it would look like another device's.
    {"older one: uploaded", "deck", [] {
        FakeSteam steam(74);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(74);
    }},
    {"older one: waits, and the next is cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(74);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(74);
        steam.beforeComplete = [] { PutInTheWay({InUse(74, "publish_pending.")}); };
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(74);
        EndHere();
    }},
    {"older one: the game is started", "deck", [] {
        FakeSteam steam(74);
        steam.Launch();
        WaitForPublish(74);
    }},
    {"older one: the newest is there", "deck", [] {
        FakeSteam steam(74);
        steam.Launch();
        WaitForPublish(74);
        CHECK((steam.Game() == Files{{"a", "a3"}}));
        CHECK((CloudFiles(74) == Files{{"a", "a3"}}));
    }},

    // 75. Which files are left out of the cloud can't be noted, and there is no answer.
    {"left out unnoted: no answer", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        Cloud::goesDown = true;
        Obstacle o = InUse(75, "publish_pending.");
        o.from = 2;
        PutInTheWay({o});
        FakeSteam steam(75);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(75);
        EndHere();
    }},
    {"left out unnoted: the next save, signed out", "deck", [] {
        FakeSteam steam(75);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(75);
    }, kSignedOut},
    {"left out unnoted: that one arrives", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(75);
        steam.Launch();
        WaitForPublish(75);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}, {"c", "c1"}}));
        CHECK(CloudFiles(75)["a"] == "a2");
    }},

    // 76. An upload that is cut short has what an earlier save of this device had, which
    // another device replaced, or deleted, since.
    {"same again: uploaded", "deck", [] {
        FakeSteam steam(76);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(76);
    }},
    {"same again: the pc changes one and deletes one", "pc", [] {
        FakeSteam steam(76);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}}, {"b"});
        WaitForPublish(76);
    }},
    {"same again: the deck gets that", "deck", [] {
        FakeSteam steam(76);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
    }},
    {"same again: the player goes back, signed out", "deck", [] {
        FakeSteam steam(76);
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        EndHere();
    }, kSignedOut},
    {"same again: and that arrives", "deck", [] {
        FakeSteam steam(76);
        steam.Launch();
        WaitForPublish(76);
        CHECK((steam.Game() == Files{{"a", "a1"}, {"b", "b1"}}));
        CHECK((CloudFiles(76) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},

    // 77. Steam asks again in the same session, without having taken the full list it needs.
    {"asks again: uploaded", "deck", [] {
        FakeSteam steam(77);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(77);
    }},
    {"asks again: two saves, signed out", "deck", [] {
        FakeSteam steam(77);
        steam.Launch();
        steam.PlayAndQuit({{"a", "d1"}, {"only-on-deck", "x"}});
        steam.PlayAndQuit({{"a", "d2"}});
        WaitForPublish(77);
    }, kSignedOut},
    {"asks again: the pc saves", "pc", [] {
        FakeSteam steam(77);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(77);
    }},
    {"asks again: and gets it again", "deck", [] {
        AskOnly(77, 3);
        FakeSteam steam(77);
        CHECK(steam.Sync());
        CHECK((steam.Game() == Files{{"a", "pc"}, {"only-on-deck", "x"}}));
        CHECK(!steam.Syncs("only-on-deck"));
        steam.PlayAndQuit({});
        WaitForPublish(77);
        CHECK((CloudFiles(77) == Files{{"a", "pc"}, {"only-on-deck", "x"}}));
    }},

    // 78. A commit that only deletes: its files don't show whose a list in the cloud is.
    {"only deletes: uploaded", "deck", [] {
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"c", "c1"}});
        WaitForPublish(78);
    }},
    {"only deletes: the deck's isn't published", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(78);
    }},
    {"only deletes: the deck saves, signed out", "deck", [] {
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(78);
    }, kSignedOut},
    {"only deletes: the pc deletes the same and saves", "pc", [] {
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}}, {"b"});
        WaitForPublish(78);
    }},
    {"only deletes: the pc's save stands", "deck", [] {
        FakeSteam steam(78);
        steam.Launch();
        WaitForPublish(78);
        CHECK((steam.Game() == Files{{"a", "pc"}, {"c", "c1"}}));
        CHECK((CloudFiles(78) == Files{{"a", "pc"}, {"c", "c1"}}));
        CHECK(HasUnsentSnapshot(78, "a", "deck"));
    }},
    {"only deletes: published without an answer", "deck", [] {
        Cloud::goesDown = true;
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({}, {"c"});
        WaitForPublish(78);
    }},
    {"only deletes: then a save, signed out", "deck", [] {
        FakeSteam steam(78);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(78);
    }, kSignedOut},
    {"only deletes: it was the deck's own", "deck", [] {
        FakeSteam steam(78);
        steam.Launch();
        WaitForPublish(78);
        CHECK((steam.Game() == Files{{"a", "deck2"}}));
        CHECK((CloudFiles(78) == Files{{"a", "deck2"}}));
    }},

    // 79. As 71, but Steam already has the number of the full list it is given.
    {"same number: uploaded", "deck", [] {
        FakeSteam steam(79);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(79);
    }},
    {"same number: an upload that can't be sent any more", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(79);
        steam.Launch();
        steam.reportsFailure = true;
        steam.beforeComplete = [] { WriteAll(WaitingList(79) / "in-the-way", "x"); };
        steam.PlayAndQuit({{"a", "a2"}, {"new", "n1"}});
        WaitForPublish(79);
        fs::remove_all(WaitingList(79));
        ForgetCachedCopy(79, "a");
        ForgetCachedCopy(79, "new");
    }},
    {"same number: Steam ends", "deck", [] {
        AskOnly(79, 1);
        EndHere();
    }},
    {"same number: the pc saves", "pc", [] {
        FakeSteam steam(79);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b2"}});
        WaitForPublish(79);
    }},
    {"same number: everything arrives after the next game", "deck", [] {
        FakeSteam steam(79);
        steam.Launch();
        steam.PlayAndQuit({});
        WaitForPublish(79);
        CHECK((CloudFiles(79) == Files{{"a", "a2"}, {"b", "b2"}, {"new", "n1"}}));
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}, {"new", "n1"}}));
    }},

    // 80. A delete is cut short, and the cloud isn't known at the next start.
    {"delete, signed out: uploaded", "deck", [] {
        FakeSteam steam(80);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(80);
    }},
    {"delete, signed out: cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(80);
        steam.Launch();
        steam.beforeComplete = [] { PutInTheWay({InUse(80, "publish_pending.")}); };
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(80);
        EndHere();
    }},
    {"delete, signed out: the next start", "deck", [] {
        FakeSteam steam(80);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a1"}}));
    }, kSignedOut},
    {"delete, signed out: it arrives", "deck", [] {
        FakeSteam steam(80);
        steam.Launch();
        WaitForPublish(80);
        CHECK((steam.Game() == Files{{"a", "a1"}}));
        CHECK((CloudFiles(80) == Files{{"a", "a1"}}));
    }},

    // 81. The Deck goes to sleep, and wakes up, after an upload that couldn't be noted.
    {"asleep: uploaded", "deck", [] {
        FakeSteam steam(81);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(81);
    }},
    {"asleep: after an upload", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(81);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(81);
        PutInTheWay({});
        PendingOpsJournal::Entry session;
        session.clientId = kClientId;
        PendingOpsJournal::RecordSuspendState(kAccount, 81, session, /*uploadsCompleted=*/true);
        PendingOpsJournal::RecordResumeState(kAccount, 81, kClientId);
        EndHere();
    }},
    {"asleep: it arrives", "deck", [] {
        FakeSteam steam(81);
        steam.Launch();
        WaitForPublish(81);
        CHECK((steam.Game() == Files{{"a", "a2"}}));
        CHECK((CloudFiles(81) == Files{{"a", "a2"}}));
    }},

    // 82. Steam gives up before it has handed over anything: nothing is waiting then, and least
    // of all what the cache still has of the save before.
    {"nothing sent: a save is dropped for another device's", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(82);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}, {"b", "old"}});
        WaitForPublish(82);
    }},
    {"nothing sent: the pc saves", "pc", [] {
        FakeSteam steam(82);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(82);
    }},
    {"nothing sent: Steam gives up", "deck", [] {
        FakeSteam steam(82);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "old"}}));
        steam.stopsAfter = 0;
        steam.PlayAndQuit({{"b", "new"}});
        WaitForPublish(82);
    }},
    {"nothing sent: nothing waits", "deck", [] {
        FakeSteam steam(82);
        steam.Launch();
        WaitForPublish(82);
        CHECK(!CommitIsWaiting(82));
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "new"}}));
        steam.PlayAndQuit({});
        WaitForPublish(82);
        CHECK((CloudFiles(82) == Files{{"a", "pc"}, {"b", "new"}}));
    }},

    // 83. The full list that Steam needs is given in the check before an upload. With that it is
    // taken.
    {"list and upload: uploaded", "deck", [] {
        FakeSteam steam(173);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}, {"d", "d1"}});
        WaitForPublish(173);
    }},
    {"list and upload: the deck saves, signed out", "deck", [] {
        FakeSteam steam(173);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(173);
    }, kSignedOut},
    {"list and upload: the pc saves", "pc", [] {
        FakeSteam steam(173);
        steam.Launch();
        steam.PlayAndQuit({{"c", "c1"}});
        WaitForPublish(173);
    }},
    {"list and upload: the deck is online again at the end of the game", "deck", [] {
        Cloud::unreachable = true;
        FakeSteam steam(173);
        steam.Launch();
        Cloud::unreachable = false;
        steam.PlayAndQuit({{"d", "d2"}});
        WaitForPublish(173);
        CHECK(!steam.uploadRefused);
        CHECK(fs::exists(NoteOf(173, "manifest.3.cloudredirect")));
    }},
    {"list and upload: the pc deletes one", "pc", [] {
        FakeSteam steam(173);
        steam.Launch();
        steam.PlayAndQuit({}, {"b"});
        WaitForPublish(173);
        CHECK(!CloudFiles(173).count("b"));
    }},
    {"list and upload: the deck plays", "deck", [] {
        FakeSteam steam(173);
        steam.Launch();
        CHECK(!steam.Game().count("b"));
        steam.PlayAndQuit({{"a", "a5"}});
        WaitForPublish(173);
        CHECK(!CloudFiles(173).count("b"));
    }},

    // 84. A save whose own upload still waits is deleted, and that is cut short.
    {"deletes what waits: uploaded", "deck", [] {
        FakeSteam steam(174);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(174);
    }},
    {"deletes what waits: a new one waits", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(174);
        steam.Launch();
        steam.PlayAndQuit({{"x", "x1"}});
        WaitForPublish(174);
        CHECK(CommitIsWaiting(174));
    }},
    {"deletes what waits: deleted, cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(174);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a2"}}, {"x"});
        WaitForPublish(174);
        std::_Exit(kKilled);
    }},
    {"deletes what waits: stays deleted", "deck", [] {
        FakeSteam steam(174);
        steam.Launch();
        WaitForPublish(174);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK((CloudFiles(174) == Files{{"a", "a2"}, {"b", "b1"}}));
        CHECK(!CloudFiles(174).count("x"));
    }},

    // 85. Steam ends before it is noted that a save has arrived, then another device saves while
    // the journal is in use, and this one goes on signed out.
    {"ended before noted: uploaded", "deck", [] {
        FakeSteam steam(175);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(175);
    }},
    {"ended before noted: Steam ends before it is noted that the save has arrived", "deck", [] {
        FakeSteam steam(175);
        steam.Launch();
        Obstacle o = InUse(175, "manifest.2.");
        o.kills = true;
        PutInTheWay({o});
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(175);
        CHECK(!"killed");
    }},
    {"ended before noted: the pc saves", "pc", [] {
        FakeSteam steam(175);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(175);
    }},
    {"ended before noted: the deck gets that, its journal is in use", "deck", [] {
        PutInTheWay({InUse(175, "pending_ops.")});
        FakeSteam steam(175);
        steam.Launch();
        WaitForPublish(175);
        CHECK((steam.Game() == Files{{"a", "pc"}, {"b", "b1"}}));
        std::_Exit(g_failures ? 1 : kKilled);
    }},
    {"ended before noted: the deck saves, signed out", "deck", [] {
        FakeSteam steam(175);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a5"}});
        WaitForPublish(175);
    }, kSignedOut},
    {"ended before noted: the newest arrives", "deck", [] {
        FakeSteam steam(175);
        steam.Launch();
        WaitForPublish(175);
        CHECK((steam.Game() == Files{{"a", "a5"}, {"b", "b1"}}));
        CHECK((CloudFiles(175) == Files{{"a", "a5"}, {"b", "b1"}}));
    }},

    // 86. A commit with nothing but a file that is left out, and then another device saves.
    {"one too many: uploaded", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(176);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(176);
    }},
    {"one too many: one too many, and the list isn't taken", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        Cloud::refusesState = true;
        FakeSteam steam(176);
        steam.Launch();
        steam.PlayAndQuit({{"z", "z1"}});
        WaitForPublish(176);
        CHECK(CommitIsWaiting(176));
    }},
    {"one too many: the pc saves", "pc", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(176);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(176);
    }},
    {"one too many: the deck saves, signed out", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(176);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(176);
    }, kSignedOut},
    {"one too many: the pc's save stands", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(176);
        steam.Launch();
        WaitForPublish(176);
        CHECK(CloudFiles(176)["a"] == "pc");
        CHECK(steam.Game()["a"] == "pc" || steam.conflict);
    }},

    // 87. A dropped save is taken back while a file is in use for a moment. By the next time,
    // Steam has long had the other device's.
    {"taken back once: uploaded", "deck", [] {
        FakeSteam steam(177);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(177);
    }},
    {"taken back once: the deck saves, signed out", "deck", [] {
        FakeSteam steam(177);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(177);
    }, kSignedOut},
    {"taken back once: the pc saves twice", "pc", [] {
        FakeSteam steam(177);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc1"}});
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(177);
    }},
    {"taken back once: the deck gets that, a file is in use for a moment", "deck", [] {
        PutInTheWay({InUse(177, "cn.cloudredirect")});
        FakeSteam steam(177);
        CHECK(steam.Sync());
        PutInTheWay({});
        WaitForPublish(177);
        CHECK((steam.Game() == Files{{"a", "pc2"}, {"b", "b1"}}));
    }},
    {"taken back once: the deck goes on from there, signed out", "deck", [] {
        FakeSteam steam(177);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"a", "a5"}});
        WaitForPublish(177);
    }, kSignedOut},
    {"taken back once: the newest arrives", "deck", [] {
        FakeSteam steam(177);
        steam.Launch();
        WaitForPublish(177);
        CHECK((steam.Game() == Files{{"a", "a5"}, {"b", "b1"}}));
        CHECK((CloudFiles(177) == Files{{"a", "a5"}, {"b", "b1"}}));
    }},

    // 88. The same with another file.
    {"taken back once, too: uploaded", "deck", [] {
        FakeSteam steam(180);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(180);
    }},
    {"taken back once, too: the deck saves, signed out", "deck", [] {
        FakeSteam steam(180);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(180);
    }, kSignedOut},
    {"taken back once, too: the pc saves twice", "pc", [] {
        FakeSteam steam(180);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc1"}});
        steam.PlayAndQuit({{"a", "pc2"}});
        WaitForPublish(180);
    }},
    {"taken back once, too: the deck gets that, a file is in use for a moment", "deck", [] {
        PutInTheWay({InUse(180, "manifest.cloudredirect")});
        FakeSteam steam(180);
        CHECK(steam.Sync());
        PutInTheWay({});
        WaitForPublish(180);
        CHECK((steam.Game() == Files{{"a", "pc2"}, {"b", "b1"}}));
    }},
    {"taken back once, too: the deck goes on from there, signed out", "deck", [] {
        FakeSteam steam(180);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc2"}, {"b", "b1"}}));
        steam.PlayAndQuit({{"a", "a5"}});
        WaitForPublish(180);
    }, kSignedOut},
    {"taken back once, too: the newest arrives", "deck", [] {
        FakeSteam steam(180);
        steam.Launch();
        WaitForPublish(180);
        CHECK((steam.Game() == Files{{"a", "a5"}, {"b", "b1"}}));
        CHECK((CloudFiles(180) == Files{{"a", "a5"}, {"b", "b1"}}));
    }},

    // 89. One save waits, and the list of the next can't be written, but Steam goes on.
    {"list not written: uploaded", "deck", [] {
        FakeSteam steam(181);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(181);
    }},
    {"list not written: one waits", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(181);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(181);
        CHECK(CommitIsWaiting(181));
    }},
    {"list not written: the next one's list can't be written", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(181);
        steam.Launch();
        steam.beforeComplete = [] { PutInTheWay({InUse(181, "publish_pending.")}); };
        steam.PlayAndQuit({{"a", "a3"}});
        PutInTheWay({});
        WaitForPublish(181);
    }},
    {"list not written: the cloud works", "deck", [] {
        FakeSteam steam(181);
        steam.Launch();
        WaitForPublish(181);
        CHECK(steam.Game()["a"] == "a3");
    }},
    {"list not written: the next day", "deck", [] {
        FakeSteam steam(181);
        steam.Launch();
        WaitForPublish(181);
        CHECK(steam.Game()["a"] == "a3");
        CHECK(CloudFiles(181)["a"] == "a3");
    }},

    // 90. The same, and Steam ends.
    {"list not written, and ended: uploaded", "deck", [] {
        FakeSteam steam(182);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(182);
    }},
    {"list not written, and ended: one waits", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(182);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(182);
        CHECK(CommitIsWaiting(182));
    }},
    {"list not written, and ended: the next one's list can't be written", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(182);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(182);
        std::_Exit(kKilled);
    }},
    {"list not written, and ended: the cloud works", "deck", [] {
        FakeSteam steam(182);
        steam.Launch();
        WaitForPublish(182);
        CHECK(steam.Game()["a"] == "a3");
    }},
    {"list not written, and ended: the next day", "deck", [] {
        FakeSteam steam(182);
        steam.Launch();
        WaitForPublish(182);
        CHECK(steam.Game()["a"] == "a3");
        CHECK(CloudFiles(182)["a"] == "a3");
    }},

    // 91. As above, but the cloud takes it even later.
    {"deletes what waits, too: uploaded", "deck", [] {
        FakeSteam steam(183);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(183);
    }},
    {"deletes what waits, too: a new one waits", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(183);
        steam.Launch();
        steam.PlayAndQuit({{"x", "x1"}});
        WaitForPublish(183);
    }},
    {"deletes what waits, too: deleted, cut short", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(183);
        steam.Launch();
        steam.beforeComplete = FillTheDisk;
        steam.PlayAndQuit({{"a", "a2"}}, {"x"});
        WaitForPublish(183);
        std::_Exit(kKilled);
    }},
    {"deletes what waits, too: the cloud still doesn't take it", "deck", [] {
        Cloud::refusesState = true;
        FakeSteam steam(183);
        steam.Launch();
        WaitForPublish(183);
    }},
    {"deletes what waits, too: stays deleted", "deck", [] {
        FakeSteam steam(183);
        steam.Launch();
        WaitForPublish(183);
        CHECK((CloudFiles(183) == Files{{"a", "a2"}, {"b", "b1"}}));
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b1"}}));
    }},

    // 92. A file is left out of the cloud, and Steam still has an earlier number.
    {"left out, not deleted: uploaded", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(187);
        steam.Launch();
        steam.PlayAndQuit({{"b", "b1"}, {"c", "c1"}});
        WaitForPublish(187);
    }},
    {"left out, not deleted: one too many", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(187);
        steam.Launch();
        steam.reportsFailure = true;
        steam.PlayAndQuit({{"a", "a1"}, {"c", "c2"}});
        WaitForPublish(187);
        CHECK((CloudFiles(187) == Files{{"a", "a1"}, {"b", "b1"}}));
    }},
    {"left out, not deleted: the player still has it", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(187);
        steam.Launch();
        CHECK(steam.Game()["c"] == "c2");
    }},

    // 93. As above, but there is only one save.
    {"one too many, and launched: uploaded", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(188);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(188);
    }},
    {"one too many, and launched: one too many, and the list isn't taken", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        Cloud::refusesState = true;
        FakeSteam steam(188);
        steam.Launch();
        steam.PlayAndQuit({{"z", "z1"}});
        WaitForPublish(188);
    }},
    {"one too many, and launched: the pc saves", "pc", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(188);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(188);
    }},
    {"one too many, and launched: the deck launches", "deck", [] {
        SteamKvInjector::maxFiles = 2;
        FakeSteam steam(188);
        steam.Launch();
        CHECK(steam.Game()["a"] == "pc");
    }},

    // 94. The disk is full from the middle of an upload on, the game is started again, and then
    // Steam is.
    {"full for a while: uploaded", "deck", [] {
        FakeSteam steam(189);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}, {"b", "b1"}});
        WaitForPublish(189);
    }},
    {"full for a while: the disk is full", "deck", [] {
        FakeSteam steam(189);
        steam.Launch();
        WaitForPublish(189);
        Obstacle full;
        full.file = "/storage/" + std::to_string(kAccount) + "/189/";
        full.reading = full.removing = false;
        full.from = 2;                               // only the start of the upload can be noted
        steam.beforeBatch = [full] { PutInTheWay({full}); };
        steam.PlayAndQuit({{"a", "a2"}, {"b", "b2"}});
        WaitForPublish(189);
        steam.beforeBatch = nullptr;
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}));
    }},
    {"full for a while: the next day", "deck", [] {
        FakeSteam steam(189);
        steam.Launch();
        WaitForPublish(189);
        CHECK((steam.Game() == Files{{"a", "a2"}, {"b", "b2"}}) || steam.conflict);
    }},

    // 95. A save from another device was changed here, but that couldn't be uploaded yet. Signed
    // out, nothing must make Steam forget this file: it would take the cloud's version later.
    {"not forgotten: the pc saves", "pc", [] {
        FakeSteam steam(95);
        steam.Launch();
        steam.PlayAndQuit({{"b", "pc"}});
        WaitForPublish(95);
    }},
    {"not forgotten: the deck saves something else", "deck", [] {
        FakeSteam steam(95);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(95);
    }},
    {"not forgotten: and changes the pc's, but can't sync", "deck", [] {
        PutInTheWay({Locked(95, "root_token.")});
        FakeSteam steam(95);
        steam.uploadsWithoutList = false;
        steam.PlayAndQuit({{"b", "newer"}});
        EndHere();
    }},
    {"not forgotten: signed out", "deck", [] {
        FakeSteam steam(95);
        steam.Launch();
        CHECK(steam.Syncs("a") && steam.Syncs("b"));
    }, kSignedOut},
    {"not forgotten: it arrives", "deck", [] {
        FakeSteam steam(95);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "deck"}, {"b", "newer"}}));
        steam.PlayAndQuit({});
        WaitForPublish(95);
        CHECK((CloudFiles(95) == Files{{"a", "deck"}, {"b", "newer"}}));
    }},

    // 96. This device's save is dropped for another's that has the same number. Then the
    // player goes on signed out: that is based on the other device's.
    {"same number twice: the deck's isn't sent", "deck", [] {
        Cloud::refusesUploads = true;
        FakeSteam steam(96);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(96);
    }},
    {"same number twice: the pc saves", "pc", [] {
        FakeSteam steam(96);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(96);
    }},
    {"same number twice: the deck gets that", "deck", [] {
        FakeSteam steam(96);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
    }},
    {"same number twice: and goes on, signed out", "deck", [] {
        FakeSteam steam(96);
        steam.Launch();
        steam.PlayAndQuit({{"a", "deck2"}});
        WaitForPublish(96);
    }, kSignedOut},
    {"same number twice: that arrives", "deck", [] {
        FakeSteam steam(96);
        steam.Launch();
        WaitForPublish(96);
        CHECK((steam.Game() == Files{{"a", "deck2"}}));
        CHECK((CloudFiles(96) == Files{{"a", "deck2"}}));
    }},

    // 97. An upload failed, its list can't be written for as long as Steam runs, and another
    // device saves. The player's save isn't replaced before there is a snapshot of it.
    {"the pc saves on app 97", "pc", [] {
        FakeSteam steam(97);
        steam.Launch();
        steam.PlayAndQuit({{"a", "pc"}});
        WaitForPublish(97);
    }, "cloud", true},
    {"no snapshot yet: not replaced", "deck", [] {
        FakeSteam steam(97);
        steam.Launch();
        steam.reportsFailure = true;
        steam.beforeComplete = [] {
            PutInTheWay({InUse(97, "publish_pending.")});
            Cloud::refusesUploads = true;
        };
        steam.PlayAndQuit({{"a", "deck"}});
        WaitForPublish(97);
        Cloud::refusesUploads = false;
        RunDuringThis("the pc saves on app 97");
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "deck"}}));
        EndHere();
    }},
    {"no snapshot yet: then it is replaced", "deck", [] {
        FakeSteam steam(97);
        steam.Launch();
        CHECK((steam.Game() == Files{{"a", "pc"}}));
        CHECK(HasUnsentSnapshot(97, "a", "deck"));
    }},

    // 98. A save arrives, but its change number can't be written down, and Steam doesn't have it
    // either. The next save, made signed out, is based on that all the same.
    {"number not saved: uploaded", "deck", [] {
        FakeSteam steam(98);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a1"}});
        WaitForPublish(98);
    }},
    {"number not saved: the next one arrives", "deck", [] {
        FakeSteam steam(98);
        steam.Launch();
        PutInTheWay({InUse(98, "cn.cloudredirect")});
        steam.reportsFailure = true;
        steam.PlayAndQuit({{"a", "a2"}});
        WaitForPublish(98);
        CHECK((CloudFiles(98) == Files{{"a", "a2"}}));
        EndHere();
    }},
    {"number not saved: signed out", "deck", [] {
        FakeSteam steam(98);
        steam.Launch();
        steam.PlayAndQuit({{"a", "a3"}});
        WaitForPublish(98);
    }, kSignedOut},
    {"number not saved: the newest arrives", "deck", [] {
        FakeSteam steam(98);
        steam.Launch();
        WaitForPublish(98);
        CHECK((steam.Game() == Files{{"a", "a3"}}));
        CHECK((CloudFiles(98) == Files{{"a", "a3"}}));
    }},
    };
    return sessions;
}

int StartSession(const fs::path& folder, size_t index, const fs::path& log = {}) {
    return RunAgain("--session \"" + FileUtil::PathToUtf8(folder) + "\" " + std::to_string(index), log);
}

void RunDuringThis(const std::string& name) {
    for (size_t i = 0; i < Sessions().size(); ++i)
        if (Sessions()[i].name == name) { CHECK(StartSession(g_tmp, i) == 0); return; }
    CHECK(!"no such session");
}

int RunSession(size_t index) {
    const Session& session = Sessions()[index];
    return RunSteamSession(session.device, session.cloud, session.run);
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_self = argv[0];
    if (argc == 4 && std::string(argv[1]) == "--session") {
        g_tmp = FileUtil::Utf8ToPath(argv[2]);
        return RunSession(static_cast<size_t>(std::atoi(argv[3])));
    }
    g_tmp = NewTemporaryFolder("cr-failed-upload");
    // One scenario only, with its log: failed_upload_recovery_tests "same session"
    const std::string only = argc == 2 ? argv[1] : "";
    // Scenarios share nothing and run side by side; a scenario's sessions run in order.
    std::map<std::string, std::vector<size_t>> scenarios;   // by the part before the colon
    for (size_t i = 0; i < Sessions().size(); ++i) {
        const std::string scenario = Sessions()[i].name.substr(0, Sessions()[i].name.find(':'));
        if (Sessions()[i].onlyDuringAnother || (!only.empty() && scenario != only)) continue;
        scenarios[scenario].push_back(i);
    }
    std::mutex scenariosMtx;
    int failed = 0;
    const auto work = [&] {
        for (;;) {
            std::unique_lock<std::mutex> lock(scenariosMtx);
            if (scenarios.empty()) return;
            const auto [name, sessions] = *scenarios.begin();
            scenarios.erase(scenarios.begin());
            lock.unlock();
            const fs::path folder = g_tmp / std::to_string(sessions.front());
            fs::create_directories(folder);
            std::vector<std::string> failures;
            for (size_t i : sessions)
                if (!EndedWell(StartSession(folder, i, folder / "log.txt")))
                    failures.push_back(Sessions()[i].name);
            if (failures.empty() && only.empty()) continue;
            lock.lock();
            std::printf("%s\n%s\n", ReadAll(folder / "cr.log").c_str(),
                        ReadAll(folder / "log.txt").c_str());
            for (const auto& f : failures) std::printf("  in session: %s\n", f.c_str());
            failed += static_cast<int>(failures.size());
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) workers.emplace_back(work);
    for (auto& worker : workers) worker.join();
    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    if (failed) {
        std::printf("failed_upload_recovery_tests: %d session(s) failed\n", failed);
        return 1;
    }
    std::printf("failed_upload_recovery_tests passed (%zu sessions)\n", Sessions().size());
    return 0;
}
