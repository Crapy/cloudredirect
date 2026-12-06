// Account-switch regression tests use production StatsStore with temporary
// local files and in-memory cloud callbacks. No Steam account or network.
#include "stats_store.h"
#include "stats_handlers.h"
#include "metadata_sync.h"
#include "json.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <stdexcept>
#include <vector>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace Log { void Write(const char*, ...) {} }

namespace {
using namespace std::chrono_literals;
using Blob = std::unordered_map<uint32_t, std::string>;
using Resets = std::unordered_set<uint32_t>;
std::atomic<uint32_t> account{0};

struct Push {
    uint32_t accountId;
    Blob apps;
    Resets resets;
};

struct PushRecorder {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Push> calls;
    bool releaseFirst = false;

    void record(uint32_t accountId, const Blob& apps, const Resets& resets) {
        std::unique_lock<std::mutex> lock(mutex);
        calls.push_back({accountId, apps, resets});
        const bool first = calls.size() == 1;
        changed.notify_all();
        if (first) assert(changed.wait_for(lock, 5s, [&] { return releaseFirst; }));
    }

    void waitFor(size_t count) {
        std::unique_lock<std::mutex> lock(mutex);
        assert(changed.wait_for(lock, 5s, [&] { return calls.size() >= count; }));
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex);
        releaseFirst = true;
        changed.notify_all();
    }

    std::vector<Push> copy() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }
};

void setup(const std::filesystem::path& root, uint32_t initialAccount) {
    StatsStore::ResetForTesting();
    StatsStore::SetCloudProvider({}, {});
    StatsStore::SetNamespacePredicate({});
    StatsStore::SetSchemaMissingCallback({});
    MetadataSync::syncPlaytime.store(true);
    MetadataSync::syncAchievements.store(false);
    StatsStore::Init(root.string(), "");
    StatsStore::SetAccountIdProvider([] { return account.load(); });
    account.store(initialAccount);
    assert(!StatsStore::ResetForAccountSwitch(initialAccount));
    assert(StatsStore::GetDiskAccountId() == initialAccount);
}

std::string queuedPushAndSessionSwitch(const std::filesystem::path& root) {
    setup(root, 41);
    auto recorder = std::make_shared<PushRecorder>();
    StatsStore::SetCloudProvider({}, [recorder](uint32_t id, const Blob& apps, const Resets& resets) {
        recorder->record(id, apps, resets);
    });

    // Hold one outgoing upload while a second old-account snapshot queues.
    StatsStore::SetStat(111, 7, 101);
    StatsStore::FlushAll();
    recorder->waitFor(1);
    StatsStore::ResetStats(111);
    StatsStore::SetStat(111, 7, 202);
    StatsStore::FlushAll();
    StatsStore::StartSession(333);

    // The identity provider already reports the new account while the old
    // upload and session close are pending. Each callback must retain 41.
    account.store(42);
    auto switched = std::async(std::launch::async, [] {
        return StatsStore::ResetForAccountSwitch(42);
    });
    recorder->release();
    assert(switched.wait_for(5s) == std::future_status::ready);
    assert(switched.get());
    recorder->waitFor(3);
    auto oldCalls = recorder->copy();
    assert(oldCalls.size() == 3);
    for (const auto& call : oldCalls) assert(call.accountId == 41);
    assert(oldCalls[0].apps.at(111).find("101") != std::string::npos);
    bool capturedReset = false;
    for (const auto& call : oldCalls) capturedReset |= call.resets.count(111) != 0;
    assert(capturedReset);

    assert(StatsStore::GetDiskAccountId() == 42);
    assert(StatsStore::GetTrackedApps().empty());
    assert(StatsStore::Snapshot(111).stats.empty());
    StatsStore::EndSession(333); // Must not close an old session into account 42.
    assert(StatsStore::GetPlaytime(333).lastPlayedTime == 0);
    assert(StatsStore::GetPlaytime(333).minutesForever == 0);
    assert(!std::filesystem::exists(root / "stats/42/333.json"));

    StatsStore::SetStat(222, 8, 303);
    StatsStore::FlushAll();
    recorder->waitFor(4);
    const auto allCalls = recorder->copy();
    assert(allCalls.size() == 4);
    const auto& fresh = allCalls.back();
    assert(fresh.accountId == 42);
    assert(fresh.apps.count(222) == 1);
    assert(fresh.apps.count(111) == 0 && fresh.apps.count(333) == 0);
    assert(fresh.resets.empty());
    assert(std::filesystem::exists(root / "stats/41/333.json"));
    return oldCalls[0].apps.at(111);
}

void stalePullDoesNotPopulateNewAccount(const std::filesystem::path& root,
                                      const std::string& oldJson, bool seed = false,
                                      bool returnToOriginal = false) {
    setup(root, 51);
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false, release = false;
    uint32_t requestedAccount = 0;
    StatsStore::SetCloudProvider([&](uint32_t id, Blob& out) {
        std::unique_lock<std::mutex> lock(mutex);
        requestedAccount = id;
        entered = true;
        changed.notify_all();
        assert(changed.wait_for(lock, 5s, [&] { return release; }));
        out[111] = oldJson;
        return true;
    }, {});
    auto refresh = std::async(std::launch::async, [seed] {
        if (seed) {
            StatsStore::SeedApps({111});
            return std::vector<uint32_t>{};
        }
        return StatsStore::RefreshFromCloud({111});
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        assert(changed.wait_for(lock, 5s, [&] { return entered; }));
        assert(requestedAccount == 51);
    }
    account.store(52);
    assert(StatsStore::ResetForAccountSwitch(52));
    if (returnToOriginal) {
        account.store(51);
        assert(StatsStore::ResetForAccountSwitch(51));
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
        changed.notify_all();
    }
    assert(refresh.wait_for(5s) == std::future_status::ready);
    assert(refresh.get().empty());
    const uint32_t expectedAccount = returnToOriginal ? 51 : 52;
    assert(StatsStore::GetDiskAccountId() == expectedAccount);
    assert(StatsStore::Snapshot(111).stats.empty());
    assert(!std::filesystem::exists(root / "stats" / std::to_string(expectedAccount) / "111.json"));
    if (seed) assert(!StatsStore::WaitForSeed(1));
    StatsStore::SetCloudProvider({}, {});
}

void nativeSessionExportUsesOutgoingAccount(const std::filesystem::path& root) {
    setup(root, 61);
    const auto steam = root / "steam";
    StatsStore::Init(root.string(), steam.string());
    MetadataSync::syncAchievements.store(true);
    StatsStore::SetStat(444, 9, 404);
    StatsStore::StartSession(444);
    account.store(62);
    assert(StatsStore::ResetForAccountSwitch(62));
    const auto nativeStats = steam / "appcache/stats";
    assert(std::filesystem::exists(nativeStats / "UserGameStats_61_444.bin"));
    assert(!std::filesystem::exists(nativeStats / "UserGameStats_62_444.bin"));
    assert(StatsStore::Snapshot(444).stats.empty());
    assert(StatsStore::GetPlaytime(444).lastPlayedTime == 0);
}

void handlerSessionsAndStaleObservations(const std::filesystem::path& root) {
    setup(root, 71);
    StatsHandlers::SetNamespacePredicate([](uint32_t id) { return id == 555; });
    StatsHandlers::ResetForAccountSwitch(71);
    PB::Writer game, playing;
    game.WriteFixed64(2, 555);
    playing.WriteSubmessage(1, game);
    const auto& bytes = playing.Data();
    assert(StatsHandlers::ObserveGamesPlayed(bytes.data(), bytes.size(), 71).empty());
    assert(StatsStore::GetPlaytime(555).lastPlayedTime != 0);

    account.store(72);
    assert(StatsHandlers::ResetForAccountSwitch(72));
    assert(StatsStore::GetPlaytime(555).lastPlayedTime == 0);
    // An old CUser observation must not recreate the outgoing session.
    assert(StatsHandlers::ObserveGamesPlayed(bytes.data(), bytes.size(), 71).empty());
    assert(StatsStore::GetPlaytime(555).lastPlayedTime == 0);
    // Reusing the same app in the new account must create a fresh session,
    // rather than being suppressed by an old entry in the handler's active set.
    assert(StatsHandlers::ObserveGamesPlayed(bytes.data(), bytes.size(), 72).empty());
    assert(StatsStore::GetPlaytime(555).lastPlayedTime != 0);
    assert(StatsHandlers::BuildLastPlayedNotificationBody({555}, 71).Size() == 0);
    assert(StatsHandlers::BuildLastPlayedNotificationBody({555}, 72).Size() != 0);
    assert(StatsHandlers::HandleGetLastPlayedTimes({}, 71).body.Size() == 0);
    assert(StatsHandlers::HandleGetLastPlayedTimes({}, 72).body.Size() != 0);

    // Exercise replacing the function object while observations read it.
    auto predicateWriter = std::async(std::launch::async, [] {
        for (int i = 0; i < 200; ++i)
            StatsHandlers::SetNamespacePredicate([i](uint32_t id) { return id == 555 && i >= 0; });
    });
    for (int i = 0; i < 200; ++i)
        assert(StatsHandlers::ObserveGamesPlayed(bytes.data(), bytes.size(), 71).empty());
    assert(predicateWriter.wait_for(5s) == std::future_status::ready);
    predicateWriter.get();

    const uint8_t empty = 0;
    assert(StatsHandlers::ObserveGamesPlayed(&empty, 0, 71).empty());
    const auto ended = StatsHandlers::ObserveGamesPlayed(&empty, 0, 72);
    assert(ended == std::vector<uint32_t>{555});
    StatsHandlers::SetNamespacePredicate({});
}

void shutdownWaitsForQueuedPushes(const std::filesystem::path& root) {
    setup(root, 81);
    std::mutex mutex;
    std::condition_variable changed;
    unsigned entered = 0, released = 0;
    StatsStore::SetCloudProvider({}, [&](uint32_t id, const Blob&, const Resets&) {
        assert(id == 81);
        std::unique_lock<std::mutex> lock(mutex);
        const unsigned call = ++entered;
        changed.notify_all();
        assert(changed.wait_for(lock, 5s, [&] { return released >= call; }));
        if (call == 2) throw std::runtime_error("expected test callback failure");
    });
    StatsStore::SetStat(666, 1, 1);
    StatsStore::FlushAll();
    {
        std::unique_lock<std::mutex> lock(mutex);
        assert(changed.wait_for(lock, 5s, [&] { return entered == 1; }));
    }
    StatsStore::SetStat(666, 1, 2);
    StatsStore::FlushAll(); // This worker waits behind the first callback.
    auto drain = std::async(std::launch::async, [] { StatsStore::DrainCloudPushes(); });
    assert(drain.wait_for(50ms) == std::future_status::timeout);
    {
        std::unique_lock<std::mutex> lock(mutex);
        released = 1;
        changed.notify_all();
        assert(changed.wait_for(lock, 5s, [&] { return entered == 2; }));
    }
    assert(drain.wait_for(50ms) == std::future_status::timeout);
    {
        std::lock_guard<std::mutex> lock(mutex);
        released = 2;
        changed.notify_all();
    }
    assert(drain.wait_for(5s) == std::future_status::ready);
    drain.get();
    StatsStore::SetCloudProvider({}, {});
}

Json::Value device(uint32_t windows, uint32_t mac, uint32_t linuxMinutes) {
    auto value = Json::Object();
    value.objVal["windows"] = Json::Number(windows);
    value.objVal["mac"] = Json::Number(mac);
    value.objVal["linux"] = Json::Number(linuxMinutes);
    return value;
}

Json::Value playtimeDocument(uint32_t migrationLinux = 0, uint32_t migrationWindows = 0,
                             uint32_t migrationMac = 0) {
    auto root = Json::Object();
    auto playtime = Json::Object();
    auto devices = Json::Object();
    devices.objVal["deck"] = device(0, 0, 273);
    devices.objVal["desktop"] = device(268, 0, 0);
    if (migrationLinux || migrationWindows || migrationMac)
        devices.objVal["__migrated_localconfig"] = device(migrationWindows, migrationMac, migrationLinux);
    playtime.objVal["per_device"] = std::move(devices);
    playtime.objVal["windows"] = Json::Number(268 + migrationWindows);
    playtime.objVal["mac"] = Json::Number(migrationMac);
    playtime.objVal["linux"] = Json::Number(273 + migrationLinux);
    playtime.objVal["minutes_forever"] = Json::Number(541 + migrationLinux + migrationWindows + migrationMac);
    root.objVal["playtime"] = std::move(playtime);
    return root;
}

void marker(Json::Value& root, const char* platform, uint64_t revision,
            const char* writer, uint32_t minutes) {
    auto& markers = root.objVal["playtime"].objVal["migration_reconcile"];
    markers.type = Json::Type::Object;
    auto value = Json::Object();
    value.objVal["revision"] = Json::Number(static_cast<double>(revision));
    value.objVal["writer"] = Json::String(writer);
    value.objVal["minutes"] = Json::Number(minutes);
    markers.objVal[platform] = std::move(value);
}

Json::Value merge(const Json::Value& base, const Json::Value& incoming) {
    return Json::Parse(StatsStore::MergeAppStatsJson(Json::Stringify(base), Json::Stringify(incoming)));
}

void reconciledPlaytimeMerge() {
    auto oldCloud = playtimeDocument(148);
    auto corrected = playtimeDocument();
    marker(corrected, "linux", 1, "deck", 0);
    const auto result = merge(oldCloud, corrected);
    assert(result["playtime"]["minutes_forever"].integer() == 541);
    assert(result["playtime"]["linux"].integer() == 273);
    assert(result["playtime"]["per_device"]["__migrated_localconfig"]["linux"].integer() == 0);
    assert(result["playtime"]["migration_reconcile"]["linux"]["revision"].integer() == 1);
    assert(Json::DeepEqual(result, merge(corrected, oldCloud)));
    assert(Json::DeepEqual(result, merge(result, result)));
    assert(Json::DeepEqual(result, merge(result, oldCloud))); // stale unmarked replay

    // Missing authority is not deletion: an achievement-only/old-format update
    // cannot discard historical minutes just because it omits the bucket.
    assert(merge(oldCloud, Json::Object())["playtime"]["minutes_forever"].integer() == 689);
    auto nonzero = playtimeDocument(37);
    marker(nonzero, "linux", 2, "deck", 37);
    const auto withHistory = merge(result, nonzero);
    assert(withHistory["playtime"]["minutes_forever"].integer() == 578);
    assert(withHistory["playtime"]["per_device"]["__migrated_localconfig"]["linux"].integer() == 37);
    assert(Json::DeepEqual(withHistory, merge(nonzero, result)));
    assert(Json::DeepEqual(withHistory, merge(withHistory, corrected))); // older tombstone loses

    auto otherPlatforms = playtimeDocument(148, 90, 11);
    marker(otherPlatforms, "windows", 7, "desktop", 90);
    const auto preserved = merge(otherPlatforms, corrected);
    assert(preserved["playtime"]["minutes_forever"].integer() == 642);
    assert(preserved["playtime"]["per_device"]["__migrated_localconfig"]["windows"].integer() == 90);
    assert(preserved["playtime"]["per_device"]["__migrated_localconfig"]["mac"].integer() == 11);

    // Concurrent authorities have deterministic writer ordering, independent
    // of the cloud read/modify/write merge direction.
    auto concurrentA = playtimeDocument();
    auto concurrentZ = playtimeDocument(17);
    marker(concurrentA, "linux", 8, "a", 0);
    marker(concurrentZ, "linux", 8, "z", 17);
    const auto concurrent = merge(concurrentA, concurrentZ);
    assert(concurrent["playtime"]["minutes_forever"].integer() == 558);
    assert(Json::DeepEqual(concurrent, merge(concurrentZ, concurrentA)));

    // Ordinary per-device monotonic union remains commutative and idempotent.
    auto later = playtimeDocument();
    later.objVal["playtime"].objVal["per_device"].objVal["deck"] = device(0, 0, 280);
    later.objVal["playtime"].objVal["per_device"].objVal["second-desktop"] = device(9, 0, 0);
    const auto ordinary = merge(corrected, later);
    assert(ordinary["playtime"]["minutes_forever"].integer() == 557);
    assert(Json::DeepEqual(ordinary, merge(later, corrected)));
    assert(Json::DeepEqual(ordinary, merge(ordinary, ordinary)));

    // Keep the existing legacy-only discount: raw platform totals overlap the
    // already-attributed real and migration minutes; they are not additive.
    auto base = Json::Object();
    auto pt = Json::Object();
    auto devices = Json::Object();
    devices.objVal["deck"] = device(0, 0, 30);
    devices.objVal["__migrated_localconfig"] = device(0, 0, 20);
    pt.objVal["per_device"] = devices;
    base.objVal["playtime"] = pt;
    auto legacy = Json::Parse(R"({"playtime":{"linux":80,"minutes_forever":80}})");
    const auto discounted = merge(base, legacy);
    assert(discounted["playtime"]["minutes_forever"].integer() == 80);
    assert(discounted["playtime"]["per_device"]["__legacy_linux"]["linux"].integer() == 30);
}

// The seed repairs this host's own localconfig baseline only; the stale
// baseline in the fixture belongs to the platform the test runs on.
#ifdef _WIN32
constexpr const char* kHostPlatform = "windows";
constexpr const char* kOtherPlatform = "linux";
#else
constexpr const char* kHostPlatform = "linux";
constexpr const char* kOtherPlatform = "windows";
#endif

Json::Value hostPlaytimeDocument(uint32_t host, uint32_t other, uint32_t mac) {
#ifdef _WIN32
    return playtimeDocument(other, host, mac);
#else
    return playtimeDocument(host, other, mac);
#endif
}

void seedPublishesMigrationRepair(const std::filesystem::path& root, bool otherPlatforms = false) {
    setup(root, 91);
    constexpr uint32_t app = 777;
    const auto steam = root / "steam";
    const auto configuration = steam / "userdata/91/config";
    std::filesystem::create_directories(configuration);
    std::ofstream(configuration / "localconfig.vdf") <<
        "\"UserLocalConfigStore\"\n{\n\"Software\"\n{\n\"Valve\"\n{\n\"Steam\"\n{\n"
        "\"apps\"\n{\n\"777\"\n{\n\"Playtime\" \"541\"\n\"LastPlayed\" \"1000\"\n}\n}\n}\n}\n}\n}\n";
    StatsStore::Init(root.string(), steam.string());
    StatsStore::SetNamespacePredicate([](uint32_t id) { return id == app; });
    auto oldCloud = hostPlaytimeDocument(148, otherPlatforms ? 90 : 0, otherPlatforms ? 11 : 0);
    marker(oldCloud, kHostPlatform, 10, "other-deck", 148);
    const std::string remote = Json::Stringify(oldCloud);
    std::string outgoing;
    StatsStore::SetCloudProvider([&](uint32_t id, Blob& out) {
        assert(id == 91);
        out[app] = remote;
        return true;
    }, [&](uint32_t id, const Blob& out, const Resets&) {
        assert(id == 91);
        auto found = out.find(app);
        if (found != out.end()) outgoing = found->second;
    });
    StatsStore::SeedApps({app});
    StatsStore::DrainCloudPushes();
    const uint32_t expectedTotal = otherPlatforms ? 642 : 541;
    const auto actualPlaytime = StatsStore::GetPlaytime(app);
    if (actualPlaytime.minutesForever != expectedTotal)
        std::fprintf(stderr, "migration seed otherPlatforms=%d expected=%u actual=%u outgoing=%s\n",
                     otherPlatforms, expectedTotal, actualPlaytime.minutesForever, outgoing.c_str());
    assert(actualPlaytime.minutesForever == expectedTotal);
    assert(!outgoing.empty());
    const auto published = Json::Parse(outgoing);
    assert(published["playtime"]["migration_reconcile"][kHostPlatform]["revision"].integer() > 10);
    assert(published["playtime"]["migration_reconcile"][kHostPlatform]["minutes"].integer() == 0);
    assert(merge(oldCloud, published)["playtime"]["minutes_forever"].integer() == expectedTotal);
    if (otherPlatforms) {
        assert(published["playtime"]["per_device"]["__migrated_localconfig"][kOtherPlatform].integer() == 90);
        assert(published["playtime"]["per_device"]["__migrated_localconfig"]["mac"].integer() == 11);
    }
    StatsStore::SetCloudProvider({}, {});
}

struct NativeKvFixture {
    std::vector<uint8_t> bytes;
    void text(const std::string& value) { bytes.insert(bytes.end(), value.begin(), value.end()); bytes.push_back(0); }
    void begin(const std::string& key) { bytes.push_back(0); text(key); }
    void end() { bytes.push_back(8); }
    void integer(const char* key, uint32_t value) {
        bytes.push_back(2); text(key);
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
    void string(const char* key, const char* value) { bytes.push_back(1); text(key); text(value); }
    void save(const std::filesystem::path& path) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
};

uint32_t floatBits(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void nativeSchemaTypeEncodings(const std::filesystem::path& root) {
    setup(root, 101);
    MetadataSync::syncAchievements.store(true);
    const auto steam = root / "steam";
    const auto native = steam / "appcache/stats";
    std::filesystem::create_directories(native);
    StatsStore::Init(root.string(), steam.string());
    NativeKvFixture schema;
    schema.begin("888"); schema.begin("stats");
    const char* types[] = {"INT", "FLOAT", "AVGRATE", "ACHIEVEMENTS", "FLOAT", "INT"};
    for (unsigned id = 1; id <= 6; ++id) {
        schema.begin(std::to_string(id));
        schema.string("type", types[id - 1]);
        if (id == 5) schema.integer("type_int", 1); // numeric INT overrides text FLOAT
        if (id == 6) schema.integer("type_int", 2); // numeric FLOAT overrides text INT
        if (id != 4) schema.integer("resolution_method", 2);
        schema.end();
    }
    schema.end(); schema.end(); schema.end();
    schema.save(native / "UserGameStatsSchema_888.bin");
    auto nativeValues = [&](bool newer) {
        NativeKvFixture values;
        values.begin("cache");
        for (unsigned id = 1; id <= 6; ++id) {
            values.begin(std::to_string(id));
            const bool floating = id == 2 || id == 3 || id == 6;
            const uint32_t value = id == 4 ? (newer ? 2u : 1u) : floating
                ? floatBits(newer ? -1.5f : -2.5f)
                : static_cast<uint32_t>(newer ? -4 : -5);
            values.integer("data", value);
            values.end();
        }
        values.end(); values.end();
        values.save(native / "UserGameStats_101_888.bin");
    };
    nativeValues(false);
    auto snapshot = StatsStore::Snapshot(888);
    const StatsStore::StatMerge methods[] = {
        StatsStore::StatMerge::MaxInt, StatsStore::StatMerge::MaxFloat,
        StatsStore::StatMerge::MaxFloat, StatsStore::StatMerge::BitwiseOr,
        StatsStore::StatMerge::MaxInt, StatsStore::StatMerge::MaxFloat};
    assert(snapshot.stats.size() == 6);
    for (const auto& stat : snapshot.stats) {
        assert(stat.statId >= 1 && stat.statId <= 6);
        assert(stat.merge == methods[stat.statId - 1]);
    }
    // Negative IEEE floats prove numeric max, rather than accidentally maxing
    // their signed integer bit patterns. Achievement bits must union even when
    // the native blob has no separate AchievementTimes section.
    nativeValues(true);
    StatsStore::CaptureNativeUnlocks(888);
    StatsStore::DrainCloudPushes();
    snapshot = StatsStore::Snapshot(888);
    for (const auto& stat : snapshot.stats) {
        const bool floating = stat.statId == 2 || stat.statId == 3 || stat.statId == 6;
        const uint32_t expected = stat.statId == 4 ? 3 : floating
            ? floatBits(-1.5f) : static_cast<uint32_t>(-4);
        assert(stat.value == expected);
    }
}

// Shutdown joins the seed thread, so a stop must end the per-app legacy pulls
// after the request in flight, not after the whole app list.
void seedStopsBetweenCloudRequests(const std::filesystem::path& root) {
    setup(root, 93);
    std::atomic<int> legacyPulls{0}, playtimePulls{0}, pushes{0};
    StatsStore::SetCloudProvider(
        [](uint32_t, Blob&) { return true; },
        [&](uint32_t, const Blob&, const Resets&) { ++pushes; },
        [&](uint32_t, uint32_t) {
            ++legacyPulls;
            StatsStore::RequestStop();   // shutdown arrives during the first pull
            return std::string();
        },
        [&](uint32_t, uint32_t) { ++playtimePulls; return std::string(); });
    StatsStore::SeedApps({501, 502, 503, 504, 505});
    StatsStore::DrainCloudPushes();
    assert(legacyPulls.load() == 1);
    assert(playtimePulls.load() == 0);
    assert(pushes.load() == 0);
    assert(!StatsStore::WaitForSeed(0));
    StatsStore::SetCloudProvider({}, {});
    StatsStore::ResetForTesting();   // also clears the stop for later tests
}

// A push that could not read the live blob uploads nothing and requeues its
// changes: the next flush must push again, with the reset markers restored,
// but never for an account the store has since switched away from.
void failedPushIsRequeued(const std::filesystem::path& root) {
    setup(root, 95);
    std::mutex mutex;
    std::vector<Push> pushes;
    StatsStore::SetCloudProvider({}, [&](uint32_t id, const Blob& apps, const Resets& resets) {
        std::lock_guard<std::mutex> lock(mutex);
        pushes.push_back({id, apps, resets});
    });
    StatsStore::FlushAll();
    StatsStore::DrainCloudPushes();
    const size_t baseline = pushes.size();
    StatsStore::RequeueAccountPush(96, {7});   // another account: ignored
    StatsStore::FlushAll();
    StatsStore::DrainCloudPushes();
    assert(pushes.size() == baseline);
    StatsStore::RequeueAccountPush(95, {7});
    StatsStore::FlushAll();
    StatsStore::DrainCloudPushes();
    assert(pushes.size() == baseline + 1);
    assert(pushes.back().accountId == 95);
    assert(pushes.back().resets.count(7) == 1);
    StatsStore::SetCloudProvider({}, {});
}
}

int main() {
    // A fresh directory under the system temp folder (portable mkdtemp).
    const std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("cloudredirect-account-tests-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const bool created = std::filesystem::create_directories(root);
    assert(created);
    (void)created;
    const std::string json = queuedPushAndSessionSwitch(root / "queued");
    stalePullDoesNotPopulateNewAccount(root / "pull", json);
    stalePullDoesNotPopulateNewAccount(root / "seed", json, true);
    stalePullDoesNotPopulateNewAccount(root / "same-account-return", json, false, true);
    nativeSessionExportUsesOutgoingAccount(root / "native");
    handlerSessionsAndStaleObservations(root / "handlers");
    shutdownWaitsForQueuedPushes(root / "shutdown");
    reconciledPlaytimeMerge();
    seedPublishesMigrationRepair(root / "migration-repair");
    seedPublishesMigrationRepair(root / "migration-platforms", true);
    nativeSchemaTypeEncodings(root / "schema-types");
    seedStopsBetweenCloudRequests(root / "seed-stop");
    failedPushIsRequeued(root / "push-requeue");
    StatsStore::DrainCloudPushes();
    StatsStore::ResetForTesting();
    std::filesystem::remove_all(root);
}
