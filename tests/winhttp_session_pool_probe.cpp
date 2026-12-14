#include "http/winhttp_session_pool.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

using tvbox::winhttp::SessionPool;

int main() {
    // Exercise the worker override only inside this disposable test process.
    if (!SetEnvironmentVariableW(L"TVBOX_WINHTTP_DIRECT", L"1") || !SessionPool::directRequested()) return 10;
    if (!SetEnvironmentVariableW(L"TVBOX_WINHTTP_DIRECT", L"10") || SessionPool::directRequested()) return 11;
    if (!SetEnvironmentVariableW(L"TVBOX_WINHTTP_DIRECT", nullptr) || SessionPool::directRequested()) return 12;
    std::weak_ptr<void> idle;
    {
        auto engine = SessionPool::shared();
        auto client = SessionPool::shared();
        if (client != engine) return 7;
        idle = client->acquire(1000, true, true, false);
        client.reset();
        if (idle.expired()) return 8;
    }
    if (!idle.expired()) return 9;
    SessionPool pool;
    auto shared = pool.acquire(4000, true, true, false);
    if (!shared) return 1;
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([&, i] {
            for (int n = 0; n < 128; ++n) {
                if (pool.acquire(500 + i * 128 + n, true, true, false) != shared) ++failures;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    if (failures || pool.acquire(4000, true, false, false) == shared ||
        pool.acquire(4000, false, true, false) == shared) return 2;
    auto cookie = pool.acquire(4000, true, true, true);
    if (!cookie || cookie == shared || cookie == pool.acquire(4001, true, true, true)) return 3;
    pool.clear();

    std::weak_ptr<void> oldest;
    for (size_t i = 0; i < SessionPool::capacity; ++i) {
        auto entry = pool.acquire(1000 + static_cast<int>(i), true, true, true);
        if (!entry) return 4;
        if (!i) oldest = entry;
    }
    if (oldest.expired() || !pool.acquire(8000, true, true, true) || !oldest.expired()) return 5;
    // The previous lease outlives pool eviction and cleanup.
    HINTERNET connection = WinHttpConnect(shared.get(), L"127.0.0.1", 80, 0);
    if (!connection) return 6;
    WinHttpCloseHandle(connection);
    std::printf("1024 stateless timeout values reused one session, cookie groups isolated, "
                "capacity=%zu, active lease survived cleanup\n", SessionPool::capacity);
    return 0;
}
