#include "platform/common/platform.h"

#include <mutex>

#include "platform/windows/win_utils.h"
#include "utils/logger.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace tvbox {
namespace platform {

namespace {
std::once_flag g_init_once;
bool g_initialized = false;
} // namespace

int64_t threadCpuTicks() {
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user)) {
        auto ticks = [](FILETIME t) { return (int64_t(t.dwHighDateTime) << 32) + t.dwLowDateTime; };
        return ticks(kernel) + ticks(user);
    }
#endif
    return -1;
}

std::string name() {
#ifdef _WIN32
    return "Windows";
#else
    return "Other";
#endif
}

std::string architecture() {
#if defined(_M_X64) || defined(__x86_64__)
    return "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#else
    return "unknown";
#endif
}

std::string compiler() {
#if defined(_MSC_VER)
    return "MSVC " + std::to_string(_MSC_VER / 100) + "." + std::to_string(_MSC_VER % 100);
#elif defined(__clang__)
    return std::string("Clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("GCC ") + __VERSION__;
#else
    return "unknown";
#endif
}

bool initialize() {
#ifdef _WIN32
    // 让 DLL 同目录下的第三方库（如 libcurl.dll）能被找到
    std::string directory = moduleDirectory();
    if (!directory.empty()) {
        SetDllDirectoryW(wideFromUtf8(directory).c_str());
    }

    // 统一输出为 UTF-8，避免中文日志乱码
    SetConsoleOutputCP(CP_UTF8);
#endif
    return true;
}

void shutdown() {
    Logger::instance().flush();
}

void ensureInitialized() {
    std::call_once(g_init_once, []() { g_initialized = initialize(); });
}

} // namespace platform
} // namespace tvbox
