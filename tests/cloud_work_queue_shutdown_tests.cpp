// CloudWorkQueue::Shutdown must wake a worker that is about to go idle.
//
// Regression: Shutdown() used to clear g_workerRunning and notify without
// holding g_queueMutex. A worker that had just checked "anything to do?" under
// the mutex, and not yet entered its untimed wait(), missed the notify and slept
// forever, so the POSIX join in Shutdown() never returned. With 8 workers this
// hung short CLI sessions (snapshot-restore and friends) about one run in three.
//
// The test hook holds a worker inside exactly that window while Shutdown()
// runs, so the old code hangs every time instead of occasionally.
#include "cloud_work_queue.h"
#include "local_disk_provider.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

int main() {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    const fs::path root = fs::temp_directory_path() /
        ("cloudredirect-workqueue-" + std::to_string(
            Clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    LocalDiskProvider provider;
    if (!provider.Init(root.string() + "/")) {
        std::fprintf(stderr, "FAIL: LocalDiskProvider::Init(%s)\n", root.string().c_str());
        return 1;
    }
    CloudWorkQueue::SetWorkerThreadCount(1);

    std::atomic<bool> armed{false};
    std::atomic<bool> inWindow{false};
    CloudWorkQueue::SetBeforeIdleWaitHookForTesting([&] {
        if (!armed.exchange(false)) return;
        inWindow.store(true);
        // As if the worker were preempted between its check and its wait.
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    });

    constexpr int kCycles = 5;
    std::atomic<int> finished{0};
    std::thread runner([&] {
        for (int i = 0; i < kCycles; ++i) {
            inWindow.store(false);
            armed.store(true);
            CloudWorkQueue::Init(&provider, nullptr);
            while (!inWindow.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CloudWorkQueue::Shutdown();
            finished.store(i + 1);
        }
    });

    const auto deadline = Clock::now() + std::chrono::seconds(30);
    while (finished.load() < kCycles) {
        if (Clock::now() > deadline) {
            std::fprintf(stderr,
                         "FAIL: CloudWorkQueue::Shutdown hung (worker missed the stop notify) "
                         "after %d of %d cycles\n", finished.load(), kCycles);
            std::fflush(stderr);
            std::_Exit(1);  // the runner is stuck in join(); don't wait for it
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    runner.join();
    CloudWorkQueue::SetBeforeIdleWaitHookForTesting(nullptr);
    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("cloud_work_queue_shutdown_tests: %d cycles, worker always woken\n", kCycles);
    return 0;
}
