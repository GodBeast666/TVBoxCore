#include "core/engine.h"
#include <algorithm>
#include <atomic>
#include <future>
#include <stdexcept>
#include "spider/cms_source.h"

#include "http/http_client.h"
#include "dex/jar_reader.h"
#include "json/json_builder.h"
#include "json/json_parser.h"
#include "utils/crypto_utils.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kLogTag = "engine";

LogLevel parseLevel(const std::string& text) {
    const std::string value = str::toLower(text);
    if (value == "trace") return LogLevel::Trace;
    if (value == "debug") return LogLevel::Debug;
    if (value == "info") return LogLevel::Info;
    if (value == "warn" || value == "warning") return LogLevel::Warn;
    if (value == "error") return LogLevel::Error;
    return LogLevel::Off;
}

// 用 URL 的简单散列做缓存文件名，避免非法字符
std::string hashName(const std::string& text) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }

    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(hash));
    return buffer;
}

} // namespace

Engine::Engine() {
    cache_dir_ = fsutil::defaultCacheDirectory();
    context_.cache_dir = cache_dir_;
}

Engine::~Engine() {
    unloadAll();
}

void Engine::setLastError(const std::string& message) {
    last_error_ = message;
    TVBOX_LOGW(kLogTag, "%s", message.c_str());
}

void Engine::setOption(const std::string& name, const std::string& value) {
    const std::string key = str::toLower(name);

    if (key == "log_level") {
        Logger::instance().setLevel(parseLevel(value));
    } else if (key == "log_file") {
        Logger::instance().setLogFile(value);
    } else if (key == "cache_dir") {
        const auto path = value.empty() ? fsutil::defaultCacheDirectory() : fsutil::absolutePath(value);
        if (!fsutil::createDirectories(path)) throw std::runtime_error("无法创建缓存目录：" + path);
        cache_dir_ = path;
        context_.cache_dir = cache_dir_;
    } else if (key == "timeout_ms") {
        context_.timeout_ms = str::parseInt(value, context_.timeout_ms);
    } else if (key == "result_cache_ttl_ms") {
        context_.result_cache_ttl_ms = std::clamp(str::parseInt(value, context_.result_cache_ttl_ms), 0, 3600000);
        for (const auto& source : sources_) {
            if (auto* spider = getSpider(source.first)) spider->setResultCacheTtl(context_.result_cache_ttl_ms);
        }
    } else if (key == "instruction_limit") {
        const auto parsed = str::parseLong(value, static_cast<int64_t>(context_.instruction_limit));
        if (parsed > 0) context_.instruction_limit = static_cast<size_t>(parsed);
    } else if (key == "gc_threshold_bytes") {
        const auto parsed = str::parseLong(value, static_cast<int64_t>(context_.gc_threshold_bytes));
        if (parsed >= 0) context_.gc_threshold_bytes = static_cast<size_t>(parsed);
    } else if (key == "cpu_time_limit_ms") {
        const auto parsed = str::parseInt(value, context_.cpu_time_limit_ms);
        if (parsed >= 0) context_.cpu_time_limit_ms = parsed;
    } else if (key == "verify_ssl") {
        context_.verify_ssl = (value == "1" || str::toLower(value) == "true");
    } else if (key == "user_agent") {
        context_.user_agent = value;
    } else if (key == "android.package_name") {
        context_.package_name = value;
    } else if (key == "dns.doh_url") {
        context_.doh_url = str::trim(value);
    } else {
        TVBOX_LOGD(kLogTag, "未知选项：%s", name.c_str());
    }
}

std::string Engine::getOption(const std::string& name) const {
    const std::string key = str::toLower(name);

    if (key == "cache_dir") return cache_dir_;
    if (key == "timeout_ms") return std::to_string(context_.timeout_ms);
    if (key == "result_cache_ttl_ms") return std::to_string(context_.result_cache_ttl_ms);
    if (key == "instruction_limit") return std::to_string(context_.instruction_limit);
    if (key == "cpu_time_limit_ms") return std::to_string(context_.cpu_time_limit_ms);
    if (key == "gc_threshold_bytes") return std::to_string(context_.gc_threshold_bytes);
    if (key == "verify_ssl") return context_.verify_ssl ? "1" : "0";
    if (key == "user_agent") return context_.user_agent;
    if (key == "android.package_name") return context_.package_name;
    if (key == "dns.doh_url") return context_.doh_url;
    return std::string();
}

bool Engine::resolveJarPath(const std::string& api, std::string& jar_path, std::string* error) {
    jar_path.clear();

    if (api.empty()) {
        if (error != nullptr) *error = "api 为空";
        return false;
    }

    // TVBox permits a pinned MD5 after the file or URL.
    const size_t semicolon = api.find(';');
    const std::string url = semicolon != std::string::npos ? api.substr(0, semicolon) : api;
    std::string pin;
    if (semicolon != api.npos && str::toLower(api.substr(semicolon, 5)) == ";md5;") {
        pin = str::toLower(str::trim(api.substr(semicolon + 5, api.find(';', semicolon + 5) - (semicolon + 5))));
        if (!pin.empty() && (pin.size() != 32 || pin.find_first_not_of("0123456789abcdef") != pin.npos)) {
            if (error) *error = "JAR MD5 格式错误";
            return false;
        }
    }

    // 本地文件
    if (fsutil::exists(url)) {
        if (!pin.empty()) {
            std::string bytes;
            if (!fsutil::readFile(url, bytes) || crypto::md5Hex(bytes) != pin) {
                if (error) *error = "本地 JAR MD5 不匹配";
                return false;
            }
        }
        jar_path = url;
        return true;
    }

    const bool is_remote = str::startsWith(url, "http://") || str::startsWith(url, "https://");
    if (!is_remote) {
        if (error != nullptr) *error = "本地文件不存在：" + url;
        return false;
    }

    const auto url_hash = crypto::sha256Hex(url);
    const auto http_dir = fsutil::joinPath(cache_dir_, "http");
    const auto manifest = fsutil::joinPath(http_dir, url_hash + ".jar.json");
    JsonValue previous;
    std::string record, cached;
    std::vector<std::string> roots{cache_dir_};
    if (cache_dir_ == fsutil::defaultCacheDirectory())
        roots.push_back(fsutil::joinPath(fsutil::tempDirectory(), "tvbox_cache"));
    bool have_record = fsutil::readFile(manifest, record);
    for (const auto& root : roots) {
        if (have_record) break;
        have_record = fsutil::readFile(fsutil::joinPath(root, url_hash + ".jar.json"), record);
    }
    if (have_record && JsonParser::parse(record, previous)) {
        const auto hash = previous.stringAt("sha256");
        if (hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos) {
            std::vector<std::string> candidates{fsutil::cachedJarPath(cache_dir_, hash)};
            for (const auto& root : roots) candidates.push_back(fsutil::joinPath(root, hash + ".jar"));
            for (const auto& path : candidates) {
                std::string bytes;
                if (fsutil::readFile(path, bytes) && crypto::sha256Hex(bytes) == hash) {
                    cached = path;
                    if (!pin.empty() && crypto::md5Hex(bytes) == pin) { jar_path = path; return true; }
                    break;
                }
            }
        }
    }
    // Support an existing URL-keyed download when the subscription pins its contents.
    if (!pin.empty()) {
        const auto legacy = fsutil::joinPath(cache_dir_, hashName(api) + ".jar");
        std::string bytes;
        if (fsutil::readFile(legacy, bytes) && crypto::md5Hex(bytes) == pin) { jar_path = legacy; return true; }
    }

    HttpClient client;
    client.setUserAgent(context_.user_agent);
    client.setTimeoutMs(context_.timeout_ms > 30000 ? context_.timeout_ms : 30000);
    client.setVerifySsl(context_.verify_ssl);

    HttpRequest request(url);
    if (pin.empty() && !cached.empty()) {
        for (auto [field, header] : {std::pair{"etag", "If-None-Match"}, {"modified", "If-Modified-Since"}}) {
            const auto value = previous.stringAt(field);
            if (!value.empty() && value.find_first_of("\r\n") == value.npos) request.addHeader(header, value);
        }
    }
    request.setVerifySsl(context_.verify_ssl);
    const HttpResponse response = client.perform(request);
    if (response.statusCode() == 304 && pin.empty() && !cached.empty()) { jar_path = cached; return true; }
    if (!response.ok() || response.statusCode() != 200 || response.body().empty()) {
        if (pin.empty() && !cached.empty() && response.hasError()) {
            TVBOX_LOGW(kLogTag, "JAR update unavailable, using last verified download");
            jar_path = cached;
            return true;
        }
        if (error != nullptr) *error = "下载 jar 失败：" + response.describe();
        return false;
    }
    if (!pin.empty() && crypto::md5Hex(response.body()) != pin) {
        if (error) *error = "下载的 JAR MD5 不匹配";
        return false;
    }
    const auto digest = crypto::sha256Hex(response.body());
    const auto target = fsutil::cachedJarPath(cache_dir_, digest);
    if (cached != target) {
        JarReader jar;
        if (!jar.openMemory(std::vector<uint8_t>(response.body().begin(), response.body().end())) || !jar.containsDex()) {
            if (error) *error = "下载的 JAR 缺少有效的 DEX 容器";
            return false;
        }
        if (!fsutil::createDirectories(fsutil::parentPath(target)) || !fsutil::writeFileAtomic(target, response.body())) {
            if (error) *error = "写入缓存失败：" + target;
            return false;
        }
    }

    JsonValue metadata = JsonValue::makeObject();
    metadata.set("sha256", JsonValue::makeString(digest));
    metadata.set("etag", JsonValue::makeString(response.header("ETag")));
    metadata.set("modified", JsonValue::makeString(response.header("Last-Modified")));
    if (fsutil::createDirectories(http_dir)) fsutil::writeFileAtomic(manifest, toJson(metadata));
    jar_path = target;
    return true;
}

bool Engine::loadSource(const SourceConfig& input, std::string* error) {
    return loadSource(input, error, nullptr);
}

bool Engine::loadSource(const SourceConfig& input, std::string* error, ResolvedJars* resolved) {
    SourceConfig config = input;

    if (config.key.empty()) {
        setLastError("源缺少 key");
        if (error != nullptr) *error = last_error_;
        return false;
    }

    std::unique_ptr<ISource> source;

    // ---- CMS 源（type 0/1/4）：纯 HTTP，不需要 jar ----
    if (config.type == 0 || config.type == 1 || config.type == 4) {
        auto cms = std::make_unique<CmsSource>();
        if (!cms->load(config, context_.user_agent, context_.timeout_ms,
                       context_.verify_ssl, error)) {
            setLastError("加载 CMS 源 " + config.key + " 失败");
            return false;
        }
        source = std::move(cms);
        sources_[config.key] = std::move(source);
        return true;
    }

    // ---- Spider 源（type 3）：需要 jar/dex ----
    std::string jar_path;
    const auto& spec = config.jar_path.empty() ? config.api : config.jar_path;
    if (resolved && resolved->count(spec)) {
        jar_path = resolved->at(spec);
    } else {
        if (!resolveJarPath(spec, jar_path, error)) {
            setLastError("源 " + config.key + " 的 jar 无法定位");
            return false;
        }
        if (resolved) resolved->emplace(spec, jar_path);
    }
    config.jar_path = jar_path;

    auto jar_source = std::make_unique<SpiderSource>();
    std::string load_error;
    if (!jar_source->load(config, context_, &load_error)) {
        setLastError("加载源 " + config.key + " 失败：" + load_error);
        if (error != nullptr) *error = load_error;
        return false;
    }

    source = std::move(jar_source);
    sources_[config.key] = std::move(source);
    return true;
}

bool Engine::loadFromUrl(const std::string& url, std::string* error) {
    if (!str::startsWith(url, "http://") && !str::startsWith(url, "https://")) {
        setLastError("配置地址必须是 http(s)：" + url);
        if (error != nullptr) *error = last_error_;
        return false;
    }

    HttpClient client;
    client.setTimeoutMs(context_.timeout_ms > 30000 ? context_.timeout_ms : 30000);
    client.setVerifySsl(context_.verify_ssl);

    // 抓一次，统一去掉 UTF-8 BOM；失败返回空串
    auto fetch = [&](const std::string& target, const char* agent) -> std::string {
        HttpRequest request(target);
        request.setUserAgent(agent != nullptr ? std::string(agent) : context_.user_agent);
        request.setTimeoutMs(context_.timeout_ms);
        request.setVerifySsl(context_.verify_ssl);

        const HttpResponse response = client.perform(request);
        if (!response.ok()) return std::string();

        std::string body = response.body();
        if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
            static_cast<unsigned char>(body[1]) == 0xBB &&
            static_cast<unsigned char>(body[2]) == 0xBF) {
            body.erase(0, 3);
        }
        return body;
    };

    auto isHtml = [](const std::string& body) {
        const std::string head = str::trim(body.substr(0, 64));
        return !head.empty() && head[0] == '<';
    };

    // 1) 依次尝试几组 UA：不少接口站按 UA 分流，
    //    浏览器拿到导航网页，播放器拿到配置 JSON
    static const char* kUserAgents[] = {nullptr, "okhttp/3.12.13", "TVBox/20240101"};

    std::string text;
    for (const char* agent : kUserAgents) {
        TVBOX_LOGI(kLogTag, "下载配置：%s（UA=%s）", url.c_str(),
                   agent != nullptr ? agent : "默认");
        text = fetch(url, agent);
        if (!text.empty() && !isHtml(text)) break;
    }

    if (text.empty()) {
        setLastError("下载配置失败（网络不通或该地址无法访问）：" + url);
        if (error != nullptr) *error = last_error_;
        return false;
    }

    // 2a) 二进制 body（如伪装成图片的配置）——尝试从中提取 JSON
    //     isHtml 只识别 '<' 开头，二进制内容不满足，但也无法直接 JSON 解析。
    //     先用 extractBase64Config 检测：
    //       - 若 body 本身是 JSON（以 '{' 起头），直接返回原文。
    //       - 若 body 是 JPEG/二进制但内嵌 base64 配置块，解码后返回。
    //       - 若 body 是图片但明文 JSON 嵌在其中，截取 '{' 到 '}' 返回。
    if (!isHtml(text) && !str::looksLikeConfig(text)) {
        const std::string extracted = str::extractBase64Config(text);
        if (!extracted.empty()) {
            TVBOX_LOGI(kLogTag, "从二进制 body 中提取到配置 JSON（%zu 字节）", extracted.size());
            return loadFromJson(extracted, error);
        }
        // 仍然无法识别，继续往下走让 loadFromJson 给出解析错误
    }

    // 2b) 仍是网页 -> 当成导航页，从页面里挖出真正的接口地址逐个尝试
    if (isHtml(text)) {
        const std::vector<std::string> candidates = str::extractUrls(text);
        TVBOX_LOGI(kLogTag, "%s 是导航页，页面里找到 %zu 个候选地址", url.c_str(),
                   candidates.size());

        for (const auto& candidate : candidates) {
            if (candidate == url) continue;

            const std::string body = fetch(candidate, nullptr);
            if (body.empty() || isHtml(body)) continue;
            if (!str::looksLikeConfig(body)) continue;

            TVBOX_LOGI(kLogTag, "采用页面中的接口地址：%s", candidate.c_str());
            return loadFromJson(body, error);
        }

        setLastError("该地址是导航网页而不是配置。「" + url + "」 页面里找到 " +
                     std::to_string(candidates.size()) +
                     " 个候选地址，但都不是有效配置。"
                     "请在浏览器打开该页面，点「复制」把复制到的地址贴进来。");
        if (error != nullptr) *error = last_error_;
        return false;
    }

    return loadFromJson(text, error);
}

bool Engine::loadFromJson(const std::string& config_json, std::string* error) {
    JsonValue root;
    std::string parse_error;
    if (!JsonParser::parse(config_json, root, &parse_error)) {
        setLastError("配置 JSON 解析失败：" + parse_error);
        if (error != nullptr) *error = parse_error;
        return false;
    }

    const JsonValue& sites = root.get("sites");
    if (!sites.isArray()) {
        setLastError("配置中缺少 sites 数组");
        if (error != nullptr) *error = "配置中缺少 sites 数组";
        return false;
    }

    // 顶层 spider 字段：csp_XXX 这类站点共用的 jar
    const std::string default_jar = root.get("spider").asString();
    if (!default_jar.empty()) {
        TVBOX_LOGD(kLogTag, "配置指定的 spider jar：%s", default_jar.c_str());
    }

    int loaded = 0;
    ResolvedJars resolved;
    int skipped = 0;
    // 全部失败时把最后一条真实原因回给上层，避免壳只显示"加载到 0 个源"
    std::string last_failure;
    std::string last_failure_key;

    for (size_t i = 0; i < sites.size(); ++i) {
        const JsonValue& site = sites.at(i);
        if (!site.isObject()) continue;

        SourceConfig config;
        config.key = site.get("key").asString();
        config.name = site.get("name").asString();
        config.type = static_cast<int>(site.get("type").asInt(3));
        config.searchable = site.get("searchable").asBool(true);
        config.quick_search = site.get("quickSearch").asBool(false);

        // ext 在真实配置里既可能是字符串，也可能是 JSON 对象，统一存成 JSON 文本
        const JsonValue& ext_value = site.get("ext");
        if (ext_value.isString()) {
            config.ext = ext_value.asString();
        } else if (ext_value.isObject() || ext_value.isArray()) {
            config.ext = toJson(ext_value);
        }

        if (config.key.empty()) {
            ++skipped;
            continue;
        }

        const std::string api = site.get("api").asString();
        if (api.empty()) {
            ++skipped;
            continue;
        }

        // ----------------------------------------------------------------
        // 按类型分发
        //
        //   0 / 1 / 4   CMS（苹果CMS JSON/XML 接口）—— 纯 HTTP，直接可用
        //   3           Spider —— csp_XXX / .jar / .dex / .js / .py
        //   5           Kazumi 规则源 —— 暂不支持
        //   2           Android 专属 —— 无法移植
        // ----------------------------------------------------------------
        if (config.type == 0 || config.type == 1 || config.type == 4) {
            config.api = api;
            std::string source_error;
            if (loadSource(config, &source_error)) {
                ++loaded;
            } else {
                TVBOX_LOGW(kLogTag, "CMS 源 %s 加载失败：%s", config.key.c_str(),
                           source_error.c_str());
                last_failure = source_error;
                last_failure_key = config.key;
                ++skipped;
            }
            continue;
        }

        if (config.type == 2) {
            TVBOX_LOGD(kLogTag, "跳过 Android 专属源 %s", config.key.c_str());
            ++skipped;
            continue;
        }

        if (config.type == 5) {
            TVBOX_LOGD(kLogTag, "跳过 Kazumi 规则源 %s（暂未实现）", config.key.c_str());
            ++skipped;
            continue;
        }

        if (config.type != 3) {
            TVBOX_LOGD(kLogTag, "跳过未知类型源 %s（type=%d）", config.key.c_str(), config.type);
            ++skipped;
            continue;
        }

        // ---- type 3：Spider ----

        if (str::startsWith(api, "csp_")) {
            // TVBox 约定：csp_XXX = 顶层 spider jar 里的 XXX 类
            config.class_hint = api.substr(4);
            const std::string site_jar = site.get("jar").asString();
            config.api = site_jar.empty() ? default_jar : site_jar;

            if (config.api.empty()) {
                TVBOX_LOGW(kLogTag, "站点 %s 使用 %s，但配置没有指定 spider jar",
                           config.key.c_str(), api.c_str());
                ++skipped;
                continue;
            }
        } else if (str::endsWith(api, ".jar") || str::endsWith(api, ".dex")) {
            // 老写法：站点直接指向自己的 jar/dex
            config.api = api;
        } else if (str::endsWith(api, ".js") || str::startsWith(api, "js:") ||
                   str::startsWith(api, "./js")) {
            // JS 脚本源：需要 JS 引擎，暂不支持
            TVBOX_LOGD(kLogTag, "跳过 JS 脚本源 %s（api=%s）", config.key.c_str(), api.c_str());
            ++skipped;
            continue;
        } else if (str::startsWith(api, "py_") || str::endsWith(api, ".py")) {
            // Python 脚本源
            TVBOX_LOGD(kLogTag, "跳过 Python 脚本源 %s（api=%s）", config.key.c_str(), api.c_str());
            ++skipped;
            continue;
        } else if (str::startsWith(api, "http://") || str::startsWith(api, "https://")) {
            // 远程地址但后缀不明：按 jar 尝试（不少源把 jar 藏在 .jpg/.txt 后面）
            config.api = api;
        } else {
            TVBOX_LOGD(kLogTag, "跳过无法识别的源 %s（api=%s）", config.key.c_str(), api.c_str());
            ++skipped;
            continue;
        }

        std::string source_error;
        if (loadSource(config, &source_error, &resolved)) {
            ++loaded;
        } else {
            TVBOX_LOGW(kLogTag, "跳过源 %s：%s", config.key.c_str(), source_error.c_str());
            last_failure = source_error;
            last_failure_key = config.key;
            ++skipped;
        }
    }

    TVBOX_LOGI(kLogTag, "配置加载完成：成功 %d 个源，跳过 %d 项", loaded, skipped);

    // 一个都没成功：把真实原因抛给上层，否则壳只能显示"0 个源"
    if (loaded == 0 && skipped > 0) {
        std::string message = "没有源加载成功（共跳过 " + std::to_string(skipped) + " 项）";
        if (!last_failure.empty()) {
            message += "。以「" + last_failure_key + "」为例：" + last_failure;
        }
        setLastError(message);
        if (error != nullptr) *error = message;
        return false;
    }

    if (loaded == 0) {
        setLastError("没有任何源加载成功");
        if (error != nullptr) *error = last_error_;
        return false;
    }
    return true;
}

bool Engine::unloadSource(const std::string& key) {
    auto it = sources_.find(key);
    if (it == sources_.end()) return false;

    // 只有 DEX Spider 需要显式销毁；CMS 源析构即可
    if (auto* jar_source = dynamic_cast<SpiderSource*>(it->second.get())) {
        if (Spider* spider = jar_source->spider()) spider->destroy();
    }
    sources_.erase(it);
    return true;
}

void Engine::unloadAll() {
    for (auto& entry : sources_) {
        if (auto* jar_source = dynamic_cast<SpiderSource*>(entry.second.get())) {
            if (Spider* spider = jar_source->spider()) spider->destroy();
        }
    }
    sources_.clear();
}

std::vector<std::string> Engine::sourceKeys() const {
    std::vector<std::string> keys;
    keys.reserve(sources_.size());
    for (const auto& entry : sources_) {
        keys.push_back(entry.first);
    }
    return keys;
}

bool Engine::hasSource(const std::string& key) const {
    return sources_.find(key) != sources_.end();
}

Spider* Engine::getSpider(const std::string& key) {
    auto it = sources_.find(key);
    if (it == sources_.end()) return nullptr;
    // CMS 源没有 DEX Spider 实例，返回 nullptr 由调用方判断
    auto* jar_source = dynamic_cast<SpiderSource*>(it->second.get());
    return jar_source != nullptr ? jar_source->spider() : nullptr;
}

std::string Engine::sourceKind(const std::string& key) const {
    auto it = sources_.find(key);
    return it == sources_.end() ? std::string() : std::string(it->second->kind());
}

namespace {

// 取源，找不到时写入错误信息
ISource* findSource(std::unordered_map<std::string, std::unique_ptr<ISource>>& sources,
                    const std::string& key, std::string& last_error) {
    auto it = sources.find(key);
    if (it == sources.end()) {
        last_error = "源不存在：" + key;
        return nullptr;
    }
    return it->second.get();
}

} // namespace

std::string Engine::homeContent(const std::string& key, bool filter) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return std::string();
    std::string result = source->homeContent(filter);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

std::string Engine::homeVideoContent(const std::string& key) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return {};
    std::string result = source->homeVideoContent();
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

std::string Engine::liveContent(const std::string& key, const std::string& url) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return {};
    std::string result = source->liveContent(url);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

std::string Engine::categoryContent(const std::string& key, const std::string& tid,
                                    const std::string& page, bool filter,
                                    const std::string& extend_json) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return std::string();
    std::string result = source->categoryContent(tid, page, filter, extend_json);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

std::string Engine::detailContent(const std::string& key, const std::vector<std::string>& ids) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return std::string();
    std::string result = source->detailContent(ids);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

std::string Engine::searchContent(const std::string& key, const std::string& keyword,
                                  bool quick, const std::string& page) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return std::string();
    std::string result = source->searchContent(keyword, quick, page);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

namespace {

template <typename Call>
std::vector<Engine::BatchResult> runSourceBatch(
        std::unordered_map<std::string, std::unique_ptr<ISource>>& loaded,
        const std::vector<std::string>& keys, size_t concurrency, const char* empty_error,
        Call call) {
    std::vector<Engine::BatchResult> results(keys.size());
    std::vector<ISource*> sources;
    sources.reserve(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        sources.push_back(findSource(loaded, keys[i], results[i].error));
    }

    std::atomic<size_t> next{0};
    const auto run = [&] {
        for (size_t i = next.fetch_add(1, std::memory_order_relaxed); i < sources.size();
             i = next.fetch_add(1, std::memory_order_relaxed)) {
            if (!sources[i]) continue;
            auto& result = results[i];
            try {
                result.text = call(*sources[i]);
                if (result.text.empty()) {
                    result.error = sources[i]->lastError();
                    if (result.error.empty()) result.error = empty_error;
                }
            } catch (const std::exception& exception) {
                result.error = exception.what();
            } catch (...) {
                result.error = "未知异常";
            }
        }
    };
    std::vector<std::future<void>> workers;
    const size_t count = std::min(concurrency, sources.size());
    for (size_t i = 1; i < count; ++i) workers.push_back(std::async(std::launch::async, run));
    run();
    for (auto& worker : workers) worker.get();
    return results;
}

} // namespace

std::vector<Engine::BatchResult> Engine::homeBatch(const std::vector<std::string>& keys,
        bool filter, size_t concurrency) {
    return runSourceBatch(sources_, keys, concurrency, "homeContent 返回空",
                          [&](ISource& source) { return source.homeContent(filter); });
}

std::vector<Engine::BatchResult> Engine::searchBatch(const std::vector<std::string>& keys,
        const std::string& keyword, bool quick, const std::string& page, size_t concurrency) {
    return runSourceBatch(sources_, keys, concurrency, "searchContent 返回空",
                          [&](ISource& source) { return source.searchContent(keyword, quick, page); });
}

std::string Engine::playerContent(const std::string& key, const std::string& flag,
                                  const std::string& id,
                                  const std::vector<std::string>& vip_flags) {
    last_error_.clear();
    ISource* source = findSource(sources_, key, last_error_);
    if (source == nullptr) return std::string();
    std::string result = source->playerContent(flag, id, vip_flags);
    if (result.empty()) last_error_ = source->lastError();
    return result;
}

} // namespace tvbox
