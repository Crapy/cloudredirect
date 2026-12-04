// Google Drive provider against a scripted transport:
//  - a failed lookup (rate limited, server error) is neither "missing" nor a
//    reason to create a folder or a second copy of a file;
//  - one rate-limited response pauses every thread (shared cooldown), and a
//    burst of simultaneous rejections counts as one event.
#include "google_drive_provider.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <functional>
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
    TestDrive() {
        auto transport = std::make_unique<FakeTransport>();
        fake = transport.get();
        m_transport = std::move(transport);
        m_tok.access = "test-access";
        m_tok.refresh = "test-refresh";
        m_tok.expiresAt = (int64_t)time(nullptr) + 3600;
        m_initialized = true;
    }
    void RateLimited() { NoteRateLimited(); }
    void Succeeded() { NoteRequestSucceeded(); }
    uint32_t PauseMs() const { return m_cooldownMs.load(); }
    void EndPause() { m_cooldownUntilTick.store(0); }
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

void simultaneousRejectionsCountOnce() {
    TestDrive drive;
    for (int i = 0; i < 8; ++i) drive.RateLimited();   // one burst of in-flight rejections
    assert(drive.PauseMs() == 1000);
    drive.EndPause();                                   // rejected again after the pause
    drive.RateLimited();
    assert(drive.PauseMs() == 2000);
    for (int i = 0; i < 10; ++i) { drive.EndPause(); drive.RateLimited(); }
    assert(drive.PauseMs() == 30000);                   // capped
    drive.Succeeded();
    assert(drive.PauseMs() == 0);
}
}

int main() {
    failedFolderLookupIsNeitherMissingNorCreated();
    failedFileLookupDoesNotCreateSecondCopy();
    simultaneousRejectionsCountOnce();
    rateLimitPausesEveryThread();
    std::puts("gdrive_provider_tests passed");
}
