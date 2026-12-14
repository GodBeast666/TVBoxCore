#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <list>
#include <memory>
#include <mutex>

namespace tvbox::winhttp {

// A request owns a reference until its callbacks have drained. Removing the
// least recently used entry only releases the pool's reference.
class SessionPool {
public:
    using Session = std::shared_ptr<void>;
    static constexpr size_t capacity = 16;

    // A diagnostic worker can opt into direct connections without changing Windows settings.
    static bool directRequested() {
        wchar_t mode[2]{};
        return GetEnvironmentVariableW(L"TVBOX_WINHTTP_DIRECT", mode, 2) == 1 && mode[0] == L'1';
    }

    // Only engines and clients own the pool. The last owner closes all idle
    // sessions during normal destruction, before the host unloads the DLL.
    static std::shared_ptr<SessionPool> shared() {
        static std::mutex guard;
        static std::weak_ptr<SessionPool> live;
        std::lock_guard<std::mutex> lock(guard);
        auto pool = live.lock();
        if (!pool) live = pool = std::make_shared<SessionPool>();
        return pool;
    }

    Session acquire(int timeout, bool direct, bool async, bool cookies) {
        // Never merge existing WinHTTP cookie jars across timeout groups.
        // Requests with transport cookies disabled set all timeouts locally.
        const int group = cookies ? timeout : 0;
        Session retired;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto i = entries_.begin(); i != entries_.end(); ++i) {
            if (i->timeout == group && i->direct == direct && i->async == async && i->cookies == cookies) {
                entries_.splice(entries_.begin(), entries_, i);
                return i->session;
            }
        }
        HINTERNET handle = WinHttpOpen(
            L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
            L"(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
            direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, async ? WINHTTP_FLAG_ASYNC : 0);
        if (!handle) return {};
        Session session(handle, WinHttpCloseHandle);
        entries_.push_front({group, direct, async, cookies, session});
        if (entries_.size() > capacity) {
            retired = std::move(entries_.back().session);
            entries_.pop_back();
        }
        return session;
    }

    void clear() {
        std::list<Entry> retired;
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.swap(retired);
    }

private:
    struct Entry {
        int timeout;
        bool direct, async, cookies;
        Session session;
    };
    std::mutex mutex_;
    std::list<Entry> entries_;
};

} // namespace tvbox::winhttp
