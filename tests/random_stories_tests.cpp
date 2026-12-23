// Two devices share a cloud, and things go wrong: the cloud refuses uploads or can't be
// reached, something has one of CloudRedirect's files open just when it needs it, Steam is
// killed at any moment. Then all is well again and both devices are used a few more times.
//
// The stories are random, but the same for a given number. A judge that knows nothing of
// CloudRedirect goes through what happened (history.txt) and demands that
//  - Steam never replaces or deletes a save that is neither in the cloud nor in a snapshot;
//  - nobody gets an older version of a save back, on a device or in the cloud, unless another
//    device has saved in the meantime;
//  - an upload never replaces a version that its device didn't have, unless the player chose so;
//  - in the end both devices and the cloud have the same saves, and nothing is still waiting.
//
// random_stories_tests                 the usual number of stories
// random_stories_tests <from> <count>  others
// random_stories_tests <number>        a single one, with its history and log
#include "simulated_steam.h"

namespace {

constexpr uint32_t kApp = 1;

// The same numbers on every system, unlike the distributions of <random>.
class Random {
public:
    explicit Random(uint64_t seed) : state_(seed * 0x9E3779B97F4A7C15ull) {}
    uint64_t Next() {
        uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    int Below(int n) { return static_cast<int>(Next() % static_cast<uint64_t>(n)); }
    int From(int least, int most) { return least + Below(most - least + 1); }
    bool Percent(int p) { return Below(100) < p; }
    template <typename T> T Of(const std::vector<T>& choices) {
        return choices[static_cast<size_t>(Below(static_cast<int>(choices.size())))];
    }
private:
    uint64_t state_;
};

// ── The stories ────────────────────────────────────────────────────────────

enum class Trouble { None, RefusesUploads, RefusesNext, RefusesList, Unreachable, LosesAnswer, GoesDown };

struct Act {
    enum What { Launches, Plays, Waits, CloudChanges, OtherDevice } what = Launches;
    Files writes;
    std::vector<std::string> deletes;
    size_t stopsAfter = SIZE_MAX;
    bool reportsFailure = false;
    Trouble trouble = Trouble::None, troubleBeforeEnd = Trouble::None;
    bool troubleChanges = false;               // just before the upload is completed
    int other = -1;                            // a session of the other device: during this one,
    int otherDuringUpload = 0;                 // 1: before the upload, 2: before it is completed
};

struct StorySession {
    std::string device;
    std::string cloud = "cloud";
    FakeSteam::Player player = FakeSteam::Player::TakesTheCloudOnes;
    bool uploadsWithoutList = false;
    bool slowCloud = false;                    // and Steam doesn't wait long
    std::vector<Act> acts;
    std::vector<Obstacle> obstacles;
    bool duringAnother = false;
};

const std::vector<std::string>& Notes() {
    static const std::vector<std::string> notes = {
        "/publish_pending.cloudredirect", "/outdated_copies.cloudredirect", "/cn.cloudredirect",
        "/manifest.cloudredirect", "/manifest.", "/pending_ops.cloudredirect",
        "/file_tokens.cloudredirect", "/root_token.cloudredirect"};
    return notes;
}

Obstacle RandomObstacle(Random& random) {
    Obstacle o;
    if (random.Percent(30)) {
        (random.Percent(50) ? o.kills : o.cutsPower) = true;
        o.from = random.From(1, random.Percent(50) ? 25 : 90);
        o.reading = random.Percent(30);
        return o;
    }
    const std::string storage = "/storage/" + std::to_string(kAccount) + "/" + std::to_string(kApp);
    const int which = random.Below(100);
    if (which < 60) o.file = storage + random.Of(Notes());
    else if (which < 80) o.file = storage + random.Of<std::string>({"/a", "/b", "/c"});
    else if (which < 85) o.file = "/snapshots/";
    else if (which < 90) o.file = random.Of<std::string>({"/state.cloudredirect", "/blobs/"});
    else if (which < 95) o.file = storage;
    const int how = random.Below(10);
    if (how < 5) o.reading = false;                        // most programs let others read
    else if (how == 5) o.writing = o.removing = false;
    o.from = random.From(1, random.Percent(60) ? 3 : 12);
    o.times = random.Percent(50) ? 0 : random.From(1, 20);
    return o;
}

Trouble RandomTrouble(Random& random) {
    return static_cast<Trouble>(random.From(1, 6));
}

// For the history.
std::string Told(Trouble trouble) {
    static const char* const names[] = {"works again", "refuses uploads", "refuses the next two uploads",
        "refuses the list", "can't be reached", "loses the answer", "goes down after the list"};
    return std::string("the cloud ") + names[static_cast<int>(trouble)];
}
std::string Told(const Obstacle& o) {
    std::string what;
    if (o.reading) what += " reading";
    if (o.writing) what += " writing";
    if (o.removing) what += " removing";
    const bool ends = o.kills || o.cutsPower;
    return (o.kills ? "killed at" : o.cutsPower ? "power cut at" : "in the way of") + what + " '" + o.file +
           "', attempts from " + std::to_string(o.from) +
           (ends ? "" : o.times ? ", " + std::to_string(o.times) + " times" : ", for good");
}
std::string Told(const Act& act) {
    std::string text;
    switch (act.what) {
        case Act::Launches: return "launches the game";
        case Act::Waits: return "waits for the publish";
        case Act::CloudChanges: return Told(act.trouble);
        case Act::OtherDevice: return "the other device's session";
        case Act::Plays: break;
    }
    text = "plays:";
    for (const auto& [name, content] : act.writes) text += " " + name + "=" + content;
    for (const auto& name : act.deletes) text += " deletes " + name;
    if (act.stopsAfter != SIZE_MAX) text += ", Steam stops after " + std::to_string(act.stopsAfter);
    if (act.reportsFailure) text += ", Steam reports a failure";
    if (act.otherDuringUpload)
        text += std::string(", other device's session before the ") + (act.otherDuringUpload == 1 ? "upload" : "end");
    if (act.troubleChanges) text += ", before the end " + Told(act.troubleBeforeEnd);
    return text;
}

struct Story {
    std::vector<StorySession> sessions;       // those of duringAnother come after all others

    explicit Story(uint64_t number) {
        Random random(number);
        const bool hard = number % 4 == 0;   // more often signed out, and with more in the way
        int saves = 0;
        const auto play = [&](const std::string& device) {
            Act act;
            act.what = Act::Plays;
            for (const char* name : {"a", "b", "c"}) {
                const int does = random.Below(100);
                if (does < 45) act.writes[name] = device + std::to_string(++saves);
                else if (does < 55) act.deletes.push_back(name);
            }
            if (random.Percent(8)) act.stopsAfter = static_cast<size_t>(random.Below(3));
            act.reportsFailure = random.Percent(5);
            return act;
        };
        const auto session = [&](const std::string& device, bool duringAnother) {
            StorySession s;
            s.device = device;
            s.duringAnother = duringAnother;
            if (random.Percent(hard ? 40 : 12)) s.cloud = kSignedOut;
            if (random.Percent(30)) s.player = FakeSteam::Player::KeepsOwn;
            s.uploadsWithoutList = random.Percent(20);
            s.slowCloud = random.Percent(4);
            if (random.Percent(25)) {
                Act act;
                act.what = Act::CloudChanges;
                act.trouble = RandomTrouble(random);
                s.acts.push_back(act);
            }
            for (int round = random.Percent(25) ? 2 : 1; round > 0; --round) {
                if (random.Percent(95)) s.acts.push_back({});
                if (random.Percent(15)) s.acts.push_back(Act{Act::Waits});
                if (random.Percent(25)) {
                    Act act;
                    act.what = Act::CloudChanges;
                    act.trouble = random.Percent(60) ? RandomTrouble(random) : Trouble::None;
                    s.acts.push_back(act);
                }
                if (random.Percent(85)) {
                    Act act = play(device);
                    act.troubleChanges = random.Percent(15);
                    if (act.troubleChanges && random.Percent(70)) act.troubleBeforeEnd = RandomTrouble(random);
                    s.acts.push_back(act);
                }
                if (random.Percent(round > 1 ? 50 : 70)) s.acts.push_back(Act{Act::Waits});
            }
            return s;
        };
        std::vector<StorySession> nested;
        for (int i = random.From(3, 7); i > 0; --i) {
            sessions.push_back(session(random.Percent(60) ? "deck" : "pc", false));
            StorySession& s = sessions.back();
            if (!random.Percent(10)) continue;
            Act act;
            act.what = Act::OtherDevice;
            act.other = static_cast<int>(nested.size());
            nested.push_back(session(s.device == "deck" ? "pc" : "deck", true));
            const size_t where = static_cast<size_t>(random.Below(static_cast<int>(s.acts.size()) + 1));
            if (where < s.acts.size() && s.acts[where].what == Act::Plays && random.Percent(70)) {
                s.acts[where].other = act.other;
                s.acts[where].otherDuringUpload = random.From(1, 2);
            } else {
                s.acts.insert(s.acts.begin() + static_cast<long>(where), act);
            }
        }
        const int faults = hard ? random.From(1, 3) : random.Percent(10) ? 0 : random.Percent(70) ? 1 : 2;
        for (int i = 0; i < faults; ++i)
            sessions[static_cast<size_t>(random.Below(static_cast<int>(sessions.size())))]
                .obstacles.push_back(RandomObstacle(random));
        // To find out what a problem depends on: the same stories without some of the trouble.
        const std::string without = std::getenv("CR_STORIES_WITHOUT") ? std::getenv("CR_STORIES_WITHOUT") : "";
        for (auto* part : {&sessions, &nested}) {
            for (auto& s : *part) {
                if (without.find("obstacles") != std::string::npos) s.obstacles.clear();
                if (without.find("cloud") != std::string::npos) {
                    s.cloud = "cloud";
                    s.slowCloud = false;
                    for (auto& act : s.acts) act.trouble = act.troubleBeforeEnd = Trouble::None;
                }
                for (auto& act : s.acts) {
                    if (without.find("deletes") != std::string::npos) act.deletes.clear();
                    if (without.find("nesting") != std::string::npos && act.other >= 0) {
                        act.other = -1;
                        act.otherDuringUpload = 0;
                        if (act.what == Act::OtherDevice) act.what = Act::Waits;
                    }
                }
            }
        }
        // All is well again.
        for (int i = 0; i < 6; ++i) {
            StorySession s;
            s.device = i % 2 ? "pc" : "deck";
            Act nothing;
            nothing.what = Act::Plays;
            s.acts = {Act{}, nothing, Act{Act::Waits}};
            sessions.push_back(s);
        }
        for (auto& s : sessions)
            for (auto& act : s.acts)
                if (act.other >= 0) act.other += static_cast<int>(sessions.size());
        sessions.insert(sessions.end(), nested.begin(), nested.end());
    }
};

// ── What happened ──────────────────────────────────────────────────────────

// One line per event: what, device, and the rest; separated by tabs. "-": no such file.
struct Historian : Watcher {
    static void NoteIn(const fs::path& folder, const std::string& what, const std::string& device,
                       const std::vector<std::string>& details) {
        std::string line = what + "\t" + device;
        for (const auto& d : details) line += "\t" + d;
        static std::mutex mtx;
        std::lock_guard<std::mutex> lock(mtx);
        std::ofstream(folder / "history.txt", std::ios::binary | std::ios::app) << line + "\n" << std::flush;
    }
    static void Note(const std::string& what, const std::vector<std::string>& details) {
        NoteIn(g_tmp, what, g_device.filename().string(), details);
    }
    static std::string Or(const std::optional<std::string>& content) { return content.value_or("-"); }

    void Played(const std::string& name, const std::optional<std::string>& before,
                const std::optional<std::string>& now) override {
        Note("played", {name, Or(before), Or(now)});
    }
    void Replaced(uint32_t app, const std::string& name, const std::optional<std::string>& before,
                  const std::optional<std::string>& now, bool playerChose) override {
        Note("replaced", {name, Or(before), Or(now), playerChose ? "chosen" : "not asked",
                          before && InSnapshot(app, name, *before) ? "in a snapshot" : "no snapshot"});
    }
    void Synced(uint64_t cn) override {
        const bool withCloud = g_cloud != kSignedOut && !Cloud::unreachable;
        Note(withCloud ? "synced" : "synced without the cloud", {std::to_string(cn)});
    }
    void KeptOwn() override { Note("keeps own", {}); }
    void Published(const std::string& list) override {
        const auto root = Json::Parse(list);
        std::vector<std::string> details = {std::to_string(root["cn"].integer())};
        for (const auto& [name, file] : root["files"].objVal) details.push_back(name + "=" + file["sha"].str());
        std::sort(details.begin() + 1, details.end());
        Note("published", details);
    }
    static bool InSnapshot(uint32_t app, const std::string& name, const std::string& content) {
        t_unhindered = true;
        bool found = false;
        std::vector<uint8_t> kept;
        for (const auto& s : SaveSnapshots::List(kAccount, app)) {
            const auto it = s.files.find(name);
            found |= it != s.files.end() && Hex(it->second.sha) == ShaOf(content) &&
                     SaveSnapshots::ReadObject(kAccount, app, it->second.sha, kept);
        }
        t_unhindered = false;
        return found;
    }
};
Historian& TheHistorian() {
    static Historian& historian = *new Historian;   // publishing threads may outlive main()
    return historian;
}

void SetTrouble(Trouble trouble) {
    Cloud::refusesUploads = trouble == Trouble::RefusesUploads;
    Cloud::refuseNext = trouble == Trouble::RefusesNext ? 2 : 0;
    Cloud::refusesState = trouble == Trouble::RefusesList;
    Cloud::unreachable = trouble == Trouble::Unreachable;
    Cloud::losesAnswer = trouble == Trouble::LosesAnswer;
    Cloud::goesDown = trouble == Trouble::GoesDown;
}

void StartStorySession(uint64_t story, int index, const fs::path& folder, const fs::path& log = {}) {
    const int result = RunAgain("--session " + std::to_string(story) + " " + std::to_string(index) +
                                    " \"" + FileUtil::PathToUtf8(folder) + "\"", log);
    if (!EndedWell(result))
        Historian::NoteIn(folder, "broke", "?", {"session " + std::to_string(index), "result " + std::to_string(result)});
}

int RunStorySession(uint64_t number, int index) {
    const Story story(number);
    const StorySession& session = story.sessions[static_cast<size_t>(index)];
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::minutes(3));
        std::printf("this session doesn't end\n");
        std::_Exit(3);
    }).detach();
    return RunSteamSession(session.device, session.cloud, [&] {
        g_watcher = &TheHistorian();
        std::vector<std::string> start = {"session " + std::to_string(index), session.cloud};
        if (session.player == FakeSteam::Player::KeepsOwn) start.push_back("player keeps own saves");
        if (session.slowCloud) {
            start.push_back("the cloud is slow");
            Cloud::takesMs = 80;
            g_steamWaits = std::chrono::milliseconds(1500);
        }
        for (const auto& o : session.obstacles) start.push_back(Told(o));
        TheHistorian().Note("starts", start);
        PutInTheWay(session.obstacles);
        FakeSteam steam(kApp);
        steam.onConflict = session.player;
        steam.uploadsWithoutList = session.uploadsWithoutList;
        const auto otherDevice = [&](int other) {
            // Two devices that write the list in the same instant can overwrite each other's:
            // simple cloud drives can't prevent that.
            WaitForPublish(kApp);
            CloudStorage::SetOrphanMinAgeForTesting(3600);   // it can't know of the other's uploads
            Happening another;                    // this session doesn't end in the middle of it
            StartStorySession(number, other, g_tmp);
        };
        for (const auto& act : session.acts) {
            TheHistorian().Note("does", {Told(act)});
            switch (act.what) {
                case Act::Launches: steam.Launch(); break;
                case Act::Waits: WaitForPublish(kApp); break;
                case Act::CloudChanges: SetTrouble(act.trouble); break;
                case Act::OtherDevice: otherDevice(act.other); break;
                case Act::Plays:
                    steam.stopsAfter = act.stopsAfter;
                    steam.reportsFailure = act.reportsFailure;
                    steam.beforeBatch = steam.beforeComplete = {};
                    if (act.otherDuringUpload == 1) steam.beforeBatch = [&] { otherDevice(act.other); };
                    steam.beforeComplete = [&] {
                        if (act.otherDuringUpload == 2) otherDevice(act.other);
                        if (act.troubleChanges) SetTrouble(act.troubleBeforeEnd);
                    };
                    steam.PlayAndQuit(act.writes, act.deletes);
                    break;
            }
        }
        TheHistorian().Note("ends", {});
    });
}

// What each side has when all is over.
int RunLastLook(const std::string& device) {
    return RunSteamSession(device, "cloud", [&] {
        g_watcher = &TheHistorian();
        FakeSteam steam(kApp);
        for (const auto& [name, content] : steam.Game()) TheHistorian().Note("has", {name, content});
        for (const auto& [name, content] : CloudFiles(kApp)) TheHistorian().Note("cloud has", {name, content});
        if (CommitIsWaiting(kApp)) {
            // Steam gave up partway, and since then there was nothing new to upload: what it
            // did send waits for the next save, because alone it could be half of one. So does the
            // rest when a file of it is gone from the cache.
            const auto list = Json::Parse(ReadAll(WaitingList(kApp)));
            bool half = list["partial"].integer() != 0;
            for (const auto& file : list["uploads"].arrVal)
                half |= file["unsent"].integer() != 0 &&
                        ShaOf(ReadAll(NoteOf(kApp, file["name"].str()))) != file["sha"].str();
            TheHistorian().Note(half ? "half a save waits" : "still waits", {});
        }
        // The player's version couldn't be handed over, and was deleted then. Steam can't tell of
        // that, and the cloud's older one isn't offered.
        const auto outdated = Json::Parse(ReadAll(NoteOf(kApp, "outdated_copies.cloudredirect")));
        for (const auto& [name, sha] : outdated["copies"].objVal)
            if (!steam.Game().count(name)) TheHistorian().Note("isn't offered", {name});
        for (const auto& s : SaveSnapshots::List(kAccount, kApp))
            for (const auto& [name, ref] : s.files) {
                std::vector<uint8_t> kept;
                if (SaveSnapshots::ReadObject(kAccount, kApp, ref.sha, kept))
                    TheHistorian().Note("keeps", {name, std::string(kept.begin(), kept.end())});
            }
    });
}

// ── The judge ──────────────────────────────────────────────────────────────

class Judge {
public:
    std::vector<std::string> verdicts;

    explicit Judge(const std::string& history) {
        std::vector<std::vector<std::string>> events;
        size_t start = 0;
        for (size_t end; (end = history.find('\n', start)) != std::string::npos; start = end + 1) {
            std::vector<std::string> fields;
            const std::string line = history.substr(start, end - start);
            for (size_t from = 0;;) {
                const size_t tab = line.find('\t', from);
                fields.push_back(line.substr(from, tab == std::string::npos ? tab : tab - from));
                if (tab == std::string::npos) break;
                from = tab + 1;
            }
            if (fields.size() >= 2) events.push_back(std::move(fields));
        }
        for (const auto& e : events)
            if (e[0] == "played" && e[4] != "-") contentOf_[ShaOf(e[4])] = e[4];
        for (now_ = 0; now_ < static_cast<int>(events.size()); ++now_) Hear(events[static_cast<size_t>(now_)]);
        Conclude();
    }

private:
    // A version of a file is its content, unique in a story, or "deleted <n>".
    struct Version { std::string from; bool published = false, chosenAway = false, continued = false; };
    using PerFile = std::map<std::string, std::string>;

    void Blame(const std::string& what) {
        verdicts.push_back("line " + std::to_string(now_ + 1) + ": " + what);
    }
    bool ComesFrom(const std::string& file, std::string version, const std::string& ancestor) {
        while (!version.empty()) {
            version = versions_[{file, version}].from;
            if (version == ancestor && !version.empty()) return true;
        }
        return false;
    }
    static bool IsDeletion(const std::string& version) { return version.rfind("deleted ", 0) == 0; }

    void Hear(const std::vector<std::string>& e) {
        const std::string &what = e[0], &device = e[1];
        if (what == "broke") Blame("the program broke: " + e[2] + ", " + e[3]);
        else if (what == "played") Played(device, e[2], e[4]);
        else if (what == "replaced") Replaced(device, e[2], e[3], e[4], e[5] == "chosen", e[6] == "in a snapshot");
        else if (what == "synced") Synced(device, std::stoull(e[2]));
        else if (what == "keeps own") keepsOwn_.insert(device);
        else if (what == "published") Published(device, e);
        else if (what == "has") has_[device][e[2]] = e[3];
        else if (what == "cloud has") cloudHas_[device][e[2]] = e[3];
        else if (what == "still waits") Blame("a save of the " + device + " is still waiting");
        else if (what == "half a save waits") halfWaits_ = true;
        else if (what == "isn't offered") notOffered_.insert(e[2]);
        else if (what == "keeps") kept_.insert(e[3]);
    }

    // In sync: at the cloud's change number, and every file is the cloud's version or made from it.
    // (An own save that is still waiting can have the same number as another device's.)
    void Synced(const std::string& device, uint64_t cn) {
        if (cn != cloudCn_) return;
        auto& mine = on_[device];
        for (const auto& [name, there] : cloud_)
            if (there != mine[name] && !ComesFrom(name, mine[name], there) &&
                !(IsDeletion(there) && (mine[name].empty() || IsDeletion(mine[name])))) return;
        for (const auto& [name, there] : cloud_)
            if (IsDeletion(there) && (mine[name].empty() || IsDeletion(mine[name]))) mine[name] = there;
        inSyncAt_[device] = now_;
    }

    void Played(const std::string& device, const std::string& file, const std::string& now) {
        const std::string version = now == "-" ? "deleted " + std::to_string(++deletions_) : now;
        const std::string before = on_[device][file];
        versions_[{file, version}].from = before;
        if (!before.empty()) versions_[{file, before}].continued = true;
        on_[device][file] = version;
    }

    void Published(const std::string& device, const std::vector<std::string>& e) {
        PerFile list;
        for (size_t i = 3; i < e.size(); ++i) {
            const size_t eq = e[i].rfind('=');
            const auto content = contentOf_.find(e[i].substr(eq + 1));
            if (content == contentOf_.end()) Blame("the cloud lists something nobody ever saved: " + e[i]);
            else list[e[i].substr(0, eq)] = content->second;
        }
        std::set<std::string> names;
        for (const auto& [name, version] : cloud_) names.insert(name);
        for (const auto& [name, version] : list) names.insert(name);
        bool changes = false;
        for (const auto& name : names) {
            const std::string there = cloud_[name];
            std::string now = list.count(name) ? list[name] : "";
            if (now == there || (now.empty() && (there.empty() || IsDeletion(there)))) continue;
            changes = true;
            const bool chosen = keepsOwn_.count(device) > 0;
            if (now.empty()) {
                // Somebody must have deleted this version, or a later one.
                for (const auto& [key, version] : versions_)
                    if (key.first == name && IsDeletion(key.second) &&
                        (version.from == there || ComesFrom(name, version.from, there))) now = key.second;
                if (now.empty() && !chosen) Blame("a save disappeared from the cloud: " + name + " (" + there + ")");
                if (now.empty()) now = "deleted " + std::to_string(++deletions_);
            } else if (!there.empty() && !chosen) {
                if (IsDeletion(there)) {
                    // Unless this device still had it, and was never told that it was deleted.
                    const std::string mine = on_[device][name];
                    const bool had = (mine == now || ComesFrom(name, mine, now)) && !ComesFrom(name, mine, there);
                    if (ComesFrom(name, there, now) && !had)
                        Blame("a deleted save came back in the cloud: " + name + " " + there + " -> " + now);
                } else if (ComesFrom(name, there, now))
                    Blame("the cloud went back to an older save: " + name + " " + there + " -> " + now);
                else if (!ComesFrom(name, now, there))
                    Blame("an upload replaced a save the " + device + " never had: " + name + " " + there + " -> " + now);
            }
            versions_[{name, now}].published = true;
            cloud_[name] = now;
        }
        const uint64_t cn = std::stoull(e[2]);
        if (cn < cloudCn_) Blame("the cloud's change number went back to " + e[2]);
        if (changes) keepsOwn_.erase(device);
        const bool saved = changes || cn != cloudCn_;   // else: who is playing
        cloudCn_ = cn;
        if (saved) {
            savedAt_[device] = now_;
            Synced(device, cn);
        }
    }

    void Replaced(const std::string& device, const std::string& file, const std::string& before,
                  const std::string& now, bool chosen, bool inSnapshot) {
        const std::string mine = on_[device][file];
        if (before != "-" && before != mine)
            Blame("the judge lost track of " + file + " on the " + device + ": " + mine + " / " + before);
        std::string next = now;
        if (now == "-") next = IsDeletion(cloud_[file]) ? cloud_[file] : "deleted " + std::to_string(++deletions_);
        if (before != "-" && chosen) versions_[{file, mine}].chosenAway = true;
        if (before != "-" && !chosen) {
            Version& old = versions_[{file, mine}];
            const std::string change = file + " " + mine + " -> " + (now == "-" ? "nothing" : now) + " on the " + device;
            if (!old.published && !inSnapshot) Blame("a save that was never sent is lost: " + change);
            else if (now == "-" && !IsDeletion(cloud_[file])) Blame("Steam deleted a save that the cloud has: " + change);
            else if (ComesFrom(file, mine, next)) {
                if (old.published) Blame("back to an older save: " + change);
                else if (!AnotherSaved(device)) Blame("back to an older save although no other device had saved: " + change);
            }
        }
        on_[device][file] = next;
    }
    // Since this device was last in sync with the cloud.
    bool AnotherSaved(const std::string& device) const {
        const auto since = inSyncAt_.find(device);
        return std::any_of(savedAt_.begin(), savedAt_.end(), [&](const auto& saved) {
            return saved.first != device && (since == inSyncAt_.end() || saved.second > since->second);
        });
    }

    void Conclude() {
        const auto text = [](const PerFile& files) {
            std::string all;
            for (const auto& [name, content] : files) all += " " + name + "=" + content;
            return all.empty() ? " nothing" : all;
        };
        for (const auto& file : notOffered_)
            for (auto* all : {&has_, &cloudHas_})
                for (auto& [device, files] : *all) files.erase(file);
        if (!halfWaits_ && (has_["deck"] != has_["pc"] || has_["deck"] != cloudHas_["deck"] ||
                            cloudHas_["deck"] != cloudHas_["pc"]))
            Blame("in the end they differ: deck" + text(has_["deck"]) + " | pc" + text(has_["pc"]) +
                  " | cloud" + text(cloudHas_["deck"]));
        for (const auto& [key, version] : versions_)
            if (!halfWaits_ && !key.second.empty() && !IsDeletion(key.second) && !version.continued && !version.published &&
                !version.chosenAway && !kept_.count(key.second))
                Blame("a save never got anywhere: " + key.first + " " + key.second);
    }

    int now_ = 0, deletions_ = 0;
    bool halfWaits_ = false;
    std::map<std::string, std::string> contentOf_;                       // by SHA
    std::map<std::pair<std::string, std::string>, Version> versions_;    // by file and version
    std::map<std::string, PerFile> on_, has_, cloudHas_;                 // by device
    PerFile cloud_;
    uint64_t cloudCn_ = 0;
    std::map<std::string, int> inSyncAt_, savedAt_;
    std::set<std::string> keepsOwn_, kept_, notOffered_;
};

// ── All of it ──────────────────────────────────────────────────────────────

// For readers: line numbers, and contents instead of their SHAs.
std::string WithoutHashes(std::string history) {
    std::set<std::string> contents;
    for (size_t at = 0; (at = history.find("\nplayed\t", at)) != std::string::npos; ++at) {
        const size_t end = history.find('\n', at + 1);
        contents.insert(history.substr(history.rfind('\t', end) + 1, end - history.rfind('\t', end) - 1));
    }
    for (const auto& content : contents)
        for (size_t at; (at = history.find(ShaOf(content))) != std::string::npos;) history.replace(at, 40, content);
    std::string numbered;
    int line = 0;
    for (size_t from = 0, end; (end = history.find('\n', from)) != std::string::npos; from = end + 1)
        numbered += std::to_string(++line) + "\t" + history.substr(from, end - from + 1);
    return numbered;
}

std::vector<std::string> Judged(uint64_t number, const fs::path& folder) {
    fs::create_directories(folder);
    const Story story(number);
    for (size_t i = 0; i < story.sessions.size(); ++i)
        if (!story.sessions[i].duringAnother)
            StartStorySession(number, static_cast<int>(i), folder, folder / "log.txt");
    for (const char* device : {"deck", "pc"})
        RunAgain(std::string("--last-look ") + device + " \"" + FileUtil::PathToUtf8(folder) + "\"", folder / "log.txt");
    return Judge(ReadAll(folder / "history.txt")).verdicts;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_self = argv[0];
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() == 4 && args[0] == "--session") {
        g_tmp = FileUtil::Utf8ToPath(args[3]);
        return RunStorySession(std::stoull(args[1]), std::stoi(args[2]));
    }
    if (args.size() == 3 && args[0] == "--last-look") {
        g_tmp = FileUtil::Utf8ToPath(args[2]);
        return RunLastLook(args[1]);
    }
    const uint64_t from = args.empty() ? 1 : std::stoull(args[0]);
    const uint64_t count = args.empty() ? 60 : args.size() == 1 ? 1 : std::stoull(args[1]);
    const fs::path tmp = NewTemporaryFolder("cr-stories");
    g_tmp = tmp;
    std::mutex mtx;
    uint64_t next = from;
    std::map<uint64_t, std::vector<std::string>> bad;
    const auto work = [&] {
        for (;;) {
            uint64_t number;
            {
                std::lock_guard<std::mutex> lock(mtx);
                if (next == from + count) return;
                number = next++;
            }
            const fs::path folder = tmp / std::to_string(number);
            const auto verdicts = Judged(number, folder);
            std::lock_guard<std::mutex> lock(mtx);
            if (count == 1)
                std::printf("%s\n%s\n%s\n", ReadAll(folder / "cr.log").c_str(),
                            ReadAll(folder / "log.txt").c_str(),
                            WithoutHashes(ReadAll(folder / "history.txt")).c_str());
            if (!verdicts.empty()) bad[number] = verdicts;
            std::error_code ec;
            fs::remove_all(folder, ec);
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) workers.emplace_back(work);
    for (auto& worker : workers) worker.join();
    std::error_code ec;
    fs::remove_all(tmp, ec);
    for (const auto& [number, verdicts] : bad)
        for (const auto& verdict : verdicts)
            std::printf("story %llu, %s\n", static_cast<unsigned long long>(number), verdict.c_str());
    if (!bad.empty()) {
        std::printf("random_stories_tests: %zu of %llu stories end badly\n", bad.size(),
                    static_cast<unsigned long long>(count));
        return 1;
    }
    std::printf("random_stories_tests passed (%llu stories)\n", static_cast<unsigned long long>(count));
    return 0;
}
