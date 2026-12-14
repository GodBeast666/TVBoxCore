#pragma once

#include <functional>
#include <memory>
#include <string>

namespace tvbox {

class HttpClient;
using SpiderDialogHandler = std::function<std::string(const std::string& key,
    const std::string& spec, const std::string& feedback)>;
struct SpiderDialogState {
    std::shared_ptr<const SpiderDialogHandler> handler;
};

// Spider 运行时上下文：宿主提供给 Java 侧的能力与配置
struct SpiderContext {
    // HTTP 客户端（可为空，为空时 Java 侧无法发起网络请求）
    HttpClient* http = nullptr;

    // 源配置中的 ext 字段（通常是一段 JSON）
    std::string extend;
    std::string site_key;
    struct PreferenceSeed {
        std::string site, store, key, value;
    };
    std::shared_ptr<const PreferenceSeed> private_preference;
    std::string doh_url;
    std::shared_ptr<SpiderDialogState> dialogs = std::make_shared<SpiderDialogState>();

    // 缓存目录（部分 Spider 会读写文件，留作宿主扩展）
    std::string cache_dir;

    // Android Context identity. The default matches MisaTV's Android stub.
    std::string package_name = "com.github.tvbox.osc";

    // 默认 UA 与超时
    std::string user_agent =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    int timeout_ms = 15000;
    int result_cache_ttl_ms = 60000;

    // 每次 Spider 方法调用的 DEX 指令上限。0 表示不限，由 CPU 时间预算防止死循环；
    // 宿主通过 instruction_limit 选项设置后仍按指令数截断。
    size_t instruction_limit = 0;

    // 每次 Spider 方法调用允许占用的线程 CPU 时间（毫秒），0 表示不限。
    // 只统计解释执行，网络等待不计入。
    int cpu_time_limit_ms = 25000;

    // Allocation (bytes) between garbage collections; the live size is used when larger.
    // 0 collects at every safe point, for testing.
    size_t gc_threshold_bytes = 32u << 20;

    // 是否校验证书。TVBox 源站常用自签证书，默认关闭；
    // 需要更强的安全性时设为 true。
    bool verify_ssl = false;
    bool public_playback_fallback = false;
    bool same_file_preview = false;
    int media_proxy_port = 0;
    bool normalize_catalog_json = false;

    // 是否替加固壳补调 AwInit.init(Context)。真实宿主在壳的 Java 层做这件事，
    // 原生路径不补就会让 AwInit.context() 恒 null。但启用后会进入壳的配置解密
    // 分支，依赖尚不能执行的 MyCrypto.extDe（awenc-v8.so）。默认关闭以保住
    // csp_DoubanAmns 等本来可用入口；接上 awenc 后可打开。
    bool shell_context_compensation = false;
};

} // namespace tvbox
