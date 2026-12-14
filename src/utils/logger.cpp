#include "utils/logger.h"

#include <chrono>
#include <cstring>
#include <ctime>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace tvbox {

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

Logger::~Logger() {
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::setLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    level_ = level;
}

LogLevel Logger::level() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return level_;
}

bool Logger::setLogFile(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
    file_path_ = path;

    if (path.empty()) {
        return true;
    }

#ifdef _WIN32
    // UTF-8 -> UTF-16，避免中文路径打不开
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wide_len <= 0) {
        return false;
    }
    std::vector<wchar_t> wide_path(static_cast<size_t>(wide_len));
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide_path.data(), wide_len);

    file_ = _wfopen(wide_path.data(), L"ab");
#else
    file_ = std::fopen(path.c_str(), "ab");
#endif

    return file_ != nullptr;
}

void Logger::setConsole(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    console_ = enabled;
}

const char* Logger::levelName(LogLevel level) {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        default:              return "OFF  ";
    }
}

void Logger::log(LogLevel level, const char* tag, const char* fmt, ...) {
    if (fmt == nullptr) return;

    std::va_list args;
    va_start(args, fmt);
    vlog(level, tag, fmt, args);
    va_end(args);
}

void Logger::vlog(LogLevel level, const char* tag, const char* fmt, std::va_list args) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (level < level_) return;
    if (!console_ && file_ == nullptr) return;

    // 时间戳
    auto now = std::chrono::system_clock::now();
    std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now.time_since_epoch()).count() % 1000;

    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &seconds);
#else
    localtime_r(&seconds, &tm_buf);
#endif

    char time_text[32];
    std::snprintf(time_text, sizeof(time_text), "%02d:%02d:%02d.%03d",
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                  static_cast<int>(millis));

    // 线程 id
    char thread_text[16] = "";
#ifdef _WIN32
    std::snprintf(thread_text, sizeof(thread_text), "%04lx",
                  static_cast<unsigned long>(GetCurrentThreadId()) & 0xFFFF);
#else
    std::snprintf(thread_text, sizeof(thread_text), "%04x",
                  static_cast<unsigned>(reinterpret_cast<uintptr_t>(&level)) & 0xFFFF);
#endif

    // 正文（截断保护，避免异常格式串导致栈溢出）
    char body[4096];
    std::vsnprintf(body, sizeof(body), fmt, args);

    char line[4352];
    std::snprintf(line, sizeof(line), "[%s][%s][%s][%s] %s\n",
                  time_text, levelName(level), thread_text,
                  tag != nullptr ? tag : "-", body);

    if (console_) {
        std::fputs(line, level >= LogLevel::Error ? stderr : stdout);
        std::fflush(level >= LogLevel::Error ? stderr : stdout);
    }
    if (file_ != nullptr) {
        std::fputs(line, file_);
        std::fflush(file_);
    }
}

void Logger::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) std::fflush(file_);
    std::fflush(stdout);
    std::fflush(stderr);
}

} // namespace tvbox
