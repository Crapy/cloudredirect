#pragma once
// Base class for OAuth2 cloud providers (Google Drive, OneDrive).
// Handles token refresh, API throttling, and authenticated redirects.

#include "cloud_provider.h"
#include "http_util.h"

#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <limits>
#include <string>
#include <vector>
#include <cstdint>

// Global counter of HTTP 429/403 rate-limit hits, incremented in ApiRequest.
// Read/reset per batch in UploadBatch for throughput telemetry.
extern std::atomic<uint64_t> g_rateLimitHits;

// Max bytes in flight in UploadBatch (config.json "upload_inflight_mb", default
// 24 MB). Lower keeps each large blob above the request receive timeout.
extern std::atomic<uint64_t> g_uploadInFlightCapBytes;

struct TransportOptions {
    bool allowInsecureHttp = false;   // permit plaintext http:// (LAN MinIO/Garage)
    bool allowInsecureTls  = false;   // skip TLS cert verification (self-signed)
    std::string caCertPath;           // custom CA bundle for internal CAs
    // Least time, in ms, to wait for the reply to a request that sends a body
    // (an upload); 0 keeps the transport's default (10 s on Windows). pCloud
    // stores an upload before it answers and often takes longer than that.
    uint32_t uploadReplyTimeoutMs = 0;
};

class IHttpTransport {
public:
    virtual ~IHttpTransport() = default;

    // Initialize the transport (e.g., open WinHTTP session, call curl_global_init).
    // Called once during CloudProviderBase::Init.
    virtual bool Init() = 0;

    // Tear down the transport (e.g., close WinHTTP session).
    virtual void Shutdown() = 0;

    // Returns true if the transport is ready to make requests.
    virtual bool IsReady() const = 0;

    // Apply insecure-mode options. Default no-op keeps HTTPS-only, verified TLS.
    virtual void SetOptions(const TransportOptions&) {}

    // Execute an HTTPS request to host+path. Returns status code + body.
    // method: "GET", "POST", "PUT", "DELETE", "PATCH"
    virtual HttpUtil::HttpResp Request(const char* method, const char* host,
                                       const std::string& path,
                                       const std::string& body,
                                       const std::vector<std::string>& headers) = 0;

    // Execute an HTTPS request to an arbitrary full URL.
    // Used for CDN redirect targets and upload session URLs.
    virtual HttpUtil::HttpResp RequestUrl(const char* method, const std::string& fullUrl,
                                          const std::string& body,
                                          const std::vector<std::string>& headers) = 0;

    // Authenticated GET that handles 302 redirects by stripping the auth header
    // before following (required by OneDrive /content downloads where the CDN
    // rejects Bearer tokens). On 200: returns body directly. On 302: follows
    // Location without auth header.
    virtual HttpUtil::HttpResp AuthenticatedGetWithRedirect(const std::string& host,
                                                            const std::string& path,
                                                            const std::string& authHeader) = 0;
};

class ITokenStore {
public:
    virtual ~ITokenStore() = default;

    // Read token JSON from the given path. Returns empty string on failure.
    // Implementation handles decryption/keyring lookup internally.
    virtual std::string Read(const std::string& path) = 0;

    // Write token JSON to the given path. Returns true on success.
    // Implementation handles encryption/keyring storage internally.
    virtual bool Write(const std::string& path, const std::string& json) = 0;

    // Returns true if the token store uses encryption (DPAPI, keyring).
    // If false, tokens are stored as plaintext files (0600 perms on Linux).
    virtual bool IsEncryptionAvailable() const = 0;
};

std::unique_ptr<IHttpTransport> CreateHttpTransport(const char* logTag);
std::unique_ptr<ITokenStore> CreateTokenStore();

class CloudProviderBase : public ICloudProvider {
public:
    virtual ~CloudProviderBase() = default;

    // Callback invoked when token refresh fails permanently (refresh-token
    // rejected). Wired by the factory so this layer does not reverse-depend
    // on cloud_storage.
    using AuthFailureCallback = std::function<void(const std::string&)>;
    void SetAuthFailureCallback(AuthFailureCallback cb) {
        m_authFailureCb = std::move(cb);
    }

    // ICloudProvider shared implementations
    bool Init(const std::string& configPath) override;
    void Shutdown() override;
    bool IsAuthenticated() const override;
    uint64_t PacingDelayMs(int calls) const override;

    // Utility

    // Sentinel returned in appId for account-only prefix paths like "{accountId}/".
    static constexpr uint32_t kNoAppId = (std::numeric_limits<uint32_t>::max)();

    // Parse "{accountId}/{appId}/rest/of/path" into components.
    static bool ParsePath(const std::string& path,
                          uint32_t& accountId, uint32_t& appId,
                          std::string& relFilename);

protected:
    // Subclass must implement these

    virtual const char* LogTag() const = 0;
    virtual const char* ProviderTag() const = 0;
    virtual const char* TokenEndpointHost() const = 0;
    virtual const char* TokenEndpointPath() const = 0;
    virtual std::string BuildRefreshBody(const std::string& refreshToken) const = 0;
    virtual const char* AuthFailureName() const = 0;
    virtual const char* ApiHost() const = 0;
    virtual bool IsRateLimited(int status, const std::string& body) const = 0;

    // False for a provider whose OAuth access token never expires and comes
    // with no refresh token (pCloud). Its token file then needs only an
    // access_token, which is never refreshed.
    virtual bool TokensExpire() const { return true; }
    // The token file's full JSON, after LoadTokens read it, for fields of the
    // provider's own (pCloud: the API host of the account's region).
    virtual void OnTokensLoaded(const std::string& /*tokenJson*/) {}

    // Shared state

    struct Tokens {
        std::string access;
        std::string refresh;
        int64_t expiresAt = 0;
    };

    Tokens m_tok;
    std::string m_tokenPath;
    mutable std::mutex m_mtx;
    std::condition_variable m_refreshCv;
    bool m_refreshing = false;
    int64_t m_lastRefreshFailTime = 0;
    static constexpr int64_t REFRESH_BACKOFF_SECS = 30;
    std::atomic<uint64_t> m_lastApiCallTick{0};
    // Shared rate-limit cooldown (steady-clock ms). One throttled response
    // pauses every thread's next call, instead of each thread backing off
    // alone while the others keep sending and keep the limit tripped.
    std::atomic<uint64_t> m_cooldownUntilTick{0};
    std::atomic<uint32_t> m_cooldownMs{0};
    static constexpr uint32_t kMinCooldownMs = 1000;
    static constexpr uint32_t kMaxCooldownMs = 30000;
    // After a pause, until a request succeeds again, one request goes first as
    // a probe and the rest wait for its outcome: every waiting thread firing at
    // once when the pause ends re-trips the limit. A probe with no outcome
    // (a timeout) is replaced after kProbeTimeoutMs.
    std::atomic<uint64_t> m_probeClaimedTick{0};
    static constexpr uint64_t kProbeTimeoutMs = 20000;
    // Minimum gap between calls, adapted to the provider's quota. Each new
    // rate-limit event at least doubles it; a per-minute quota rejection sets it
    // to fit the calls the provider accepted in the minute before it. Each
    // success shrinks it by 1/64, so it creeps back up to the limit over minutes.
    // Without it a backlog resumes at the full rate the moment the limit clears
    // and trips it again within seconds.
    std::atomic<uint32_t> m_spacingMs{kMinSpacingMs};
    static constexpr uint32_t kMinSpacingMs = 100;   // 10 req/s, Google's soft limit
    // The narrowest gap this provider ever uses: a known per-minute request
    // quota becomes a floor, so calls stay under it instead of finding it by
    // rejection (each rejection pauses everything for a minute).
    std::atomic<uint32_t> m_minSpacingMs{kMinSpacingMs};
    void SetMinSpacing(uint32_t ms) {
        m_minSpacingMs.store(ms, std::memory_order_release);
        m_spacingMs.store(ms, std::memory_order_release);
    }
    // Extra per-request throttling a provider needs on top of the shared gap
    // (e.g. a quota charged in cost units per call type). False: don't send.
    virtual bool ThrottleQuery(const std::string& /*method*/, const std::string& /*path*/) {
        return true;
    }
    // A new per-minute quota rejection (once per event), and an accepted call.
    virtual void OnQuotaRejected() {}
    virtual void OnRequestAccepted() {}
    static constexpr uint32_t kMaxSpacingMs = 10000;
    // When recent calls were accepted (ring), for the per-minute estimate.
    std::mutex m_acceptedMutex;
    uint64_t m_acceptedTicks[128] = {};
    size_t m_acceptedNext = 0;
    uint32_t AcceptedInLastMinute(uint64_t now);
    // Calls Steam is waiting on (budget set) that are waiting for a send slot.
    // Background calls let them go first, so a backlog can't push them past
    // their budget.
    std::atomic<int> m_urgentWaiters{0};
    // Calls of normal priority waiting for a slot; low-priority calls go after them.
    std::atomic<int> m_normalWaiters{0};
    std::atomic<int> m_criticalWaiters{0};   // save calls waiting; everything else yields
    bool m_initialized = false;
    AuthFailureCallback m_authFailureCb;

    std::unique_ptr<IHttpTransport> m_transport;
    std::unique_ptr<ITokenStore> m_tokenStore;

    // Shared methods

    // Waits out any shared cooldown, then keeps calls at least 100 ms apart.
    // Returns false, without waiting, when the cooldown would outlast this
    // thread's CloudProviderBudget: the caller must then not send the request.
    bool ThrottleApiCall();
    // Report each API response: a rate-limited one starts or extends the shared
    // cooldown (1 s, doubling to 30 s while rejections continue); any other
    // response resets the escalation. minPauseMs raises this pause to at least
    // that long (a per-minute quota only resets after the minute).
    void NoteRateLimited(uint32_t minPauseMs = 0);
    // A per-minute quota (Drive: "Units per minute per user"): pausing for less
    // than the window only repeats the rejection.
    static bool IsPerMinuteQuota(const std::string& body);
    static constexpr uint32_t kPerMinuteQuotaPauseMs = 60000;
    void NoteRequestSucceeded();
    bool LoadTokens();
    bool SaveTokens();
    bool TokenValid() const;
    std::string GetAccessToken();

    // Authenticated API GET with retry on rate limit (3 attempts + final).
    HttpUtil::HttpResp ApiGet(const std::string& path);
    // Authenticated API request with retry on rate limit.
    HttpUtil::HttpResp ApiRequest(const char* method, const std::string& path,
                                  const std::string& body = {},
                                  const std::string& contentType = "application/json");

    // Convenience wrappers that delegate to transport
    HttpUtil::HttpResp Request(const char* method, const char* host,
                               const std::string& path,
                               const std::string& body = {},
                               const std::vector<std::string>& hdrs = {});

    HttpUtil::HttpResp RequestUrl(const char* method, const std::string& fullUrl,
                                  const std::string& body = {},
                                  const std::vector<std::string>& hdrs = {});

    HttpUtil::HttpResp AuthenticatedGetWithRedirect(const std::string& path);

private:
    bool InitSession(const std::string& tokenPath);
    bool RefreshAccessToken();
};
