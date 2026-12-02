#pragma once

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace tvbox {

// 注意：不能叫 ERROR/DEBUG —— windows.h 里 ERROR 是宏，会被展开成 0
enum class LogLevel : int {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Off = 5
};

// 轻量级日志：默认输出到控制台，可切换写文件。
// 线程安全（内部加锁），但热路径上应先用 level() 判断再拼字符串。
class Logger {
public:
    static Logger& instance();

    void setLevel(LogLevel level);
    LogLevel level() const;

    // 设置日志文件（UTF-8 路径，Windows 下内部转宽字符），传空串表示关闭文件输出
    bool setLogFile(const std::string& path);
    void setConsole(bool enabled);

    void log(LogLevel level, const char* tag, const char* fmt, ...);
    void vlog(LogLevel level, const char* tag, const char* fmt, std::va_list args);

    void flush();

private:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    static const char* levelName(LogLevel level);

    mutable std::mutex mutex_;
    // 默认静默：库不应主动往宿主控制台输出，需要时通过 tvbox_set_option("log_level", ...) 打开
    LogLevel level_ = LogLevel::Error;
    bool console_ = false;
    std::FILE* file_ = nullptr;
    std::string file_path_;
};

} // namespace tvbox

#define TVBOX_LOG_TRACE(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Trace, tag, __VA_ARGS__)
#define TVBOX_LOG_DEBUG(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Debug, tag, __VA_ARGS__)
#define TVBOX_LOG_INFO(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Info, tag, __VA_ARGS__)
#define TVBOX_LOG_WARN(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Warn, tag, __VA_ARGS__)
#define TVBOX_LOG_ERROR(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Error, tag, __VA_ARGS__)

// 带级别判断的日志，避免关闭日志时产生拼接开销
#define TVBOX_LOG_IF(lvl, tag, ...)                                              \
    do {                                                                         \
        if (::tvbox::Logger::instance().level() <= (lvl)) {                      \
            ::tvbox::Logger::instance().log((lvl), tag, __VA_ARGS__);            \
        }                                                                        \
    } while (0)

#define TVBOX_LOGD(tag, ...) TVBOX_LOG_IF(::tvbox::LogLevel::Debug, tag, __VA_ARGS__)
#define TVBOX_LOGI(tag, ...) TVBOX_LOG_IF(::tvbox::LogLevel::Info, tag, __VA_ARGS__)
#define TVBOX_LOGW(tag, ...) TVBOX_LOG_IF(::tvbox::LogLevel::Warn, tag, __VA_ARGS__)
#define TVBOX_LOGE(tag, ...) \
    ::tvbox::Logger::instance().log(::tvbox::LogLevel::Error, tag, __VA_ARGS__)
