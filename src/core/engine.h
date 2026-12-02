#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "spider/spider_loader.h"

namespace tvbox {

// 内部引擎：管理全部已加载的源
//
//   Engine engine;
//   engine.loadSource(config);
//   std::string json = engine.homeContent("qq", true);
class Engine {
public:
    Engine();
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // ---------------- 全局选项 ----------------
    //   log_level   trace|debug|info|warn|error|off
    //   log_file    日志文件路径
    //   cache_dir   缓存目录（下载的 jar 存放于此）
    //   timeout_ms  网络超时
    //   verify_ssl  0|1
    //   user_agent  默认 UA
    //   android.package_name  Android Context.getPackageName() 返回值
    void setOption(const std::string& name, const std::string& value);
    std::string getOption(const std::string& name) const;

    // ---------------- 源管理 ----------------

    bool loadSource(const SourceConfig& config, std::string* error = nullptr);

    // 从 TVBox 配置 JSON 批量加载 type=3 的源
    bool loadFromJson(const std::string& config_json, std::string* error = nullptr);

    // 先下载配置再加载（支持 http/https，国内源站常见自签证书，受 verify_ssl 控制）
    bool loadFromUrl(const std::string& url, std::string* error = nullptr);

    bool unloadSource(const std::string& key);
    void unloadAll();

    std::vector<std::string> sourceKeys() const;
    bool hasSource(const std::string& key) const;

    Spider* getSpider(const std::string& key);

    // 源的实现类型："cms" / "jar" / ""（不存在）
    std::string sourceKind(const std::string& key) const;

    // ---------------- 业务转发（返回 Spider 原文） ----------------

    std::string homeContent(const std::string& key, bool filter = true);
    std::string homeVideoContent(const std::string& key);
    std::string liveContent(const std::string& key, const std::string& url);
    std::string categoryContent(const std::string& key, const std::string& tid,
                                const std::string& page, bool filter,
                                const std::string& extend_json = std::string());
    std::string detailContent(const std::string& key, const std::vector<std::string>& ids);
    std::string searchContent(const std::string& key, const std::string& keyword, bool quick,
                              const std::string& page = "1");
    struct BatchResult {
        std::string text;
        std::string error;
    };
    std::vector<BatchResult> homeBatch(const std::vector<std::string>& keys,
                                       bool filter, size_t concurrency);
    std::vector<BatchResult> searchBatch(const std::vector<std::string>& keys,
                                         const std::string& keyword, bool quick,
                                         const std::string& page, size_t concurrency);
    std::string playerContent(const std::string& key, const std::string& flag,
                              const std::string& id, const std::vector<std::string>& vip_flags = {});

    const std::string& lastError() const { return last_error_; }
    const SpiderContext& context() const { return context_; }
    void setDialogHandler(SpiderDialogHandler handler) {
        auto callback = handler ? std::make_shared<const SpiderDialogHandler>(std::move(handler)) : nullptr;
        std::atomic_store(&context_.dialogs->handler, std::move(callback));
    }

private:
    using ResolvedJars = std::unordered_map<std::string, std::string>;
    bool loadSource(const SourceConfig& input, std::string* error, ResolvedJars* resolved);
    // 解析 api 字段：本地路径直接使用，http(s) 则下载到缓存目录
    bool resolveJarPath(const std::string& api, std::string& jar_path, std::string* error);
    void setLastError(const std::string& message);

    SpiderContext context_;
    // 源可以是 CMS（纯 HTTP）也可以是 DEX Spider，统一由 ISource 抽象
    std::unordered_map<std::string, std::unique_ptr<ISource>> sources_;
    std::string last_error_;
    std::string cache_dir_;
};

} // namespace tvbox
