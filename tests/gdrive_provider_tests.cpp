// Google Drive provider against a scripted transport:
//  - a failed lookup (rate limited, server error) is neither "missing" nor a
//    reason to create a folder or a second copy of a file;
//  - one rate-limited response pauses every thread (shared cooldown), and a
//    burst of simultaneous rejections counts as one event.
#include "google_drive_provider.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Log { void Write(const char*, ...) {} }
std::unique_ptr<IHttpTransport> CreateHttpTransport(const char*) { return nullptr; }
std::unique_ptr<ITokenStore> CreateTokenStore() { return nullptr; }

namespace {
using Clock = std::chrono::steady_clock;
using HttpUtil::HttpResp;
using namespace std::chrono_literals;

struct Call {
    std::string method;
    std::string path;
    Clock::time_point at;
    std::thread::id thread;
};

class FakeTransport : public IHttpTransport {
public:
    std::function<HttpResp(const std::string&, const std::string&)> respond;
    std::mutex mutex;
    std::vector<Call> calls;

    bool Init() override { return true; }
    void Shutdown() override {}
    bool IsReady() const override { return true; }

    HttpResp Request(const char* method, const char*, const std::string& path,
                     const std::string&, const std::vector<std::string>&) override {
        return Record(method, path);
    }
    HttpResp RequestUrl(const char* method, const std::string& url,
                        const std::string&, const std::vector<std::string>&) override {
        return Record(method, url);
    }
    HttpResp AuthenticatedGetWithRedirect(const std::string&, const std::string& path,
                                          const std::string&) override {
        return Record("GET", path);
    }

    size_t Count(const std::function<bool(const Call&)>& match) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t n = 0;
        for (const auto& call : calls) n += match(call) ? 1 : 0;
        return n;
    }
    std::vector<Call> Snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }

private:
    HttpResp Record(const std::string& method, const std::string& path) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            calls.push_back({method, path, Clock::now(), std::this_thread::get_id()});
        }
        return respond(method, path);
    }
};

// Injects the fake transport and a valid access token; no files, no network.
class TestDrive : public GoogleDriveProvider {
public:
    FakeTransport* fake = nullptr;
    // Tests below exercise the adaptive logic at Google's general 100 ms pace;
    // claspPacing keeps the production floors.
    explicit TestDrive(bool claspPacing = false) {
        if (!claspPacing) {
            SetMinSpacing(kMinSpacingMs);
            m_unitsPerMinute = 0;
        }
        auto transport = std::make_unique<FakeTransport>();
        fake = transport.get();
        m_transport = std::move(transport);
        m_tok.access = "test-access";
        m_tok.refresh = "test-refresh";
        m_tok.expiresAt = (int64_t)time(nullptr) + 3600;
        m_initialized = true;
    }
    void RateLimited() { NoteRateLimited(); }
    void PerMinuteQuotaHit() { NoteRateLimited(kPerMinuteQuotaPauseMs); }
    void Succeeded() { NoteRequestSucceeded(); }
    uint32_t PauseMs() const { return m_cooldownMs.load(); }
    void EndPause() { m_cooldownUntilTick.store(0); }
    uint32_t SpacingMs() const { return m_spacingMs.load(); }
    void SetIdCachePath(const std::string& p) { m_idCachePath = p; }
    void SaveIds() { SaveIdCache(); }
    void LoadIds() { LoadIdCache(); }
    void SetRefreshToken(const std::string& t) { m_tok.refresh = t; }
    bool Throttle() { return ThrottleApiCall(); }
    static uint32_t Cost(const std::string& m, const std::string& p) { return QueryCost(m, p); }
    bool Charge(const std::string& m, const std::string& p) { return ThrottleQuery(m, p); }
    double UnitsRate() { std::lock_guard<std::mutex> l(m_unitsMtx); return m_unitsPerMinute; }
    void UseUnits(double perMinute, double inHand, double burst = 0) {
        SetMinSpacing(kMinSpacingMs);       // isolate the units budget from request spacing
        m_unitsPerMinute = perMinute;
        m_unitsCeiling = perMinute;
        m_unitsBurst = burst > 0 ? burst : perMinute;
        m_units = inHand;
        m_unitsTick = 0;
    }
};

HttpResp Json200(const std::string& body) { return {200, body}; }
HttpResp Folder(const std::string& id) {
    return Json200("{\"files\":[{\"id\":\"" + id + "\",\"createdTime\":\"2026-01-01T00:00:00Z\"}]}");
}
bool Has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
bool IsLookup(const Call& c) { return c.method == "GET" && Has(c.path, "/drive/v3/files?q="); }
bool IsFolderCreate(const Call& c) { return c.method == "POST" && Has(c.path, "/drive/v3/files?fields=id"); }
bool IsFileUpload(const Call& c) { return Has(c.path, "/upload/drive/v3/files"); }
bool IsFileLookup(const Call& c) {
    return IsLookup(c) && (Has(c.path, "mimeType%21%3D") || Has(c.path, "mimeType!%3D"));
}

// Account 1, app 2 folders resolve; everything else is decided per test.
HttpResp KnownFolders(const std::string& path) {
    if (Has(path, "name%3D%27CloudRedirect%27")) return Folder("root-id");
    if (Has(path, "name%3D%271%27")) return Folder("acct-id");
    if (Has(path, "name%3D%272%27")) return Folder("app-id");
    return {};
}

void failedFolderLookupIsNeitherMissingNorCreated() {
    TestDrive drive;
    drive.fake->respond = [](const std::string& method, const std::string& path) -> HttpResp {
        if (method == "GET") {
            if (auto known = KnownFolders(path); known.status) return known;
            if (Has(path, "name%3D%27blobs%27")) return {500, "{}"};   // lookup fails
            return Json200("{\"files\":[]}");
        }
        return Json200("{\"id\":\"created-id\"}");
    };
    assert(drive.CheckExists("1/2/blobs/a.bin") == ICloudProvider::ExistsStatus::Error);
    const uint8_t data[] = {1, 2, 3};
    assert(!drive.Upload("1/2/blobs/a.bin", data, sizeof(data)));
    assert(drive.fake->Count(IsFolderCreate) == 0);
    assert(drive.fake->Count(IsFileUpload) == 0);
}

void failedFileLookupDoesNotCreateSecondCopy() {
    TestDrive drive;
    drive.fake->respond = [](const std::string& method, const std::string& path) -> HttpResp {
        if (method == "GET") {
            if (auto known = KnownFolders(path); known.status) return known;
            if (Has(path, "name%3D%27blobs%27")) return Folder("blobs-id");
            return {500, "{}"};                                         // file lookup fails
        }
        return Json200("{\"id\":\"created-id\"}");
    };
    const uint8_t data[] = {1, 2, 3};
    assert(!drive.Upload("1/2/blobs/a.bin", data, sizeof(data)));
    assert(drive.fake->Count(IsFileLookup) >= 1);
    assert(drive.fake->Count(IsFileUpload) == 0);
    assert(drive.fake->Count(IsFolderCreate) == 0);
}

void rateLimitPausesEveryThread() {
    TestDrive drive;
    std::atomic<bool> first{true};
    drive.fake->respond = [&](const std::string&, const std::string& path) -> HttpResp {
        if (first.exchange(false))
            return {403, "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}"};
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    std::thread a([&] { drive.CheckExists("1/2/a.bin"); });
    while (drive.fake->Count([](const Call&) { return true; }) == 0)
        std::this_thread::sleep_for(1ms);
    const auto rejectedAt = drive.fake->Snapshot().front().at;
    const auto threadA = drive.fake->Snapshot().front().thread;
    std::thread b([&] { drive.CheckExists("1/2/b.bin"); });
    a.join();
    b.join();
    // Thread B was never rejected itself, yet its first request waited for the
    // pause started by thread A's rejection (without it: about 100 ms later).
    Clock::time_point firstOfB{};
    for (const auto& call : drive.fake->Snapshot())
        if (call.thread != threadA) { firstOfB = call.at; break; }
    assert(firstOfB != Clock::time_point{});
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(firstOfB - rejectedAt);
    if (waited < 900ms) std::fprintf(stderr, "thread B waited only %lld ms\n", (long long)waited.count());
    assert(waited >= 900ms);
}

HttpResp RateLimited403() {
    return {403, "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}"};
}

// A call made while Steam waits (budget set) must give up within its budget
// instead of retrying through the rate limit; without the budget the same call
// retries five times behind a doubling pause (well over 10 s).
void steamWaitBudgetBoundsRateLimitedCall() {
    TestDrive drive;
    drive.fake->respond = [](const std::string&, const std::string&) { return RateLimited403(); };
    const auto start = Clock::now();
    ICloudProvider::ExistsStatus status;
    {
        CloudProviderBudget::Scope steamWaits(1500ms);
        status = drive.CheckExists("1/2/a.bin");
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    if (took >= 2500ms) std::fprintf(stderr, "budgeted call took %lld ms\n", (long long)took.count());
    assert(took < 2500ms);
    assert(status == ICloudProvider::ExistsStatus::Error);   // unknown, never "missing"
    assert(!CloudProviderBudget::Active());                   // scope restored
}

// During a long shared pause a budgeted call sends nothing and returns at once;
// it neither waits the pause out nor adds a request that would extend it.
void budgetedCallSkipsLongPause() {
    TestDrive drive;
    for (int i = 0; i < 6; ++i) { drive.EndPause(); drive.RateLimited(); }
    assert(drive.PauseMs() == 30000);
    drive.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    const auto start = Clock::now();
    ICloudProvider::ExistsStatus status;
    {
        CloudProviderBudget::Scope steamWaits(5000ms);
        status = drive.CheckExists("1/2/a.bin");
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    assert(took < 500ms);
    assert(status == ICloudProvider::ExistsStatus::Error);
    assert(drive.fake->Count([](const Call&) { return true; }) == 0);
}

// Drive's per-user per-minute query quota only resets after the minute: the
// shared pause must cover it instead of retrying after 1, 2, 4 ... seconds.
void perMinuteQuotaPausesAFullMinute() {
    TestDrive drive;
    const std::string body =
        "{\"error\":{\"code\":403,\"message\":\"Quota exceeded for quota metric 'Total Query "
        "Cost' and limit 'Units per minute per user' of service 'drive.googleapis.com'\","
        "\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}";
    drive.fake->respond = [&](const std::string&, const std::string&) -> HttpResp {
        return {403, body};
    };
    {
        CloudProviderBudget::Scope steamWaits(300ms);   // don't sit out the pause here
        assert(drive.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Error);
    }
    assert(drive.PauseMs() == 60000);
    // An ordinary rate-limit rejection still starts at the short pause.
    TestDrive other;
    other.RateLimited();
    assert(other.PauseMs() == 1000);
}

// When a pause ends while the limit hasn't cleared, waiting threads must not all
// fire at once: one probe goes out and the rest wait for its outcome.
void oneProbeAfterPause() {
    TestDrive drive;
    drive.RateLimited();     // limit seen (pause 1 s) ...
    drive.EndPause();        // ... and the pause is over, with no success since
    drive.fake->respond = [](const std::string&, const std::string&) { return RateLimited403(); };
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; ++i) {
        threads.emplace_back([&drive, i] {
            CloudProviderBudget::Scope steamWaits(1500ms);
            drive.CheckExists("1/2/f" + std::to_string(i) + ".bin");
        });
    }
    for (auto& t : threads) t.join();
    // The probe was rejected, which started a 2 s pause longer than every
    // remaining budget: nobody else sent anything.
    const size_t sent = drive.fake->Count([](const Call&) { return true; });
    if (sent != 1) std::fprintf(stderr, "sent %zu requests after the pause\n", sent);
    assert(sent == 1);

    // Once a request succeeds the limit is cleared and calls flow again.
    TestDrive ok;
    ok.RateLimited();
    ok.EndPause();
    ok.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    std::vector<std::thread> more;
    for (int i = 0; i < 4; ++i)
        more.emplace_back([&ok, i] { ok.CheckExists("1/2/g" + std::to_string(i) + ".bin"); });
    for (auto& t : more) t.join();
    assert(ok.PauseMs() == 0);
    assert(ok.fake->Count([](const Call&) { return true; }) >= 4);
}

// Many threads waiting on a real pause wake together when it ends. Only one may
// probe: a thread that read the clock just before another claimed the probe
// must not see that claim as stale (unsigned wrap) and probe as well.
void manyWaitersStillSendOneProbe() {
    for (int round = 0; round < 3; ++round) {
        TestDrive drive;
        drive.fake->respond = [](const std::string&, const std::string&) { return RateLimited403(); };
        drive.RateLimited();                      // 1 s pause starts now
        const auto pauseEnd = Clock::now() + 1000ms;
        std::vector<std::thread> threads;
        for (int i = 0; i < 30; ++i) {
            threads.emplace_back([&drive, i] {
                CloudProviderBudget::Scope steamWaits(1900ms);   // bail before the next pause ends
                drive.CheckExists("1/2/w" + std::to_string(i) + ".bin");
            });
        }
        for (auto& t : threads) t.join();
        size_t sent = 0;
        for (const auto& call : drive.fake->Snapshot())
            if (call.at >= pauseEnd - 50ms) ++sent;
        if (sent != 1) std::fprintf(stderr, "round %d: %zu requests after the pause\n", round, sent);
        assert(sent == 1);
    }
}

// Steam's job coroutine shares the main thread: an upload batch's scope can open
// inside another RPC's scope and end after it. Neither may inherit the other's
// deadline once that one has ended (it left later Steam calls with 0 ms: a
// failed save upload and "Steam Cloud out of sync" at game exit).
void scopesEndingOutOfOrderLeaveNoDeadline() {
    assert(CloudProviderBudget::RemainingMs() == -1);
    auto rpc = std::make_unique<CloudProviderBudget::Scope>(10000ms);
    auto batch = std::make_unique<CloudProviderBudget::Scope>(90000ms);
    assert(CloudProviderBudget::RemainingMs() <= 10000);         // nested: tighter applies
    rpc.reset();                                                 // the RPC returns first
    assert(CloudProviderBudget::RemainingMs() > 80000);          // the batch keeps its own
    batch.reset();
    assert(CloudProviderBudget::RemainingMs() == -1);            // nothing left behind
}

// A scope whose owner never unwound (a Steam job torn down mid-wait) stops
// limiting the thread once its deadline is long past.
void abandonedScopeStopsLimiting() {
    const long long saved = CloudProviderBudget::StaleAfterMs().exchange(200);
    new CloudProviderBudget::Scope(1ms);   // deliberately never destroyed
    std::this_thread::sleep_for(30ms);
    assert(CloudProviderBudget::RemainingMs() == 0);             // spent, still counted
    std::this_thread::sleep_for(300ms);
    assert(CloudProviderBudget::RemainingMs() == -1);            // long past: ignored
    {
        CloudProviderBudget::Scope next(10000ms);
        assert(CloudProviderBudget::RemainingMs() > 9000);
    }
    CloudProviderBudget::StaleAfterMs().store(saved);
}

void nestedBudgetOnlyTightens() {
    assert(CloudProviderBudget::RemainingMs() == -1);
    CloudProviderBudget::Scope outer(10000ms);
    assert(CloudProviderBudget::RemainingMs() > 9000);
    {
        CloudProviderBudget::Scope inner(1000ms);
        assert(CloudProviderBudget::RemainingMs() <= 1000);
        CloudProviderBudget::Scope looser(60000ms);             // cannot extend
        assert(CloudProviderBudget::RemainingMs() <= 1000);
        assert(CloudProviderBudget::WouldExceed(1500));
        assert(!CloudProviderBudget::WouldExceed(10));
    }
    assert(CloudProviderBudget::RemainingMs() > 9000);
    // Other threads have no budget.
    long long other = 0;
    std::thread([&] { other = CloudProviderBudget::RemainingMs(); }).join();
    assert(other == -1);
}

// Each new rate-limit event doubles the gap between calls (capped), so a backlog
// resumes below the quota instead of tripping it again; successes shrink it
// slowly back to 100 ms.
// Under clasp's quota calls start ~2.8 s apart and successes never shrink the
// gap below that floor; each call is charged its quota-unit cost (a search 100,
// a download 200) against a budget, so a burst of costly calls waits for units.
void claspPacingFloor() {
    TestDrive drive(/*claspPacing=*/true);
    assert(drive.SpacingMs() == GoogleDriveProvider::kClaspRequestSpacingMs);
    for (int i = 0; i < 50; ++i) drive.Succeeded();
    assert(drive.SpacingMs() == GoogleDriveProvider::kClaspRequestSpacingMs);
    assert(TestDrive::Cost("GET", "/drive/v3/files?q=name%3D%27x%27") == 100);
    assert(TestDrive::Cost("GET", "/drive/v3/files/abc?alt=media") == 200);
    assert(TestDrive::Cost("GET", "/drive/v3/files/abc?fields=id") == 5);
    assert(TestDrive::Cost("POST", "/upload/drive/v3/files?uploadType=multipart") == 50);

    // Units budget at 6000 a minute (100 a second) with 100 units in hand: five
    // searches (500 units) need four more seconds of refill.
    TestDrive units(/*claspPacing=*/true);
    units.UseUnits(6000, 100);
    units.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    const auto start = Clock::now();
    units.CheckExists("1/2/a.bin");          // root, account, app, file: four searches
    units.CheckExists("1/2/b.bin");          // one more file search (folders cached)
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    if (took < 3800ms) std::fprintf(stderr, "500 units with 100 in hand took only %lld ms\n", (long long)took.count());
    assert(took >= 3800ms);

    // Saved-up units are capped: after idling, only the burst is available, so
    // spending can't exceed burst + rate in any minute. 100/s, burst 200, idle
    // 3 s: four searches (400) need 2 more seconds (1 s without the cap).
    TestDrive capped(/*claspPacing=*/true);
    capped.UseUnits(6000, 0, 200);
    capped.fake->respond = units.fake->respond;
    capped.Charge("GET", "/drive/v3/files/x?fields=id");   // starts the refill clock
    std::this_thread::sleep_for(3000ms);
    const auto c0 = Clock::now();
    capped.CheckExists("1/2/a.bin");         // four searches
    const auto cappedTook = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - c0);
    if (cappedTook < 1800ms) std::fprintf(stderr, "burst cap not applied: %lld ms\n", (long long)cappedTook.count());
    assert(cappedTook >= 1800ms);

    // A call Steam is waiting on doesn't wait for units past its budget.
    TestDrive budgeted(/*claspPacing=*/true);
    budgeted.UseUnits(600, 0);               // 10 units a second, none in hand: 10 s per search
    budgeted.fake->respond = units.fake->respond;
    const auto t0 = Clock::now();
    ICloudProvider::ExistsStatus st;
    {
        CloudProviderBudget::Scope steamWaits(1000ms);
        st = budgeted.CheckExists("1/2/a.bin");
    }
    assert(Clock::now() - t0 < 2500ms);
    assert(st == ICloudProvider::ExistsStatus::Error);
    assert(budgeted.fake->Count([](const Call&) { return true; }) == 0);
}

// Devices on one Google account share its quota: a per-minute rejection halves
// this device's units rate (floor: half the normal rate), accepted calls raise
// it back slowly.
void unitsRateSharesQuota() {
    TestDrive drive(/*claspPacing=*/true);
    assert(drive.UnitsRate() == GoogleDriveProvider::kClaspUnitsPerMinute);
    drive.PerMinuteQuotaHit();
    assert(drive.UnitsRate() == GoogleDriveProvider::kClaspUnitsPerMinute / 2);
    for (int i = 0; i < 3; ++i) drive.PerMinuteQuotaHit();          // same event: once
    assert(drive.UnitsRate() == GoogleDriveProvider::kClaspUnitsPerMinute / 2);
    drive.EndPause();
    drive.PerMinuteQuotaHit();
    assert(drive.UnitsRate() == GoogleDriveProvider::kMinUnitsPerMinute);   // floor: half the normal rate
    drive.EndPause();
    drive.Succeeded();
    assert(drive.UnitsRate() == GoogleDriveProvider::kMinUnitsPerMinute + 5);
    for (int i = 0; i < 200; ++i) drive.Succeeded();
    assert(drive.UnitsRate() == GoogleDriveProvider::kClaspUnitsPerMinute);
}

void spacingAdaptsToRateLimits() {
    TestDrive drive;
    assert(drive.SpacingMs() == 100);
    drive.RateLimited();
    assert(drive.SpacingMs() == 200);
    for (int i = 0; i < 5; ++i) drive.RateLimited();     // same event: no change
    assert(drive.SpacingMs() == 200);
    drive.EndPause();
    drive.RateLimited();
    assert(drive.SpacingMs() == 400);
    for (int i = 0; i < 10; ++i) { drive.EndPause(); drive.RateLimited(); }
    assert(drive.SpacingMs() == 10000);                  // capped
    drive.Succeeded();
    assert(drive.SpacingMs() < 10000 && drive.SpacingMs() > 9800);   // slow recovery
    for (int i = 0; i < 400; ++i) drive.Succeeded();
    assert(drive.SpacingMs() == 100);
}

// A per-minute quota rejection sets the gap so the calls that got through in
// the last minute would have fit in it: 12 accepted -> one call every ~4.6 s.
void perMinuteQuotaSetsSpacingFromAcceptedCalls() {
    TestDrive drive;
    for (int i = 0; i < 12; ++i) drive.Succeeded();
    drive.PerMinuteQuotaHit();
    const uint32_t gap = drive.SpacingMs();
    if (gap != 60000 / 13) std::fprintf(stderr, "spacing %u ms\n", gap);
    assert(gap == 60000 / 13);
    // Nothing accepted in the last minute: the widest gap.
    TestDrive starved;
    starved.PerMinuteQuotaHit();
    assert(starved.SpacingMs() == 10000);
}

// What a caller Steam is waiting on is told about pacing: nothing when not
// limited; the rest of the pause plus the gaps between calls when limited.
void pacingDelayReportsPauseAndGaps() {
    TestDrive drive;
    assert(drive.PacingDelayMs(2) == 0);
    drive.PerMinuteQuotaHit();                            // 60 s pause, 10 s gap
    const uint64_t during = drive.PacingDelayMs(2);
    assert(during > 69000 && during <= 70000);
    drive.EndPause();
    assert(drive.PacingDelayMs(1) == 0);
    assert(drive.PacingDelayMs(2) == 10000);
    assert(drive.PacingDelayMs(3) == 20000);
}

// Calls keep the adapted gap, and a call Steam is waiting on goes before
// background calls that were already waiting instead of queueing behind them.
void urgentCallGoesBeforeBacklog() {
    TestDrive drive;
    for (int i = 0; i < 3; ++i) { drive.EndPause(); drive.RateLimited(); }
    drive.EndPause();
    drive.Succeeded();                                    // limit cleared, gap stays wide
    const uint32_t gap = drive.SpacingMs();
    assert(gap >= 700 && gap <= 800);
    std::mutex m;
    std::vector<Clock::time_point> sends;
    auto record = [&] {
        std::lock_guard<std::mutex> lock(m);
        sends.push_back(Clock::now());
    };
    assert(drive.Throttle());                              // takes the first slot
    record();
    std::vector<std::thread> backlog;
    for (int i = 0; i < 3; ++i)
        backlog.emplace_back([&] { if (drive.Throttle()) record(); });
    std::this_thread::sleep_for(100ms);                    // backlog is waiting
    const auto start = Clock::now();
    bool urgentSent;
    {
        CloudProviderBudget::Scope steamWaits(1200ms);     // fits one gap, not four
        urgentSent = drive.Throttle();
    }
    const auto urgentAt = Clock::now();
    {
        std::lock_guard<std::mutex> lock(m);
        sends.push_back(urgentAt);
    }
    for (auto& t : backlog) t.join();
    assert(urgentSent);
    assert(urgentAt - start < 1200ms);
    std::sort(sends.begin(), sends.end());
    assert(sends.size() == 5);
    for (size_t i = 1; i < sends.size(); ++i) {
        const auto apart = std::chrono::duration_cast<std::chrono::milliseconds>(sends[i] - sends[i - 1]);
        if (apart.count() + 20 < (long long)gap)
            std::fprintf(stderr, "calls %zu and %zu only %lld ms apart\n", i - 1, i, (long long)apart.count());
        assert(apart.count() + 20 >= (long long)gap);
    }
    // The urgent call was the second send, before the whole backlog.
    assert(sends[1] == urgentAt);
}

// Shutting down while rate limited: nothing more is sent (it would only be
// rejected), and calls fail at once. Runs last: the stop flag is process-wide.
void shutdownWhileRateLimitedSendsNothing() {
    TestDrive drive;
    drive.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    drive.RateLimited();
    drive.Succeeded();                  // an in-flight request lands during the pause
    CloudProviderStop::Request();
    const auto start = Clock::now();
    assert(drive.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Error);
    const uint8_t data[] = {1, 2, 3};
    assert(!drive.Upload("1/2/blobs/a.bin", data, sizeof(data)));
    assert(Clock::now() - start < 500ms);
    assert(drive.fake->Count([](const Call&) { return true; }) == 0);
    // Not rate limited: requests still go out at shutdown (final uploads).
    TestDrive clear;
    clear.fake->respond = drive.fake->respond;
    assert(clear.CheckExists("1/2/a.bin") == ICloudProvider::ExistsStatus::Missing);
    assert(clear.fake->Count([](const Call&) { return true; }) >= 1);
}

// A call already waiting for its send slot when another call is rejected must
// not go out during the pause that rejection starts (it would only be rejected
// too): it waits the pause out like any other call.
void callWaitingForSlotHonoursNewPause() {
    TestDrive drive;
    for (int i = 0; i < 2; ++i) { drive.EndPause(); drive.RateLimited(); }
    drive.EndPause();
    drive.Succeeded();                                     // limit cleared, ~400 ms gap
    assert(drive.Throttle());                              // takes the first slot
    Clock::time_point sentAt{};
    std::thread waiter([&] { if (drive.Throttle()) sentAt = Clock::now(); });
    std::this_thread::sleep_for(100ms);                    // waiter is waiting for its slot
    const auto rejectedAt = Clock::now();
    drive.RateLimited();                                   // new event: 1 s pause
    waiter.join();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(sentAt - rejectedAt);
    if (waited < 950ms) std::fprintf(stderr, "sent %lld ms into a 1000 ms pause\n", (long long)waited.count());
    assert(waited >= 950ms);
}

// At shutdown the same holds: calls queued for a slot fail instead of sending.
void queuedCallsFailAtShutdownOnceLimited() {
    TestDrive drive;
    for (int i = 0; i < 2; ++i) { drive.EndPause(); drive.RateLimited(); }
    drive.EndPause();
    drive.Succeeded();
    assert(drive.Throttle());
    std::atomic<int> sent{0};
    std::vector<std::thread> queued;
    for (int i = 0; i < 5; ++i)
        queued.emplace_back([&] { if (drive.Throttle()) ++sent; });
    // Runs after the stop flag is set (process-wide), so slots are 100 ms
    // apart: reject before the first queued slot opens.
    std::this_thread::sleep_for(20ms);
    CloudProviderStop::Request();
    drive.RateLimited();                                   // first rejection during shutdown
    const auto start = Clock::now();
    for (auto& t : queued) t.join();
    assert(sent == 0);
    assert(Clock::now() - start < 500ms);
}

// Threads that miss the folder cache together look each folder up once: the
// rest wait for that lookup instead of queueing duplicates.
void concurrentLookupsOfOneFolderSendOne() {
    TestDrive drive;
    drive.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; ++i)
        threads.emplace_back([&drive, i] { drive.CheckExists("1/2/f" + std::to_string(i) + ".bin"); });
    for (auto& t : threads) t.join();
    auto lookups = [&](const char* name) {
        return drive.fake->Count([&](const Call& c) { return Has(c.path, name); });
    };
    const size_t root = lookups("name%3D%27CloudRedirect%27");
    const size_t acct = lookups("name%3D%271%27");
    const size_t app = lookups("name%3D%272%27");
    if (root != 1 || acct != 1 || app != 1)
        std::fprintf(stderr, "folder lookups: root %zu, account %zu, app %zu\n", root, acct, app);
    assert(root == 1 && acct == 1 && app == 1);
}

// A background lookup can hold a folder's lookup slot through a whole
// rate-limit pause. A call Steam is waiting on must not queue behind it past its
// budget (that held Steam's thread for 79 s): it gives up and reports an error.
void budgetedLookupDoesNotWaitBehindPausedLookup() {
    TestDrive drive;
    drive.fake->respond = [](const std::string&, const std::string& path) -> HttpResp {
        if (auto known = KnownFolders(path); known.status) return known;
        return Json200("{\"files\":[]}");
    };
    drive.RateLimited();                                   // 1 s pause starts now
    std::thread background([&] { drive.CheckExists("1/2/a.bin"); });   // takes the slot, waits out the pause
    std::this_thread::sleep_for(50ms);
    const auto start = Clock::now();
    ICloudProvider::ExistsStatus status;
    {
        CloudProviderBudget::Scope steamWaits(300ms);
        status = drive.CheckExists("1/2/b.bin");
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    background.join();
    if (took >= 600ms) std::fprintf(stderr, "budgeted lookup waited %lld ms\n", (long long)took.count());
    assert(took < 600ms);
    assert(status == ICloudProvider::ExistsStatus::Error);
}

bool IsSearch(const Call& c) { return Has(c.path, "/drive/v3/files?q="); }

// Answers for a small Drive: account 1, app 2, a blob folder for "f", and
// metadata reads of those folders (as a remembered-folder check sends).
HttpResp SmallDrive(const std::string& path, const std::string& accountFolderName = "1") {
    if (Has(path, "?fields=id,name,trashed,parents")) {
        auto meta = [](const std::string& name, const std::string& parent) {
            return Json200("{\"name\":\"" + name + "\",\"trashed\":false,\"parents\":[\"" +
                           parent + "\"]}");
        };
        if (Has(path, "/files/root-id?")) return meta("CloudRedirect", "my-drive");
        if (Has(path, "/files/acct-id?")) return meta(accountFolderName, "root-id");
        if (Has(path, "/files/app-id?")) return meta("2", "acct-id");
        return {404, "{}"};
    }
    if (auto known = KnownFolders(path); known.status) return known;
    if (Has(path, "name%3D%27blobs%27")) return Folder("blobs-id");
    if (Has(path, "name%3D%27f%27")) return Folder("f-id");
    return Json200("{\"files\":[]}");
}

const std::string kBlobSha = "0123456789abcdef0123456789abcdef01234567";

// A save blob found once is downloaded by its Drive id afterwards, with no
// search; a 404 on that id (blob deleted) falls back to the search. Save lists
// (mutable) always search, so duplicate copies keep being settled.
void knownIdOnlyForBlobs() {
    TestDrive drive;
    std::atomic<bool> stale{false};
    drive.fake->respond = [&](const std::string&, const std::string& path) -> HttpResp {
        if (Has(path, "/files/file-1?alt=media")) return stale ? HttpResp{404, "{}"} : Json200("v1");
        if (Has(path, "/files/file-2?alt=media")) return Json200("v2");
        if (Has(path, "/files/state-1?alt=media")) return Json200("state");
        if (Has(path, "name%3D%27" + kBlobSha + "%27")) return Folder(stale ? "file-2" : "file-1");
        if (Has(path, "state.cloudredirect")) return Folder("state-1");
        return SmallDrive(path);
    };
    const std::string blob = "1/2/blobs/f/" + kBlobSha;
    std::vector<uint8_t> out;
    assert(drive.Download(blob, out));
    const size_t searchesFirst = drive.fake->Count(IsSearch);
    assert(drive.Download(blob, out));
    assert(drive.fake->Count(IsSearch) == searchesFirst);          // known id, no search
    assert(std::string(out.begin(), out.end()) == "v1");
    stale = true;                                                    // blob deleted, re-uploaded
    assert(drive.Download(blob, out));
    assert(std::string(out.begin(), out.end()) == "v2");
    assert(drive.fake->Count(IsSearch) == searchesFirst + 1);      // one search to re-find it
    // The save list searches every time.
    assert(drive.Download("1/2/state.cloudredirect", out));
    const size_t before = drive.fake->Count(IsSearch);
    assert(drive.Download("1/2/state.cloudredirect", out));
    assert(drive.fake->Count(IsSearch) == before + 1);
}

size_t FolderSearches(TestDrive& d) {
    return d.fake->Count([](const Call& c) { return IsSearch(c) && Has(c.path, "mimeType%3D%27application"); });
}
size_t FolderChecks(TestDrive& d) {
    return d.fake->Count([](const Call& c) { return Has(c.path, "?fields=id,name,trashed,parents"); });
}

// Folder ids remembered by one session are checked once (a metadata read, not
// a search) and reused by the next session with the same sign-in; ignored after
// signing in to another account; and a folder changed on Drive since (renamed
// by a duplicate merge) is searched for again instead of trusted.
void rememberedIdsSurviveRestart() {
    const std::string path = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") +
                             "/cr_gdrive_ids_test.json";
    std::remove(path.c_str());
    auto respond = [](const std::string&, const std::string& p) { return SmallDrive(p); };
    {
        TestDrive first;
        first.SetIdCachePath(path);
        first.fake->respond = respond;
        first.CheckExists("1/2/a.bin");                              // finds root, account, app
        first.SaveIds();
    }
    TestDrive second;
    second.SetIdCachePath(path);
    second.fake->respond = respond;
    second.LoadIds();
    second.CheckExists("1/2/b.bin");
    second.CheckExists("1/2/c.bin");
    if (FolderSearches(second) != 0)
        std::fprintf(stderr, "restarted session searched %zu folders\n", FolderSearches(second));
    assert(FolderSearches(second) == 0);
    assert(FolderChecks(second) == 3);                               // each checked once
    TestDrive other;                                                 // different account
    other.SetIdCachePath(path);
    other.SetRefreshToken("someone-else");
    other.fake->respond = respond;
    other.LoadIds();
    other.CheckExists("1/2/b.bin");
    assert(FolderSearches(other) == 3 && FolderChecks(other) == 0);
    TestDrive merged;                                                // account folder renamed on Drive
    merged.SetIdCachePath(path);
    merged.fake->respond = [](const std::string&, const std::string& p) { return SmallDrive(p, "1 (merged)"); };
    merged.LoadIds();
    merged.CheckExists("1/2/b.bin");
    assert(FolderSearches(merged) >= 1);                             // account folder searched again
    std::remove(path.c_str());
}

// Folders this session created aren't remembered: a concurrent creation on
// another device may win, and this copy then gets merged away.
void createdFoldersNotRemembered() {
    const std::string path = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") +
                             "/cr_gdrive_ids_created.json";
    std::remove(path.c_str());
    TestDrive drive;
    drive.SetIdCachePath(path);
    drive.fake->respond = [](const std::string& method, const std::string& p) -> HttpResp {
        if (method == "POST" && Has(p, "/drive/v3/files?fields=id")) return Json200("{\"id\":\"new-folder\"}");
        if (Has(p, "name%3D%27blobs%27")) return Json200("{\"files\":[]}");   // missing: gets created
        return SmallDrive(p);
    };
    const uint8_t data[] = {1};
    drive.Upload("1/2/blobs/x.bin", data, sizeof(data));
    drive.SaveIds();
    std::ifstream in(path, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(saved.find("root-id") != std::string::npos);              // found by search: kept
    assert(saved.find("new-folder") == std::string::npos);           // created here: not kept
    in.close();
    std::remove(path.c_str());
}

// Stats calls (low priority) wait for every other call: a save call that starts
// waiting after a stats call still goes first.
void lowPriorityGoesLast() {
    TestDrive drive;
    for (int i = 0; i < 2; ++i) { drive.EndPause(); drive.RateLimited(); }
    drive.EndPause();
    drive.Succeeded();                                      // ~400 ms gap
    assert(drive.Throttle());                               // takes the first slot
    Clock::time_point statsAt{}, saveAt{};
    std::thread stats([&] {
        CloudProviderPriority::LowScope statsCanWait;
        if (drive.Throttle()) statsAt = Clock::now();
    });
    std::this_thread::sleep_for(50ms);                      // stats is already waiting
    std::thread save([&] { if (drive.Throttle()) saveAt = Clock::now(); });
    stats.join();
    save.join();
    assert(saveAt != Clock::time_point{} && statsAt != Clock::time_point{});
    assert(saveAt < statsAt);
}

// A new save blob (named by its SHA) is searched for once (does it exist?) and
// then created, with no second lookup before or duplicate check after.
void newBlobUploadSearchesOnce() {
    TestDrive drive;
    drive.fake->respond = [](const std::string& method, const std::string& path) -> HttpResp {
        if (method == "POST" && Has(path, "/upload/drive/v3/files"))
            return Json200("{\"id\":\"new-blob\"}");
        return SmallDrive(path);
    };
    ICloudProvider::UploadItem item;
    item.path = "1/2/blobs/f/" + kBlobSha;
    item.data = {1, 2, 3};
    assert(drive.UploadBatch({item}));
    const size_t blobSearches = drive.fake->Count([](const Call& c) {
        return IsSearch(c) && Has(c.path, "name%3D%27" + kBlobSha + "%27");
    });
    if (blobSearches != 1) std::fprintf(stderr, "new blob searched %zu times\n", blobSearches);
    assert(blobSearches == 1);
    assert(drive.fake->Count(IsFileUpload) == 1);
}

// A save (critical) goes before Steam calls that were already waiting, e.g.
// other games' changelist checks competing with an upload for the quota.
void saveGoesBeforeSteamChecks() {
    TestDrive drive;
    for (int i = 0; i < 2; ++i) { drive.EndPause(); drive.RateLimited(); }
    drive.EndPause();
    drive.Succeeded();                                      // ~400 ms gap
    assert(drive.Throttle());                               // takes the first slot
    Clock::time_point checkAt{}, saveAt{};
    std::thread check([&] {
        CloudProviderPriority::Scope steamWaits;
        if (drive.Throttle()) checkAt = Clock::now();
    });
    std::this_thread::sleep_for(50ms);                      // the check is already waiting
    std::thread save([&] {
        CloudProviderPriority::CriticalScope saving;
        if (drive.Throttle()) saveAt = Clock::now();
    });
    check.join();
    save.join();
    assert(saveAt != Clock::time_point{} && checkAt != Clock::time_point{});
    assert(saveAt < checkAt);
}

void simultaneousRejectionsCountOnce() {
    TestDrive drive;
    for (int i = 0; i < 8; ++i) drive.RateLimited();   // one burst of in-flight rejections
    assert(drive.PauseMs() == 1000);
    drive.EndPause();                                   // rejected again after the pause
    drive.RateLimited();
    assert(drive.PauseMs() == 2000);
    for (int i = 0; i < 10; ++i) { drive.EndPause(); drive.RateLimited(); }
    assert(drive.PauseMs() == 30000);                   // capped
    drive.Succeeded();                                  // sent before the pause began
    assert(drive.PauseMs() == 30000);                   // still limited
    drive.EndPause();
    drive.Succeeded();                                  // sent after it: limit cleared
    assert(drive.PauseMs() == 0);
}
}

int main() {
    failedFolderLookupIsNeitherMissingNorCreated();
    failedFileLookupDoesNotCreateSecondCopy();
    simultaneousRejectionsCountOnce();
    spacingAdaptsToRateLimits();
    claspPacingFloor();
    unitsRateSharesQuota();
    lowPriorityGoesLast();
    saveGoesBeforeSteamChecks();
    knownIdOnlyForBlobs();
    rememberedIdsSurviveRestart();
    createdFoldersNotRemembered();
    newBlobUploadSearchesOnce();
    concurrentLookupsOfOneFolderSendOne();
    budgetedLookupDoesNotWaitBehindPausedLookup();
    perMinuteQuotaSetsSpacingFromAcceptedCalls();
    pacingDelayReportsPauseAndGaps();
    urgentCallGoesBeforeBacklog();
    rateLimitPausesEveryThread();
    nestedBudgetOnlyTightens();
    scopesEndingOutOfOrderLeaveNoDeadline();
    abandonedScopeStopsLimiting();
    steamWaitBudgetBoundsRateLimitedCall();
    budgetedCallSkipsLongPause();
    perMinuteQuotaPausesAFullMinute();
    oneProbeAfterPause();
    manyWaitersStillSendOneProbe();
    callWaitingForSlotHonoursNewPause();
    shutdownWhileRateLimitedSendsNothing();
    queuedCallsFailAtShutdownOnceLimited();
    std::puts("gdrive_provider_tests passed");
}
