#include "core/tvbox_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>


#include "core/constants.h"
#include "core/engine.h"
#include "json/json_builder.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace {

// 每个 C 句柄包一层：引擎 + 结果缓冲
// 结果缓冲让返回的 const char* 在下次调用前保持有效
struct ApiHandle {
    tvbox::Engine engine;
    int batch_concurrency = TVBOX_DEFAULT_SEARCH_CONCURRENCY;
    std::string buffer;
    std::string error;
    tvbox::ProxyResponse proxy;
    std::string proxy_headers;
};

ApiHandle* toHandle(void* engine) {
    return static_cast<ApiHandle*>(engine);
}

const char* copyResult(ApiHandle* handle, const std::string& text) {
    handle->error.clear();
    handle->buffer = tvbox::str::normalizeUtf8Surrogates(text);
    return handle->buffer.c_str();
}

const char* fail(ApiHandle* handle, const char* message) {
    handle->error = message != nullptr ? message : "未知错误";
    return nullptr;
}

template <typename Call>
const char* callSourceBatch(ApiHandle* handle, const char* keys_json, const char* array_error,
                            const char* key_error, Call call) {
    try {
        tvbox::JsonValue parsed;
        if (!keys_json || !tvbox::JsonParser::parse(keys_json, parsed) || !parsed.isArray()) {
            return fail(handle, array_error);
        }
        std::vector<std::string> keys;
        std::unordered_set<std::string> seen;
        for (const auto& value : parsed.items()) {
            auto key = value.asString();
            if (!value.isString() || key.empty()) return fail(handle, key_error);
            if (seen.insert(key).second) keys.push_back(std::move(key));
        }

        const auto results = call(keys, static_cast<size_t>(handle->batch_concurrency));
        tvbox::JsonBuilder response;
        response.beginArray();
        for (size_t i = 0; i < keys.size(); ++i) {
            const auto& result = results[i];
            response.beginObject().key("key").value(keys[i]).key("data");
            if (result.error.empty()) response.value(result.text).key("error").nullValue();
            else response.nullValue().key("error").value(result.error);
            response.endObject();
        }
        return copyResult(handle, response.endArray().str());
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* copySpiderText(ApiHandle* handle, const std::string& text) {
    const std::string& error = handle->engine.lastError();
    if (!error.empty()) return fail(handle, error.c_str());

    handle->error.clear();
    return copyResult(handle, text);
}

tvbox::Spider* requireJarSpider(ApiHandle* handle, const char* key) {
    if (key == nullptr) {
        fail(handle, "Spider call requires a source key");
        return nullptr;
    }
    auto* spider = handle->engine.getSpider(key);
    if (!spider) {
        handle->error = handle->engine.hasSource(key) ? "Operation requires a JAR Spider"
                                                       : "源不存在：" + std::string(key);
    }
    return spider;
}

template <typename Call>
int callVideoCheck(void* engine, const char* key, Call call) {
    auto* handle = toHandle(engine);
    if (!handle) return -1;
    try {
        auto* spider = requireJarSpider(handle, key);
        if (!spider) return -1;
        const bool result = call(*spider);
        handle->error = spider->lastError();
        if (handle->error.empty()) return result ? 1 : 0;
    } catch (const std::exception& exception) {
        fail(handle, exception.what());
    } catch (...) {
        fail(handle, "未知异常");
    }
    return -1;
}

std::vector<std::string> splitIds(const char* ids) {
    std::vector<std::string> result;
    if (ids == nullptr) return result;

    for (const std::string& part : tvbox::str::split(ids, ",")) {
        const std::string trimmed = tvbox::str::trim(part);
        if (!trimmed.empty()) result.push_back(trimmed);
    }
    return result;
}

std::vector<std::string> splitSpiderIds(const char* ids) {
    if (ids == nullptr) return {};
    const std::string raw(ids);
    if (raw.find("$$$") != std::string::npos || raw.find("://") != std::string::npos ||
        tvbox::str::startsWith(raw, "{")) {
        return {raw};
    }
    // SpiderHost uses Java String.split(","): retain whitespace and interior
    // empty fields, drop trailing empty fields only after a delimiter match.
    auto parts = tvbox::str::split(raw, ",");
    if (!raw.empty()) {
        while (!parts.empty() && parts.back().empty()) parts.pop_back();
    }
    return parts;
}

std::vector<std::string> splitVipFlags(const char* flags) {
    std::vector<std::string> result;
    if (flags == nullptr) return result;

    // SpiderHost uses String.trim(), which strips ASCII bytes through U+0020.
    for (const std::string& part : tvbox::str::split(flags, ",")) {
        size_t first = 0;
        size_t end = part.size();
        while (first < end && static_cast<unsigned char>(part[first]) <= 0x20) ++first;
        while (first < end && static_cast<unsigned char>(part[end - 1]) <= 0x20) --end;
        if (first < end) result.push_back(part.substr(first, end - first));
    }
    return result;
}

int callProxy(void* engine, const char* key, const char* params_json,
              tvbox_proxy_response* response, bool playback) {
    using tvbox::ErrorCode;
    ApiHandle* handle = toHandle(engine);
    if (response != nullptr) *response = {};
    if (handle == nullptr) return static_cast<int>(ErrorCode::InvalidArgument);

    try {
        handle->proxy = {};
        tvbox::CloudCookieScope scope(handle->engine.cloudCookies());
        handle->proxy_headers.clear();
        if (key == nullptr || response == nullptr) {
            handle->error = "proxy requires a source key and response output";
            return static_cast<int>(ErrorCode::InvalidArgument);
        }
        tvbox::Spider* spider = handle->engine.getSpider(key);
        if (spider == nullptr) {
            handle->error = handle->engine.hasSource(key) ? "proxy requires a JAR Spider"
                                                            : "源不存在：" + std::string(key);
            return static_cast<int>(ErrorCode::NotLoaded);
        }
        tvbox::JsonValue params = tvbox::JsonValue::makeObject();
        if (params_json != nullptr && *params_json != '\0' &&
            (!tvbox::JsonParser::parse(params_json, params) || !params.isObject())) {
            handle->error = "proxy params must be a JSON object";
            return static_cast<int>(ErrorCode::InvalidArgument);
        }
        if (params.get(tvbox::kSpiderInstanceProxyParam).toStringValue() == "1") {
            params.remove(tvbox::kSpiderInstanceProxyParam);
            playback = false;
        }
        for (const auto& member : params.members()) {
            if (member.second.isObject() || member.second.isArray()) {
                handle->error = "proxy parameters must be JSON scalars or null";
                return static_cast<int>(ErrorCode::InvalidArgument);
            }
        }

        const auto start = std::chrono::steady_clock::now();
        tvbox::ProxyResponse result;
        const bool ok = spider->proxy(params, playback, result);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        TVBOX_LOGD("proxy", "source=%s mode=%s status=%d failed=%d elapsed_ms=%lld",
                   key, playback ? "playback" : "instance", ok ? result.status_code : 0,
                   !ok, static_cast<long long>(elapsed));
        if (!ok) {
            handle->error = spider->lastError();
            return static_cast<int>(ErrorCode::InvokeFailed);
        }

        handle->error.clear();
        if (result.status_code == 0) return 0;
        handle->proxy_headers = tvbox::toJson(result.headers);
        handle->proxy = std::move(result);
        const auto& stored = handle->proxy;
        response->status_code = stored.status_code;
        response->content_type = stored.content_type.c_str();
        response->headers_json = handle->proxy_headers.c_str();
        response->body_size = stored.body.size();
        if (!stored.body.empty()) {
            response->body = reinterpret_cast<const unsigned char*>(stored.body.data());
        }
        return 0;
    } catch (const std::exception& exception) {
        handle->error = exception.what();
    } catch (...) {
        handle->error = "未知异常";
    }
    return static_cast<int>(ErrorCode::InternalError);
}

} // namespace

// ============================================================================
// 基础信息
// ============================================================================

const char* TVBOX_CALL tvbox_version(void) {
    return tvbox::kVersion;
}

int TVBOX_CALL tvbox_api_version(void) {
    return tvbox::kApiVersion;
}

int TVBOX_CALL tvbox_sha256_batch(const tvbox_byte_span* inputs, size_t count,
    unsigned char* output, size_t output_size, int workers) {
    if (workers < 1 || workers > TVBOX_MAX_HASH_WORKERS) return -1;
    if (count == 0) return 0;
    if (!inputs || !output || count > output_size / TVBOX_SHA256_DIGEST_SIZE) return -1;
    for (size_t index = 0; index < count; ++index) {
        if (!inputs[index].data && inputs[index].size != 0) return -1;
    }

    const size_t active = std::min(count, static_cast<size_t>(workers));
    const auto hashRange = [=](size_t worker) {
        for (size_t index = worker; index < count; index += active) {
            const auto& input = inputs[index];
            const auto* bytes = static_cast<const char*>(input.data);
            const auto digest = tvbox::crypto::sha256Raw(std::string(bytes ? bytes : "", input.size));
            std::memcpy(output + index * TVBOX_SHA256_DIGEST_SIZE, digest.data(), digest.size());
        }
    };

    try {
        std::vector<std::future<void>> tasks;
        tasks.reserve(active - 1);
        for (size_t worker = 1; worker < active; ++worker) {
            tasks.emplace_back(std::async(std::launch::async, hashRange, worker));
        }
        hashRange(0);
        for (auto& task : tasks) task.get();
        return 0;
    } catch (...) {
        return -2;
    }
}

int TVBOX_CALL tvbox_pow_solve(const char* prefix, const unsigned char* target_digest,
    size_t target_size, unsigned long long start_nonce, unsigned long long end_nonce,
    int workers, unsigned long long* nonce_out) {
    if (!prefix || !target_digest || target_size != TVBOX_POW_DIGEST_SIZE || !nonce_out ||
        start_nonce >= end_nonce || workers < 1 || workers > TVBOX_MAX_POW_WORKERS) {
        return -1;
    }

    const size_t prefix_size = std::strlen(prefix);
    // 候选串是「前缀 + 十进制 nonce」，前缀超过这个长度说明调用方给错了参数。
    if (prefix_size > (1u << 20) || prefix_size + 20 > 0x7fffffffu) return -1;

    // 前缀部分的中继状态只算一次，之后每个候选只压缩「nonce 尾串 + 填充」，
    // 省掉每候选的整段 rehash 与堆分配。
    const tvbox::crypto::Sha256Prefix state(std::string_view(prefix, prefix_size));

    const unsigned long long span = end_nonce - start_nonce;
    const size_t active = static_cast<size_t>(std::min<unsigned long long>(
        span, static_cast<unsigned long long>(workers)));

    // 块级游标：候选按 kChunk 切片，线程领一块算一块。静态连续切分在命中点偏后时
    // 会让先拿到前段的线程整段空转，实测 8 线程只有 2.4 倍加速，改成窃取后
    // 命中所在的那一块会立刻被任意空闲线程领走。
    constexpr unsigned long long kChunk = 8192;
    std::atomic<unsigned long long> cursor{0};
    std::atomic<unsigned long long> best{end_nonce};
    std::atomic<bool> found{false};

    const auto scan = [&]() {
        std::array<char, 32> tail{};
        unsigned char digest[TVBOX_POW_DIGEST_SIZE] = {};
        while (!found.load(std::memory_order_relaxed)) {
            const unsigned long long begin = cursor.fetch_add(kChunk, std::memory_order_relaxed);
            if (begin >= span) return;
            const unsigned long long limit = std::min<unsigned long long>(kChunk, span - begin);
            for (unsigned long long offset = 0; offset < limit; ++offset) {
                const unsigned long long nonce = start_nonce + begin + offset;
                const auto converted = std::to_chars(tail.data(), tail.data() + tail.size(), nonce);
                if (converted.ec != std::errc{}) return;
                // digest() 只读共享 state，各线程互不影响。
                state.digest(std::string_view(tail.data(),
                                              static_cast<size_t>(converted.ptr - tail.data())),
                             digest);
                if (std::memcmp(digest, target_digest, TVBOX_POW_DIGEST_SIZE) != 0) continue;
                unsigned long long current = best.load(std::memory_order_relaxed);
                while (nonce < current && !best.compare_exchange_weak(
                           current, nonce, std::memory_order_relaxed, std::memory_order_relaxed)) {
                }
                found.store(true, std::memory_order_relaxed);
                return;
            }
        }
    };

    std::vector<std::thread> threads;
    if (active > 1) threads.reserve(active - 1);
    try {
        for (size_t worker = 1; worker < active; ++worker) threads.emplace_back(scan);
    } catch (...) {
        // 起线程失败时先让已起的线程收工，避免继续空转。
        found.store(true, std::memory_order_relaxed);
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
        return -2;
    }
    scan();
    for (auto& thread : threads) {
        if (thread.joinable()) thread.join();
    }
    if (!found.load(std::memory_order_relaxed)) return 1;
    *nonce_out = best.load(std::memory_order_relaxed);
    return 0;
}

// ============================================================================
// 生命周期
// ============================================================================

void* TVBOX_CALL tvbox_create(void) {
    try {
        return new ApiHandle();
    } catch (...) {
        return nullptr;
    }
}

void TVBOX_CALL tvbox_destroy(void* engine) {
    if (engine == nullptr) return;
    try {
        delete toHandle(engine);
    } catch (...) {
        // 析构中不允许异常逃逸到 C 边界
    }
}

// ============================================================================
// 配置
// ============================================================================

int TVBOX_CALL tvbox_set_option(void* engine, const char* name, const char* value) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || name == nullptr) return static_cast<int>(tvbox::ErrorCode::InvalidArgument);

    try {
        handle->engine.setOption(name, value != nullptr ? value : "");
        handle->error.clear();
        return static_cast<int>(tvbox::ErrorCode::Ok);
    } catch (const std::exception& error) {
        handle->error = error.what();
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    } catch (...) {
        handle->error = "未知异常";
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    }
}

int TVBOX_CALL tvbox_set_cloud_cookies(void* engine, const char* cookies_json) {
    auto* handle = toHandle(engine);
    if (!handle) return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    try {
        handle->engine.setCloudCookies(cookies_json ? cookies_json : "");
        handle->error.clear();
        return 0;
    } catch (const std::exception& error) {
        handle->error = error.what();
    } catch (...) {
        handle->error = "Unable to configure cloud cookies";
    }
    return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
}

int TVBOX_CALL tvbox_set_cache_dir(void* engine, const char* path) {
    return tvbox_set_option(engine, "cache_dir", path);
}

const char* TVBOX_CALL tvbox_get_cache_dir(void* engine) {
    auto* handle = toHandle(engine);
    if (!handle) return nullptr;
    try {
        return copyResult(handle, handle->engine.getOption("cache_dir"));
    } catch (const std::exception& error) {
        return fail(handle, error.what());
    } catch (...) {
        return fail(handle, "读取缓存目录失败");
    }
}

int TVBOX_CALL tvbox_load_config(void* engine, const char* config_json) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || config_json == nullptr) {
        return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    }

    try {
        std::string error;
        if (!handle->engine.loadFromJson(config_json, &error)) {
            handle->error = error;
            return static_cast<int>(tvbox::ErrorCode::LoadFailed);
        }
        handle->error.clear();
        return static_cast<int>(tvbox::ErrorCode::Ok);
    } catch (const std::exception& exception) {
        handle->error = exception.what();
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    } catch (...) {
        handle->error = "未知异常";
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    }
}

int TVBOX_CALL tvbox_load_config_url(void* engine, const char* config_url) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || config_url == nullptr) {
        return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    }

    try {
        std::string error;
        if (!handle->engine.loadFromUrl(config_url, &error)) {
            handle->error = error.empty() ? handle->engine.lastError() : error;
            return static_cast<int>(tvbox::ErrorCode::LoadFailed);
        }
        handle->error.clear();
        return static_cast<int>(tvbox::ErrorCode::Ok);
    } catch (const std::exception& exception) {
        handle->error = exception.what();
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    } catch (...) {
        handle->error = "未知异常";
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    }
}

int TVBOX_CALL tvbox_load_source(void* engine, const char* key, const char* name,
                                 const char* jar_path, const char* ext) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr || jar_path == nullptr) {
        return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    }

    try {
        tvbox::SourceConfig config;
        config.key = key;
        config.name = name != nullptr ? name : key;
        config.api = jar_path;
        config.jar_path = jar_path;
        config.ext = ext != nullptr ? ext : "";

        std::string error;
        std::string transport_suffix;
        if (!handle->engine.loadSourceWithTransport(config, &error, &transport_suffix)) {
            // 与 load_config 同一口径：本源加载期间的传输失败补在最后（已脱敏）。
            handle->error = error + transport_suffix;
            return static_cast<int>(tvbox::ErrorCode::LoadFailed);
        }
        handle->error.clear();
        return static_cast<int>(tvbox::ErrorCode::Ok);
    } catch (const std::exception& exception) {
        handle->error = exception.what();
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    } catch (...) {
        handle->error = "未知异常";
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    }
}

int TVBOX_CALL tvbox_unload_source(void* engine, const char* key) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr) {
        return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    }

    try {
        if (!handle->engine.unloadSource(key)) {
            handle->error = "源不存在：" + std::string(key);
            return static_cast<int>(tvbox::ErrorCode::NotLoaded);
        }
        handle->error.clear();
        return static_cast<int>(tvbox::ErrorCode::Ok);
    } catch (const std::exception& exception) {
        handle->error = exception.what();
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    } catch (...) {
        handle->error = "未知异常";
        return static_cast<int>(tvbox::ErrorCode::InternalError);
    }
}

const char* TVBOX_CALL tvbox_source_keys(void* engine) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr) return nullptr;

    try {
        return copyResult(handle, tvbox::str::join(handle->engine.sourceKeys(), ","));
    } catch (...) {
        return fail(handle, "枚举源失败");
    }
}

// ============================================================================
// Spider 业务
// ============================================================================

const char* TVBOX_CALL tvbox_home_content(void* engine, const char* key, int filter) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr) return nullptr;

    try {
        const std::string text = handle->engine.homeContent(key, filter != 0);
        if (text.empty()) return fail(handle, handle->engine.lastError().empty()
                                               ? "homeContent 返回空"
                                               : handle->engine.lastError().c_str());
        return copyResult(handle, text);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* TVBOX_CALL tvbox_home_batch(void* engine, const char* keys_json, int filter) {
    auto* handle = toHandle(engine);
    if (!handle) return nullptr;
    return callSourceBatch(handle, keys_json, "batch home requires a JSON key array",
                           "batch home requires non-empty keys",
                           [&](const auto& keys, size_t concurrency) {
                               return handle->engine.homeBatch(keys, filter != 0, concurrency);
                           });
}

const char* TVBOX_CALL tvbox_home_video_content(void* engine, const char* key) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr) return nullptr;
    if (key == nullptr) return fail(handle, "homeVideoContent requires a source key");

    try {
        return copySpiderText(handle, handle->engine.homeVideoContent(key));
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* TVBOX_CALL tvbox_live_content(void* engine, const char* key, const char* url) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr) return nullptr;
    if (key == nullptr) return fail(handle, "liveContent requires a source key");

    try {
        return copySpiderText(handle, handle->engine.liveContent(key, url != nullptr ? url : ""));
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* TVBOX_CALL tvbox_action(void* engine, const char* key, const char* action) {
    auto* handle = toHandle(engine);
    if (!handle) return nullptr;
    try {
        auto* spider = requireJarSpider(handle, key);
        if (!spider) return nullptr;
        const auto result = spider->action(action != nullptr ? action : "");
        if (!spider->lastError().empty()) return fail(handle, spider->lastError().c_str());
        return copyResult(handle, result);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

static int setDialogHandler(void* engine, tvbox_dialog_handler handler, void* user_data, bool thread_bound) {
    auto* handle = toHandle(engine);
    if (!handle) return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    try {
        tvbox::SpiderDialogHandler callback;
        if (handler) {
            callback = [handler, user_data, thread_bound, owner = std::this_thread::get_id()](const std::string& key, const std::string& spec,
                                            const std::string& feedback) {
                if (thread_bound && std::this_thread::get_id() != owner) return std::string();
                std::string result(64 * 1024, '\0');
                const int length = handler(user_data, key.c_str(), spec.c_str(),
                    feedback.empty() ? nullptr : feedback.c_str(), result.data(), result.size());
                if (length < 0 || static_cast<size_t>(length) > result.size()) {
                    throw std::runtime_error("Spider dialog handler failed");
                }
                result.resize(static_cast<size_t>(length));
                return result;
            };
        }
        handle->engine.setDialogHandler(std::move(callback));
        handle->error.clear();
        return 0;
    } catch (...) {
        fail(handle, "could not register Spider dialog handler");
        return static_cast<int>(tvbox::ErrorCode::InvokeFailed);
    }
}

int TVBOX_CALL tvbox_set_dialog_handler(void* engine, tvbox_dialog_handler handler, void* user_data) {
    return setDialogHandler(engine, handler, user_data, false);
}

int TVBOX_CALL tvbox_set_thread_dialog_handler(void* engine, tvbox_dialog_handler handler, void* user_data) {
    return setDialogHandler(engine, handler, user_data, true);
}

int TVBOX_CALL tvbox_manual_video_check(void* engine, const char* key) {
    return callVideoCheck(engine, key, [](tvbox::Spider& spider) { return spider.manualVideoCheck(); });
}

int TVBOX_CALL tvbox_is_video_format(void* engine, const char* key, const char* url) {
    return callVideoCheck(engine, key, [url](tvbox::Spider& spider) {
        return spider.isVideoFormat(url != nullptr ? url : "");
    });
}

const char* TVBOX_CALL tvbox_category_content(void* engine, const char* key, const char* tid,
                                              const char* page, int filter,
                                              const char* extend_json) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr || tid == nullptr) return nullptr;

    try {
        const std::string text =
            handle->engine.categoryContent(key, tid, page != nullptr ? page : "1", filter != 0,
                                           extend_json != nullptr ? extend_json : "");
        if (text.empty()) return fail(handle, handle->engine.lastError().empty()
                                               ? "categoryContent 返回空"
                                               : handle->engine.lastError().c_str());
        return copyResult(handle, text);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* TVBOX_CALL tvbox_detail_content(void* engine, const char* key, const char* ids) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr) return nullptr;

    try {
        const auto id_list = handle->engine.getSpider(key) != nullptr
                                 ? splitSpiderIds(ids) : splitIds(ids);
        const std::string text = handle->engine.detailContent(key, id_list);
        if (handle->engine.getSpider(key) != nullptr) return copySpiderText(handle, text);
        if (text.empty()) return fail(handle, handle->engine.lastError().empty()
                                               ? "detailContent 返回空"
                                               : handle->engine.lastError().c_str());
        return copyResult(handle, text);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

const char* TVBOX_CALL tvbox_search_content(void* engine, const char* key, const char* keyword,
                                            int quick) {
    return tvbox_search_content_ex(engine, key, keyword, quick, nullptr);
}

const char* TVBOX_CALL tvbox_search_content_ex(void* engine, const char* key, const char* keyword,
                                               int quick, const char* page) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr || keyword == nullptr) return nullptr;

    try {
        const std::string text =
            handle->engine.searchContent(key, keyword, quick != 0, page != nullptr ? page : "1");
        if (text.empty()) return fail(handle, handle->engine.lastError().empty()
                                               ? "searchContent 返回空"
                                               : handle->engine.lastError().c_str());
        return copyResult(handle, text);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

int TVBOX_CALL tvbox_set_search_concurrency(void* engine, int workers) {
    auto* handle = toHandle(engine);
    if (!handle) return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    if (workers < 1 || workers > TVBOX_MAX_SEARCH_CONCURRENCY) {
        fail(handle, "search concurrency is out of range");
        return static_cast<int>(tvbox::ErrorCode::InvalidArgument);
    }
    handle->batch_concurrency = workers;
    handle->error.clear();
    return 0;
}

int TVBOX_CALL tvbox_get_search_concurrency(void* engine) {
    const auto* handle = toHandle(engine);
    return handle ? handle->batch_concurrency : 0;
}

const char* TVBOX_CALL tvbox_search_batch(void* engine, const char* keys_json,
                                          const char* keyword, int quick, const char* page) {
    auto* handle = toHandle(engine);
    if (!handle) return nullptr;
    constexpr auto array_error = "batch search requires a JSON key array and keyword";
    if (!keyword) return fail(handle, array_error);
    return callSourceBatch(handle, keys_json, array_error, "batch search requires non-empty keys",
                           [&](const auto& keys, size_t concurrency) {
                               return handle->engine.searchBatch(keys, keyword, quick != 0,
                                                                 page ? page : "1", concurrency);
                           });
}

const char* TVBOX_CALL tvbox_player_content(void* engine, const char* key, const char* flag,
                                            const char* id) {
    return tvbox_player_content_ex(engine, key, flag, id, nullptr);
}

const char* TVBOX_CALL tvbox_player_content_ex(void* engine, const char* key, const char* flag,
                                               const char* id, const char* vip_flags) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr || key == nullptr || id == nullptr) return nullptr;

    try {
        const std::string text =
            handle->engine.playerContent(key, flag != nullptr ? flag : "", id,
                                         splitVipFlags(vip_flags));
        if (text.empty()) return fail(handle, handle->engine.lastError().empty()
                                               ? "playerContent 返回空"
                                               : handle->engine.lastError().c_str());
        return copyResult(handle, text);
    } catch (const std::exception& exception) {
        return fail(handle, exception.what());
    } catch (...) {
        return fail(handle, "未知异常");
    }
}

int TVBOX_CALL tvbox_proxy(void* engine, const char* key, const char* params_json,
                          tvbox_proxy_response* response) {
    return callProxy(engine, key, params_json, response, false);
}

int TVBOX_CALL tvbox_playback_proxy(void* engine, const char* key, const char* params_json,
                                   tvbox_proxy_response* response) {
    return callProxy(engine, key, params_json, response, true);
}

// ============================================================================
// 诊断
// ============================================================================

const char* TVBOX_CALL tvbox_last_error(void* engine) {
    ApiHandle* handle = toHandle(engine);
    if (handle == nullptr) return "engine 句柄无效";

    return handle->error.c_str();
}
