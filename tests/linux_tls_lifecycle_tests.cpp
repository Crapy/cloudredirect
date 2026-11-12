// Exercise the production transport's private, pinned static TLS libraries.
// No sockets or remote service are needed to reproduce the exit-order failure.
#include "cloud_provider_base.h"
#include <curl/curl.h>
#include <openssl/ssl.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

namespace Log { void Write(const char*, ...) {} }

namespace {
bool expectTlsAvailable = false;

bool CanCreateTlsContext() {
    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    const bool available = context != nullptr;
    SSL_CTX_free(context);
    return available;
}

void FinalUploadPhase() {
    const bool mainThread = CanCreateTlsContext();
    bool uploadThread = false;
    std::thread worker([&] { uploadThread = CanCreateTlsContext(); });
    worker.join();
    std::printf("late TLS context: exit-thread=%d upload-thread=%d expected=%d\n",
        mainThread, uploadThread, expectTlsAvailable);
    std::fflush(stdout);
    if (mainThread != expectTlsAvailable || uploadThread != expectTlsAvailable)
        std::_Exit(86);
}

int Child(bool production) {
    alarm(10);
    expectTlsAvailable = production;
    // Match the preload: shutdown is registered before the first cloud access.
    assert(std::atexit(FinalUploadPhase) == 0);
    if (production) {
        auto transport = CreateHttpTransport("[Test]");
        assert(transport->Init() && transport->IsReady());
        assert(transport->Init()); // idempotent initialization
        transport->Shutdown();
    } else {
        // The old initialization registers OpenSSL cleanup after our callback.
        assert(curl_global_init(CURL_GLOBAL_ALL) == CURLE_OK);
    }
    assert(CanCreateTlsContext());
    return 0; // Normal exit must run the real OpenSSL and final-upload handlers.
}
}

int main(int argc, char** argv) {
    if (argc == 2) return Child(std::strcmp(argv[1], "production") == 0);
    for (const char* mode : {"baseline", "production"}) {
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            execl("/proc/self/exe", "linux_tls_lifecycle_tests", mode, nullptr);
            _exit(127);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    std::puts("linux_tls_lifecycle_tests: baseline failure and production exit success verified");
}
