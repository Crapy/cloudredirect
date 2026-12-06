// Shared OAuth2 provider logic.

#include "cloud_provider_base.h"
#include "json.h"
#include "log.h"

#include <charconv>
#include <ctime>
#include <thread>
#include <chrono>
#include <atomic>
#include <random>

using HttpUtil::HttpResp;

// HTTP 429/403 hit counter for batch throughput telemetry.
std::atomic<uint64_t> g_rateLimitHits{0};

// In-flight upload byte cap (see header). Default 24 MB; overridden from
// config.json "upload_inflight_mb" at DLL init.
std::atomic<uint64_t> g_uploadInFlightCapBytes{24ull << 20};

// ── ParsePath ──────────────────────────────────────────────────────────────

bool CloudProviderBase::ParsePath(const std::string& path,
                                   uint32_t& accountId, uint32_t& appId,
                                   std::string& relFilename) {
    size_t s1 = path.find('/');
    size_t accountEnd = (s1 != std::string::npos) ? s1 : path.size();
    auto r1 = std::from_chars(path.data(), path.data() + accountEnd, accountId);
    if (r1.ec != std::errc{}) return false;
    if (r1.ptr != path.data() + accountEnd) return false;

    if (s1 == std::string::npos || s1 + 1 >= path.size()) {
        appId = kNoAppId;
        relFilename.clear();
        return true;
    }

    size_t s2 = path.find('/', s1 + 1);
    size_t appEnd = (s2 != std::string::npos) ? s2 : path.size();
    auto r2 = std::from_chars(path.data() + s1 + 1, path.data() + appEnd, appId);
    if (r2.ec != std::errc{}) return false;
    if (r2.ptr != path.data() + appEnd) return false;
    if (appId == kNoAppId) return false;  // reserved sentinel must not collide

    relFilename = (s2 != std::string::npos && s2 + 1 < path.size())
                  ? path.substr(s2 + 1) : std::string();
    return true;
}

// ── ThrottleApiCall ────────────────────────────────────────────────────────

static uint64_t SteadyNowMs() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool CloudProviderBase::IsPerMinuteQuota(const std::string& body) {
    return body.find("per minute") != std::string::npos;
}

void CloudProviderBase::NoteRateLimited(uint32_t minPauseMs) {
    const uint64_t now = SteadyNowMs();
    // Rejections of requests sent before the current pause began are the same
    // event, not a new one: only escalate once the previous pause has ended.
    uint32_t pause = m_cooldownMs.load(std::memory_order_acquire);
    if (now >= m_cooldownUntilTick.load(std::memory_order_acquire)) {
        uint32_t next;
        do {
            next = pause ? (std::min)(pause * 2, kMaxCooldownMs) : kMinCooldownMs;
            next = (std::max)(next, minPauseMs);
        } while (!m_cooldownMs.compare_exchange_weak(pause, next,
                     std::memory_order_acq_rel, std::memory_order_acquire));
        if (next != pause)
            LOG("%s Rate limited: pausing all requests for %u ms", LogTag(), next);
        pause = next;
        // Also slow the steady rate for after the pause: at least double it and,
        // for a per-minute quota, fit the calls accepted in the last minute into
        // a minute (whatever got through is about what the quota allows now).
        uint32_t floorMs = 0;
        uint32_t accepted = 0;
        if (minPauseMs >= kPerMinuteQuotaPauseMs) {
            accepted = AcceptedInLastMinute(now);
            floorMs = 60000 / (accepted + 1);
        }
        uint32_t spacing = m_spacingMs.load(std::memory_order_acquire);
        uint32_t slower;
        do {
            slower = (std::min)((std::max)(spacing * 2, floorMs), kMaxSpacingMs);
        } while (!m_spacingMs.compare_exchange_weak(spacing, slower,
                     std::memory_order_acq_rel, std::memory_order_acquire));
        if (minPauseMs >= kPerMinuteQuotaPauseMs) OnQuotaRejected();
        if (slower != spacing) {
            if (minPauseMs >= kPerMinuteQuotaPauseMs)
                LOG("%s Spacing requests %u ms apart (%u accepted in the last minute)",
                    LogTag(), slower, accepted);
            else
                LOG("%s Spacing requests %u ms apart", LogTag(), slower);
        }
    }
    if (!pause) pause = kMinCooldownMs;
    const uint64_t until = now + pause;
    uint64_t current = m_cooldownUntilTick.load(std::memory_order_acquire);
    while (current < until &&
           !m_cooldownUntilTick.compare_exchange_weak(current, until,
               std::memory_order_acq_rel, std::memory_order_acquire)) {}
    m_probeClaimedTick.store(0, std::memory_order_release);  // next probe after this pause
}

void CloudProviderBase::NoteRequestSucceeded() {
    // A success that lands during a pause was sent before the rejection that
    // started it: the limit hasn't cleared, so keep the limited state (and the
    // probe) until a request sent after the pause succeeds.
    if (SteadyNowMs() >= m_cooldownUntilTick.load(std::memory_order_acquire)) {
        m_cooldownMs.store(0, std::memory_order_release);
        m_probeClaimedTick.store(0, std::memory_order_release);
    }
    OnRequestAccepted();
    {
        std::lock_guard<std::mutex> lock(m_acceptedMutex);
        m_acceptedTicks[m_acceptedNext] = SteadyNowMs();
        m_acceptedNext = (m_acceptedNext + 1) % (sizeof(m_acceptedTicks) / sizeof(m_acceptedTicks[0]));
    }
    // Recover throughput slowly: 1/64 per success, so the gap halves after
    // about 44 accepted calls (several minutes when the quota is tight).
    uint32_t spacing = m_spacingMs.load(std::memory_order_acquire);
    uint32_t faster;
    do {
        faster = (std::max)(spacing - spacing / 64, m_minSpacingMs.load(std::memory_order_acquire));
        if (faster == spacing) break;
    } while (!m_spacingMs.compare_exchange_weak(spacing, faster,
                 std::memory_order_acq_rel, std::memory_order_acquire));
}

uint64_t CloudProviderBase::PacingDelayMs(int calls) const {
    const uint64_t now = SteadyNowMs();
    const uint64_t until = m_cooldownUntilTick.load(std::memory_order_acquire);
    uint64_t delay = now < until ? until - now : 0;
    if (calls > 1) {
        const uint32_t gap = m_spacingMs.load(std::memory_order_acquire);
        if (gap > kMinSpacingMs) delay += (uint64_t)gap * (uint64_t)(calls - 1);
    }
    return delay;
}

uint32_t CloudProviderBase::AcceptedInLastMinute(uint64_t now) {
    std::lock_guard<std::mutex> lock(m_acceptedMutex);
    uint32_t n = 0;
    for (uint64_t tick : m_acceptedTicks)
        if (tick != 0 && tick <= now && now - tick < 60000) ++n;
    return n;
}

bool CloudProviderBase::ThrottleApiCall() {
    using namespace std::chrono;
    for (;;) {   // repeats when a pause begins while this call waits for its slot
        // Wait out a shared rate-limit pause first (not at shutdown: exit must not
        // wait up to 30 s; requests then fail fast instead). A thread Steam is
        // waiting on gives up instead of outlasting its budget.
        for (;;) {
            if (CloudProviderStop::Requested()) {
                // Don't spend shutdown sending requests the provider is sure to
                // reject; pending uploads stay journaled for the next start.
                if (m_cooldownMs.load(std::memory_order_acquire) != 0 ||
                    SteadyNowMs() < m_cooldownUntilTick.load(std::memory_order_acquire)) {
                    static std::atomic<bool> logged{false};
                    if (!logged.exchange(true))
                        LOG("%s Shutting down while rate limited; not sending further requests",
                            LogTag());
                    return false;
                }
                break;
            }
            const uint64_t until = m_cooldownUntilTick.load(std::memory_order_acquire);
            const uint64_t now = SteadyNowMs();
            if (now < until) {
                if (CloudProviderBudget::WouldExceed((long long)(until - now))) {
                    LOG("%s Rate-limit pause (%llu ms left) outlasts the time Steam can wait; "
                        "not sending", LogTag(), (unsigned long long)(until - now));
                    return false;
                }
                std::this_thread::sleep_for(milliseconds((std::min)(until - now, (uint64_t)250)));
                continue;
            }
            // Pause over. Until a request succeeds again, one goes first as a probe.
            if (m_cooldownMs.load(std::memory_order_acquire) == 0) break;   // limit cleared
            uint64_t claimed = m_probeClaimedTick.load(std::memory_order_acquire);
            // Read the clock after the claim: a claim made since `now` was read is
            // newer than `now`, and unsigned now - claimed would wrap to "stale".
            const uint64_t probeNow = SteadyNowMs();
            if (claimed == 0 || (probeNow > claimed && probeNow - claimed > kProbeTimeoutMs)) {
                if (m_probeClaimedTick.compare_exchange_strong(claimed, probeNow,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    // The previous probe's rejection may have started a new pause
                    // after we read `until` (NoteRateLimited moves `until` before it
                    // frees the probe slot): then give the slot back and wait.
                    if (SteadyNowMs() < m_cooldownUntilTick.load(std::memory_order_acquire)) {
                        uint64_t mine = probeNow;
                        m_probeClaimedTick.compare_exchange_strong(mine, 0,
                            std::memory_order_acq_rel, std::memory_order_acquire);
                        continue;
                    }
                    break;                                                  // this call is the probe
                }
                continue;
            }
            if (CloudProviderBudget::WouldExceed(250)) {
                LOG("%s Waiting for the rate-limit probe would outlast the time Steam can wait; "
                    "not sending", LogTag());
                return false;
            }
            std::this_thread::sleep_for(milliseconds(250));
        }
        // Then keep the gap since the last call. The gap adapts to the quota
        // (m_spacingMs, 100 ms = 10 req/s at best). Slots are taken when they open,
        // not booked ahead, so a call Steam is waiting on can go before a backlog.
        const bool urgent = CloudProviderBudget::Active() || CloudProviderPriority::Active();
        const bool critical = CloudProviderPriority::IsCritical();
        const bool low = !urgent && CloudProviderPriority::IsLow();
        struct CriticalMark {
            std::atomic<int>* count;
            ~CriticalMark() { if (count) count->fetch_sub(1, std::memory_order_acq_rel); }
        } criticalMark{critical ? &m_criticalWaiters : nullptr};
        if (critical) m_criticalWaiters.fetch_add(1, std::memory_order_acq_rel);
        struct WaiterMark {
            std::atomic<int>* count;
            ~WaiterMark() { if (count) count->fetch_sub(1, std::memory_order_acq_rel); }
        } mark{urgent ? &m_urgentWaiters : (low ? nullptr : &m_normalWaiters)};
        if (mark.count) mark.count->fetch_add(1, std::memory_order_acq_rel);
        for (;;) {
            const uint32_t spacing = CloudProviderStop::Requested()
                ? kMinSpacingMs : m_spacingMs.load(std::memory_order_acquire);
            uint64_t last = m_lastApiCallTick.load(std::memory_order_acquire);
            const uint64_t now = SteadyNowMs();
            // A pause that began while this call waited for its slot (another
            // call was rejected) applies to it too, and so does the shutdown
            // rule: go back and wait it out instead of sending into it.
            if (now < m_cooldownUntilTick.load(std::memory_order_acquire) ||
                (CloudProviderStop::Requested() &&
                 m_cooldownMs.load(std::memory_order_acquire) != 0)) {
                break;                                          // back to the pause wait
            }
            const uint64_t next = last ? last + spacing : now;
            if (!critical && m_criticalWaiters.load(std::memory_order_acquire) > 0 &&
                !CloudProviderStop::Requested()) {
                std::this_thread::sleep_for(milliseconds(50));     // a save goes first
                continue;
            }
            if (!urgent && m_urgentWaiters.load(std::memory_order_acquire) > 0 &&
                !CloudProviderStop::Requested()) {
                std::this_thread::sleep_for(milliseconds(50));     // a Steam call goes first
                continue;
            }
            if (low && m_normalWaiters.load(std::memory_order_acquire) > 0 &&
                !CloudProviderStop::Requested()) {
                std::this_thread::sleep_for(milliseconds(50));     // stats wait for everything else
                continue;
            }
            if (now >= next) {
                if (m_lastApiCallTick.compare_exchange_strong(last, now,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                    return true;
                continue;                                           // another call took the slot
            }
            const uint64_t wait = next - now;
            if (urgent && CloudProviderBudget::WouldExceed((long long)wait)) {
                LOG("%s Next request slot (%llu ms) is later than Steam can wait; not sending",
                    LogTag(), (unsigned long long)wait);
                return false;
            }
            std::this_thread::sleep_for(milliseconds((std::min)(wait, (uint64_t)100)));
        }
    }
}

// ── Token lifecycle ────────────────────────────────────────────────────────

bool CloudProviderBase::LoadTokens() {
    if (!m_tokenStore) {
        LOG("%s LoadTokens: no token store configured", LogTag());
        return false;
    }
    auto content = m_tokenStore->Read(m_tokenPath);
    if (content.empty()) {
        // Token store already logged the specific error
        return false;
    }
    auto j = Json::Parse(content);
    m_tok.access = j["access_token"].str();
    m_tok.refresh = j["refresh_token"].str();
    m_tok.expiresAt = j["expires_at"].integer();
    if (!TokensExpire()) {
        if (m_tok.access.empty()) {
            LOG("%s LoadTokens: token file exists but access_token is empty/missing", LogTag());
            return false;
        }
        OnTokensLoaded(content);
        return true;
    }
    if (m_tok.refresh.empty()) {
        LOG("%s LoadTokens: token file exists but refresh_token is empty/missing", LogTag());
        return false;
    }
    OnTokensLoaded(content);
    return true;
}

bool CloudProviderBase::SaveTokens() {
    if (!m_tokenStore) return false;
    auto obj = Json::Object();
    obj.objVal["access_token"] = Json::String(m_tok.access);
    obj.objVal["refresh_token"] = Json::String(m_tok.refresh);
    obj.objVal["expires_at"] = Json::Number((double)m_tok.expiresAt);

    std::string json = Json::Stringify(obj);
    if (!m_tokenStore->Write(m_tokenPath, json)) {
        LOG("%s WARNING: SaveTokens failed (write error)", LogTag());
        return false;
    }
    return true;
}

bool CloudProviderBase::TokenValid() const {
    if (!TokensExpire()) return !m_tok.access.empty();
    return !m_tok.access.empty() && (int64_t)time(nullptr) < m_tok.expiresAt - 60;
}

bool CloudProviderBase::RefreshAccessToken() {
    std::string refreshTok;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        refreshTok = m_tok.refresh;
    }

    std::string body = BuildRefreshBody(refreshTok);
    auto r = Request("POST", TokenEndpointHost(), TokenEndpointPath(), body,
                     {"Content-Type: application/x-www-form-urlencoded"});
    if (r.status != 200) {
        LOG("%s Token refresh failed: HTTP %d", LogTag(), r.status);
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_lastRefreshFailTime = (int64_t)time(nullptr);
        }
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return false;
    }
    auto j = Json::Parse(r.body);
    std::string newAccess = j["access_token"].str();
    if (newAccess.empty()) {
        LOG("%s Token refresh response missing access_token", LogTag());
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_lastRefreshFailTime = (int64_t)time(nullptr);
        }
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return false;
    }
    int64_t expiresIn = j["expires_in"].integer();
    auto newRefresh = j["refresh_token"].str();

    std::lock_guard<std::mutex> lock(m_mtx);
    m_tok.access = std::move(newAccess);
    m_tok.expiresAt = (int64_t)time(nullptr) + expiresIn;
    if (!newRefresh.empty()) m_tok.refresh = std::move(newRefresh);
    if (!SaveTokens()) {
        LOG("%s WARNING: rotated refresh token may be lost if process crashes!", LogTag());
    }
    m_lastRefreshFailTime = 0;
    LOG("%s Token refreshed, valid for %lld s", LogTag(), (long long)expiresIn);
    return true;
}

std::string CloudProviderBase::GetAccessToken() {
    std::unique_lock<std::mutex> lock(m_mtx);

    if (TokenValid()) return m_tok.access;
    if (!TokensExpire()) {
        // Nothing to refresh: the user has to sign in again.
        LOG("%s GetAccessToken: no access token", LogTag());
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return {};
    }
    if (m_tok.refresh.empty()) {
        LOG("%s GetAccessToken: no refresh token", LogTag());
        if (m_authFailureCb) m_authFailureCb(AuthFailureName());
        return {};
    }

    if (m_refreshing) {
        if (!m_refreshCv.wait_for(lock, std::chrono::seconds(30),
                                   [this] { return !m_refreshing; })) {
            LOG("%s GetAccessToken: timed out waiting for in-flight refresh", LogTag());
            return {};
        }
        if (TokenValid()) return m_tok.access;
        LOG("%s GetAccessToken: other thread refresh failed", LogTag());
        return {};
    }

    if (m_lastRefreshFailTime > 0 &&
        (int64_t)time(nullptr) - m_lastRefreshFailTime < REFRESH_BACKOFF_SECS) {
        LOG("%s GetAccessToken: in backoff period", LogTag());
        return {};
    }

    m_refreshing = true;
    lock.unlock();

    bool ok = RefreshAccessToken();

    lock.lock();
    m_refreshing = false;
    m_refreshCv.notify_all();

    if (!ok) return {};
    return m_tok.access;
}

// ── Transport delegation ───────────────────────────────────────────────────

HttpResp CloudProviderBase::Request(const char* method, const char* host,
                                     const std::string& path,
                                     const std::string& body,
                                     const std::vector<std::string>& hdrs) {
    if (!m_transport || !m_transport->IsReady()) return {};
    return m_transport->Request(method, host, path, body, hdrs);
}

HttpResp CloudProviderBase::RequestUrl(const char* method, const std::string& fullUrl,
                                        const std::string& body,
                                        const std::vector<std::string>& hdrs) {
    if (!m_transport || !m_transport->IsReady()) return {};
    return m_transport->RequestUrl(method, fullUrl, body, hdrs);
}

HttpResp CloudProviderBase::AuthenticatedGetWithRedirect(const std::string& path) {
    auto token = GetAccessToken();
    if (token.empty()) return {};
    if (!m_transport || !m_transport->IsReady()) return {};

    if (!ThrottleQuery("GET", path)) return {};
    if (!ThrottleApiCall()) return {};
    std::string authHeader = "Authorization: Bearer " + token;
    HttpResp r = m_transport->AuthenticatedGetWithRedirect(ApiHost(), path, authHeader);
    // Record the outcome like ApiRequest does, so a probe sent from here settles.
    if (IsRateLimited(r.status, r.body))
        NoteRateLimited(IsPerMinuteQuota(r.body) ? kPerMinuteQuotaPauseMs : 0);
    else if (r.status != 0) {
        NoteRequestSucceeded();
        LOG("%s Sent GET %.100s -> HTTP %d%s", LogTag(), path.c_str(), r.status,
            CloudProviderPriority::Active() || CloudProviderBudget::Active() ? " (for Steam)" : "");
    }
    return r;
}

// ── API request with retry ─────────────────────────────────────────────────

HttpResp CloudProviderBase::ApiGet(const std::string& path) {
    return ApiRequest("GET", path, {}, {});
}

HttpResp CloudProviderBase::ApiRequest(const char* method, const std::string& path,
                                        const std::string& body,
                                        const std::string& contentType) {
    // Exponential backoff with jitter: base 1s, factor 2x, up to 5 attempts.
    // Retries on rate-limit (429 / 403+rateLimitExceeded) AND timeout (HTTP 0).
    static constexpr int kMaxAttempts = 5;
    static thread_local std::mt19937 rng{std::random_device{}()};

    HttpResp lastResp;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (attempt > 0) {
            if (CloudProviderStop::Requested()) {
                LOG("%s Shutting down; not retrying %s %s (HTTP %d)",
                    LogTag(), method, path.c_str(), lastResp.status);
                return lastResp;
            }
            int baseMs = 1000 * (1 << (attempt - 1)); // 1s, 2s, 4s, 8s
            int jitter = std::uniform_int_distribution<int>(0, baseMs / 2)(rng);
            int delayMs = baseMs + jitter;
            if (CloudProviderBudget::WouldExceed(delayMs)) {
                LOG("%s Not retrying %s %s (HTTP %d): Steam is waiting on this call",
                    LogTag(), method, path.c_str(), lastResp.status);
                return lastResp;
            }
            LOG("%s Backoff %s %s: attempt %d, waiting %dms",
                LogTag(), method, path.c_str(), attempt + 1, delayMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        }
        auto token = GetAccessToken();
        if (token.empty()) {
            LOG("%s ApiRequest: no access token for %s %s", LogTag(), method, path.c_str());
            return {};
        }
        if (!ThrottleQuery(method, path)) return lastResp;  // status 0 if nothing was sent
        if (!ThrottleApiCall()) return lastResp;  // status 0 if nothing was sent
        std::vector<std::string> hdrs = {"Authorization: Bearer " + token};
        if (!contentType.empty())
            hdrs.push_back("Content-Type: " + contentType);
        lastResp = Request(method, ApiHost(), path, body, hdrs);
        // A rejected TLS handshake or untrusted certificate fails identically on every attempt.
        if (lastResp.tlsFailure) {
            LOG("%s TLS failure for %s %s, not retrying", LogTag(), method, path.c_str());
            return lastResp;
        }
        bool rateLimited = IsRateLimited(lastResp.status, lastResp.body);
        bool timedOut = (lastResp.status == 0);
        if (!rateLimited && !timedOut) {
            NoteRequestSucceeded();
            // One line per accepted call: shows where a tight quota goes.
            LOG("%s Sent %s %.100s -> HTTP %d%s", LogTag(), method, path.c_str(), lastResp.status,
                CloudProviderPriority::Active() || CloudProviderBudget::Active() ? " (for Steam)" : "");
            return lastResp;
        }
        if (rateLimited) {
            g_rateLimitHits.fetch_add(1, std::memory_order_relaxed);
            NoteRateLimited(IsPerMinuteQuota(lastResp.body) ? kPerMinuteQuotaPauseMs : 0);
            // The provider's own words (per-user vs per-project quota, quota
            // metric), at most once a minute.
            static std::atomic<uint64_t> s_lastReasonLogMs{0};
            const uint64_t nowMs = SteadyNowMs();
            uint64_t last = s_lastReasonLogMs.load(std::memory_order_relaxed);
            if ((last == 0 || nowMs - last >= 60000) &&
                s_lastReasonLogMs.compare_exchange_strong(last, nowMs)) {
                std::string excerpt = lastResp.body.substr(0, 400);
                for (char& c : excerpt) if (c == '\n' || c == '\r') c = ' ';
                LOG("%s Rate-limit response (HTTP %d): %s", LogTag(), lastResp.status,
                    excerpt.c_str());
            }
        }
        LOG("%s %s (%s attempt %d, HTTP %d), retrying",
            LogTag(), rateLimited ? "Rate limited" : "Timeout",
            method, attempt + 1, lastResp.status);
    }
    LOG("%s Retries exhausted for %s %s (HTTP %d)", LogTag(), method, path.c_str(), lastResp.status);
    return lastResp;
}

// ── Init / Shutdown / IsAuthenticated ──────────────────────────────────────

bool CloudProviderBase::InitSession(const std::string& tokenPath) {
    m_tokenPath = tokenPath;

    m_tokenStore = CreateTokenStore();
    m_transport = CreateHttpTransport(LogTag());

    if (!m_transport->Init()) {
        LOG("%s Transport init failed", LogTag());
        return false;
    }

    if (LoadTokens()) {
        LOG("%s Tokens loaded from %s", LogTag(), tokenPath.c_str());
    } else {
        LOG("%s No tokens at %s -- authenticate via the CloudRedirect UI",
            LogTag(), tokenPath.c_str());
    }
    return true;
}

bool CloudProviderBase::Init(const std::string& configPath) {
    if (m_initialized) return true;
    m_initialized = InitSession(configPath);
    if (m_initialized)
        LOG("%s Initialized (tokens: %s)", ProviderTag(), configPath.c_str());
    else
        LOG("%s Init failed", ProviderTag());
    return m_initialized;
}

void CloudProviderBase::Shutdown() {
    m_initialized = false;
    // Transport stays alive until unique_ptr destructor (after inflight drain).
    LOG("%s Shutdown", ProviderTag());
}

bool CloudProviderBase::IsAuthenticated() const {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!TokensExpire()) return m_initialized && !m_tok.access.empty();
    return m_initialized && !m_tok.refresh.empty();
}
