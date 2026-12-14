#include "spider/spider_loader.h"

#include <chrono>

#include "json/json_builder.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {
const char* kLogTag = "loader";


std::string pickSpiderClass(const DexBundle& bundle, const std::string& hint) {
    if (!hint.empty()) {
        const bool qualified = hint.find('.') != std::string::npos;
        std::string descriptor = qualified ? "L" : "Lcom/github/catvod/spider/";
        for (const char c : hint) descriptor.push_back(c == '.' ? '/' : c);
        descriptor += ';';
        const auto* exact = bundle.findClass(descriptor);
        if (!exact || exact->isInterface() || exact->isAbstract()) return {};
        if (qualified || (descriptor != kCatVodSpiderClass && bundle.isAssignable(descriptor, kCatVodSpiderClass)) ||
            bundle.findMethod(descriptor, "homeContent", "(Z)Ljava/lang/String;")) return descriptor;
        return {};
    }
    const DexFile* fallback_dex = nullptr;
    std::string first_candidate;
    std::string first_named_spider;
    std::string first_spider_subclass;
    for (const auto& name : bundle.classNames()) {
        const auto* info = bundle.findClass(name);
        if (info == nullptr || info->isInterface() || info->isAbstract()) continue;
        const bool subclass = name != kCatVodSpiderClass && bundle.isAssignable(name, kCatVodSpiderClass);
        const bool has_home = static_cast<bool>(bundle.findMethod(name, "homeContent", "(Z)Ljava/lang/String;"));
        if (!subclass && !has_home) continue;
        if (subclass && first_spider_subclass.empty()) first_spider_subclass = name;
        if (!has_home) continue;
        const auto* dex = bundle.findDex(name);
        if (fallback_dex == nullptr) {
            fallback_dex = dex;
            first_candidate = name;
        }
        if (dex == fallback_dex && first_named_spider.empty() && name.find("Spider") != std::string::npos) {
            first_named_spider = name;
        }
    }
    if (first_candidate.empty()) first_candidate = first_spider_subclass;
    return first_named_spider.empty() ? first_candidate : first_named_spider;
}

} // namespace

// ============================================================================
// SpiderSource
// ============================================================================

SpiderSource::SpiderSource() = default;
SpiderSource::~SpiderSource() = default;

bool SpiderSource::load(const SourceConfig& config, const SpiderContext& base_context,
                        std::string* error) {
    const auto started = std::chrono::steady_clock::now();
    auto checkpoint = started;
    const auto timing = [&](const char* stage, bool ok) {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration<double, std::milli>(now - checkpoint).count();
        TVBOX_LOGD(kLogTag, "Spider warm stage=%s ok=%d elapsed_ms=%.3f", stage, ok ? 1 : 0, elapsed);
        checkpoint = now;
    };
    config_ = config;
    context_ = base_context;
    context_.site_key = config_.key;

    if (config_.ext.empty()) {
        context_.extend.clear();
    } else {
        context_.extend = config_.ext;
    }

    // 每个源独立一个 HTTP 客户端（Cookie 互不影响，也避免并发问题）
    http_ = std::make_unique<HttpClient>();
    http_->setUserAgent(context_.user_agent);
    http_->setTimeoutMs(context_.timeout_ms);
    http_->setVerifySsl(context_.verify_ssl);
    context_.http = http_.get();

    const std::string jar_path =
        config_.jar_path.empty() ? config_.api : config_.jar_path;

    std::string locate_error;
    dex_bundle_ = DexBundle::acquire(jar_path, base_context.cache_dir, locate_error);
    timing("carrier", static_cast<bool>(dex_bundle_));
    if (!dex_bundle_) {
        last_error_ = locate_error;
        if (error != nullptr) *error = last_error_;
        return false;
    }
    class_descriptor_ = pickSpiderClass(*dex_bundle_, config_.class_hint);
    timing("class", !class_descriptor_.empty());
    if (class_descriptor_.empty()) {
        last_error_ = "JAR 中未找到 Spider 实现类";
        if (!config_.class_hint.empty()) last_error_ += ": " + config_.class_hint;
        if (!locate_error.empty()) last_error_ += ": " + locate_error;
        if (error != nullptr) *error = last_error_;
        return false;
    }
    const auto* dex = dex_bundle_->findDex(class_descriptor_);
    TVBOX_LOGD(kLogTag, "源 %s 选用 %s 中的 %s", config_.key.c_str(),
               dex_bundle_->entryName(*dex).c_str(), class_descriptor_.c_str());

    heap_ = std::make_unique<ObjectHeap>();
    interpreter_ = std::make_unique<BytecodeInterpreter>(*dex_bundle_, *heap_);
    interpreter_->setInstructionLimit(context_.instruction_limit == 0 ? SIZE_MAX : context_.instruction_limit);
    interpreter_->setCpuTimeLimit(context_.cpu_time_limit_ms);
    interpreter_->setGcThreshold(context_.gc_threshold_bytes);
    spider_ = std::make_unique<Spider>(context_, *heap_, *interpreter_);
    const bool created = spider_->create(class_descriptor_);
    timing("construct", created);
    if (!created) {
        last_error_ = spider_->lastError();
        if (error != nullptr) *error = last_error_;
        return false;
    }

    const bool initialized = spider_->init(config_.ext);
    timing("init", initialized);
    if (!initialized) {
        last_error_ = "Spider init: " + spider_->lastError();
        if (error != nullptr) *error = last_error_;
        spider_.reset();
        return false;
    }

    TVBOX_LOGI(kLogTag, "源 %s 已加载：%s（类 %s）", config_.key.c_str(), config_.name.c_str(),
               class_descriptor_.c_str());
    return true;
}

// ============================================================================
// ISource 实现：转发到 DEX 里的 Spider 实例
// ============================================================================

namespace {

} // namespace

std::string SpiderSource::homeContent(bool filter) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    std::string result = spider_->homeContent(filter);
    if (result.empty()) {
        last_error_ = spider_->lastError();
        return {};
    }
    return result;
}

std::string SpiderSource::homeVideoContent() {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    std::string result = spider_->homeVideoContent();
    last_error_ = spider_->lastError();
    return result;
}

std::string SpiderSource::liveContent(const std::string& url) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    std::string result = spider_->liveContent(url);
    last_error_ = spider_->lastError();
    return result;
}

std::string SpiderSource::categoryContent(const std::string& tid, const std::string& page,
                                          bool filter, const std::string& extend_json) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }

    JsonValue extend;
    if (!extend_json.empty()) {
        JsonValue parsed;
        std::string parse_error;
        if (JsonParser::parse(extend_json, parsed, &parse_error) && parsed.isObject()) {
            extend = parsed;
        } else {
            TVBOX_LOGD(kLogTag, "忽略无效分类筛选参数 JSON");
        }
    }

    std::string result = spider_->categoryContent(tid, page, filter, extend);
    if (result.empty()) {
        last_error_ = spider_->lastError();
        return {};
    }
    return result;
}

std::string SpiderSource::detailContent(const std::vector<std::string>& ids) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    const auto dialogs_before = interpreter_->dialogGeneration();
    std::string result = spider_->detailContent(ids);
    if (result.empty()) {
        last_error_ = spider_->lastError();
        return {};
    }
    if (ids.size() != 1 || ids.front().empty() ||
        ids.front().find_first_of("#$\r\n\0", 0, 5) != std::string::npos ||
        interpreter_->dialogGeneration() != dialogs_before) return result;

    auto detail = JsonParser::parse(result);
    const auto& items = detail.get("list");
    if (!items.isArray() || items.size() != 1) return result;
    auto item = items.at(0);
    const auto& play_url = item.get("vod_play_url");
    const auto flag = str::trim(item.get("vod_play_from").asString());
    if (!item.isObject() || item.get("vod_id").asString() != ids.front() ||
        !item.get("vod_name").asString().empty() || !item.get("vod_tag").isNull() ||
        !play_url.isString() || !play_url.asString().empty() ||
        flag.empty() || flag.find_first_of("#$\r\n") != std::string::npos) return result;

    const auto playback = JsonParser::parse(spider_->playerContent(flag, ids.front(), {}));
    const auto url = playback.get("url").asString();
    const auto authority = url.rfind("https://", 0) == 0 ? 8u :
                           url.rfind("http://", 0) == 0 ? 7u : 0u;
    if (interpreter_->dialogGeneration() != dialogs_before ||
        playback.get("parse").toStringValue() != "0" ||
        (playback.has("jx") && playback.get("jx").toStringValue() != "0") ||
        authority == 0 || url.size() <= authority ||
        url.find_first_of("/?#", authority) == authority ||
        url.find_first_of(" \t\r\n\0", 0, 5) != std::string::npos) return result;

    TVBOX_LOGD(kLogTag, "detailContent: confirmed direct playback for source %s", config_.key.c_str());
    item.set("vod_play_url", JsonValue::makeString(ids.front()));
    auto playable = JsonValue::makeArray();
    playable.push(item);
    detail.set("list", playable);
    return toJson(detail);
}

std::string SpiderSource::searchContent(const std::string& keyword, bool quick,
                                         const std::string& page) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    std::string result = spider_->searchContent(keyword, quick, page);
    if (result.empty()) {
        last_error_ = spider_->lastError();
        return {};
    }
    return result;
}

std::string SpiderSource::playerContent(const std::string& flag, const std::string& id,
                                         const std::vector<std::string>& vip_flags) {
    if (!spider_) {
        last_error_ = "源未就绪";
        return {};
    }
    last_error_.clear();
    std::string result = spider_->playerContent(flag, id, vip_flags);
    if (result.empty()) {
        last_error_ = spider_->lastError();
        return {};
    }
    return result;
}

} // namespace tvbox
