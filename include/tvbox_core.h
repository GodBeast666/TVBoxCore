#pragma once

#include <stddef.h>

#define TVBOX_CORE_VERSION "1.0.0"
#define TVBOX_CORE_API_VERSION 1

// ============================================================================
// TVBoxCore C 接口（供壳软件通过 DLL 调用）
//
// 约定：
//   1. 接受 engine 的函数需要有效的 engine 句柄
//   2. 返回 const char* 的函数：内容由引擎内部缓冲持有，
//      下一次调用同类函数或再次调用 tvbox_* 前有效，切勿长期保存
//   3. 返回 int 的函数：0 = 成功，非 0 = 失败（可调用 tvbox_last_error 获取详情）
//   4. 所有字符串均为 UTF-8
//   5. 调用方需串行操作同一 engine 句柄。不同 engine 句柄可并发使用。
// ============================================================================

#if defined(_WIN32) || defined(_WIN64)
    #if defined(TVBOX_STATIC)
        #define TVBOX_API          // 静态链接：不加 dllimport/dllexport
    #elif defined(TVBOX_EXPORTS)
        #define TVBOX_API __declspec(dllexport)
    #else
        #define TVBOX_API __declspec(dllimport)
    #endif
    #define TVBOX_CALL __cdecl
#else
    #define TVBOX_API __attribute__((visibility("default")))
    #define TVBOX_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---------------- 基础信息 ----------------

TVBOX_API const char* TVBOX_CALL tvbox_version(void);
TVBOX_API int TVBOX_CALL tvbox_api_version(void);

typedef struct tvbox_byte_span {
    const void* data;
    size_t size;
} tvbox_byte_span;

#define TVBOX_SHA256_DIGEST_SIZE 32
#define TVBOX_MAX_HASH_WORKERS 20
#define TVBOX_POW_DIGEST_SIZE 32
#define TVBOX_MAX_POW_WORKERS 32

// Compute one SHA-256 digest per input, in input order, using 1 to 20 workers.
// NULL span data is valid for an empty input. A zero count requires no buffers.
// Output must not overlap the input spans or their data. Buffer sizes are in bytes.
// Returns 0 on success, -1 for invalid arguments, -2 for execution failure.
// On execution failure the output may be partially written. No engine is needed.
TVBOX_API int TVBOX_CALL tvbox_sha256_batch(const tvbox_byte_span* inputs, size_t count,
    unsigned char* output, size_t output_size, int workers);

// Search nonce in [start_nonce, end_nonce) for SHA-256(prefix + decimal nonce)
// equal to target_digest. Returns 0 when found, 1 when the range has no match,
// -1 for invalid arguments, and -2 for an execution failure. The first matching
// nonce is written to nonce_out. No engine is needed.
TVBOX_API int TVBOX_CALL tvbox_pow_solve(const char* prefix,
    const unsigned char* target_digest, size_t target_size,
    unsigned long long start_nonce, unsigned long long end_nonce,
    int workers, unsigned long long* nonce_out);

// ---------------- 生命周期 ----------------

// 创建引擎，失败返回 NULL
TVBOX_API void* TVBOX_CALL tvbox_create(void);

// 销毁引擎（内部会释放全部已加载的源）
TVBOX_API void TVBOX_CALL tvbox_destroy(void* engine);

// ---------------- 配置 ----------------

// 设置全局选项，见 Engine::setOption 的说明。
// cache_dir 与 tvbox_set_cache_dir 等效。
// android.package_name 控制 Android Context.getPackageName() 的返回值。
// dns.doh_url 为给新加载 Spider 启用的 SafeDNS HTTPS 后备解析器，默认为空。
// normalize_catalog_json 在加载前设为 1，允许移除完整首页分类对象后的单个多余右花括号。
// 默认 0。修复后的结果带 tvbox_catalog_repair 字段，原始内容不进入日志。
// public_playback_fallback 在加载前设为 1，允许本机播放服务连接超时后按最近详情匿名解析。
// 默认 0 保留 Spider 原始行为。补充成功时 JSON 含 tvbox_resolver 和 tvbox_original_error。
// result_cache_ttl_ms 设置每个 JAR Spider 的列表与搜索缓存寿命（默认 60000，0 禁用，最大 3600000）。
// 每次设置都会清空当前引擎的结果缓存，可在宿主切换账号或手动刷新时调用。
// local_proxy_host / local_proxy_port 声明宿主自己的本地代理，地址和端口都由宿主决定，
// 引擎不假定任何默认值。两者都配置后，SpiderApi.getAddress/getPort 返回该地址端口。
// 此配置不限制 Spider 访问其他本机端口。WinHTTP 对 127.0.0.1、localhost 和 ::1
// 的回环请求最多等待 500 ms 建连，已连接服务的读写仍使用各自的超时设置。
// local_proxy_probe_port 为可选逻辑端口，只响应 Spider 的 GET /proxy?do=ck 探测。
// local_proxy_probe_ports 接受逗号分隔的逻辑端口，替换单端口或此前的列表；空字符串清除。
// media_proxy_port 在加载前设为宿主 127.0.0.1 播放代理端口，启用原画容器前缀检查。
// 命中时宿主将 /proxy 查询参数和 Range 传给 tvbox_playback_proxy。仅支持单区间。
// bytes=start-end 和 bytes=-count 最多 8 MiB。bytes=start- 每次最多返回 256 KiB，
// 宿主按响应 Content-Range 末字节加一续读。每源仅保留最近一次播放映射，
// 空地址不替换正在使用的映射，默认 0 禁用。
// 宿主负责分派该端口上的播放代理 URL。设为 0 禁用，不影响实际回环连接端口。
TVBOX_API int TVBOX_CALL tvbox_set_option(void* engine, const char* name, const char* value);

// Optional WinHTTP cookie jar for supported cloud providers. Set before loading sources.
// JSON array of {name, value, domain, path, expires}; expires is Unix seconds or -1.
// A leading dot on domain allows subdomains. HTTPS only. NULL/[] clears the jar.
TVBOX_API int TVBOX_CALL tvbox_set_cloud_cookies(void* engine, const char* cookies_json);

// Windows 默认根目录为 %LOCALAPPDATA%\TVboxCore。加载源前传入 UTF-8 路径，NULL 或空串恢复默认。
// 目录按需创建。设置对后续加载生效。失败时保留原设置，详情由 tvbox_last_error 返回。
TVBOX_API int TVBOX_CALL tvbox_set_cache_dir(void* engine, const char* path);
TVBOX_API const char* TVBOX_CALL tvbox_get_cache_dir(void* engine);

// 从 TVBox 配置 JSON 批量加载 type=3 的源
TVBOX_API int TVBOX_CALL tvbox_load_config(void* engine, const char* config_json);

// 从配置 URL 下载并加载（http/https）
TVBOX_API int TVBOX_CALL tvbox_load_config_url(void* engine, const char* config_url);

// 单独加载一个源
TVBOX_API int TVBOX_CALL tvbox_load_source(void* engine, const char* key, const char* name,
                                           const char* jar_path, const char* ext);

TVBOX_API int TVBOX_CALL tvbox_unload_source(void* engine, const char* key);

// 已加载源的 key 列表（逗号分隔）
TVBOX_API const char* TVBOX_CALL tvbox_source_keys(void* engine);

// ---------------- Spider 业务 ----------------

// 首页内容，返回 JSON
TVBOX_API const char* TVBOX_CALL tvbox_home_content(void* engine, const char* key, int filter);

// 并行调用已加载源的 homeContent。并发数由 tvbox_set_search_concurrency 设置。
// keys_json 是源 key 的 JSON 数组。同一 key 只执行一次，结果按首次出现的顺序排列。
// 返回 [{"key":...,"data":...,"error":...}]。data 为 Spider 原文，逐源失败时为 null。
// 参数或批处理失败返回 NULL，详情见 tvbox_last_error。
TVBOX_API const char* TVBOX_CALL tvbox_home_batch(void* engine, const char* keys_json, int filter);

// JAR Spider 首页推荐，返回 JSON。空字符串表示调用成功但无内容，NULL 表示失败
TVBOX_API const char* TVBOX_CALL tvbox_home_video_content(void* engine, const char* key);

// JAR Spider 直播订阅原文（如 M3U）；url 为 NULL 时传入空字符串
// 空字符串表示调用成功但无内容，NULL 表示失败
TVBOX_API const char* TVBOX_CALL tvbox_live_content(void* engine, const char* key,
                                                    const char* url);

// 执行 JAR Spider 的交互动作。action 为 NULL 时传入空串。
// Spider 默认不处理动作，返回空串。调用失败返回 NULL。
TVBOX_API const char* TVBOX_CALL tvbox_action(void* engine, const char* key, const char* action);

// 同步呈现 Spider 的 JSON 对话框。spec_json 是表单定义，feedback_json 是上次提交的
// 校验结果，首次调用为 NULL。回调把 {"button":...,"values":{...}} 写入 action_json，
// 并返回 UTF-8 字节数。返回 0 表示取消，负值表示失败。capacity 是输出缓冲容量。
// 宿主负责呈现表单并按 spec 检查字段。Java 校验未关闭对话框时，引擎将结果作为 feedback 传回。
// 回调可在多个线程上触发，须线程安全，且不得重入同一 engine。
// 传 NULL 解除注册。宿主须为正在处理的对话框保留回调和 user_data，直至对话框结束。
typedef int (TVBOX_CALL *tvbox_dialog_handler)(void* user_data, const char* key,
    const char* spec_json, const char* feedback_json, char* action_json, size_t capacity);
TVBOX_API int TVBOX_CALL tvbox_set_dialog_handler(void* engine, tvbox_dialog_handler handler,
                                                  void* user_data);
// Like tvbox_set_dialog_handler, with dismissal on threads other than the registering thread.
TVBOX_API int TVBOX_CALL tvbox_set_thread_dialog_handler(void* engine, tvbox_dialog_handler handler,
                                                         void* user_data);

// 视频检测返回 1 或 0。Spider 未重写时返回 0。调用失败返回 -1。
TVBOX_API int TVBOX_CALL tvbox_manual_video_check(void* engine, const char* key);
TVBOX_API int TVBOX_CALL tvbox_is_video_format(void* engine, const char* key, const char* url);

// 分类内容；extend_json 可为 NULL
TVBOX_API const char* TVBOX_CALL tvbox_category_content(void* engine, const char* key,
                                                        const char* tid, const char* page,
                                                        int filter, const char* extend_json);

// 详情；ids 为逗号分隔的 vod_id 列表
TVBOX_API const char* TVBOX_CALL tvbox_detail_content(void* engine, const char* key,
                                                      const char* ids);

// 搜索
TVBOX_API const char* TVBOX_CALL tvbox_search_content(void* engine, const char* key,
                                                      const char* keyword, int quick);

// JAR Spider 分页搜索；page 为 NULL 时使用 "1"，两参 Spider 使用自身的默认页
TVBOX_API const char* TVBOX_CALL tvbox_search_content_ex(void* engine, const char* key,
                                                         const char* keyword, int quick,
                                                         const char* page);

#define TVBOX_DEFAULT_SEARCH_CONCURRENCY 20
#define TVBOX_MAX_SEARCH_CONCURRENCY 20

// 设置或读取该引擎的批量搜索与批量首页并发数，范围 1 至 20。读到 0 表示句柄无效。
TVBOX_API int TVBOX_CALL tvbox_set_search_concurrency(void* engine, int workers);
TVBOX_API int TVBOX_CALL tvbox_get_search_concurrency(void* engine);

// keys_json 是已加载源的 key 数组，同一 key 只执行一次。page 为 NULL 时使用 "1"。
// 返回按首次出现顺序排列的 [{"key":...,"data":...,"error":...}]。
// data 为 Spider 原始字符串，源失败时为 null，同时 error 给出原因。
// 参数或批处理失败返回 NULL，详情见 tvbox_last_error。
TVBOX_API const char* TVBOX_CALL tvbox_search_batch(void* engine, const char* keys_json,
                                                   const char* keyword, int quick, const char* page);

// 播放地址解析
TVBOX_API const char* TVBOX_CALL tvbox_player_content(void* engine, const char* key,
                                                      const char* flag, const char* id);

// JAR Spider 播放解析；vip_flags 为逗号分隔的标记，NULL 表示空列表
TVBOX_API const char* TVBOX_CALL tvbox_player_content_ex(void* engine, const char* key,
                                                         const char* flag, const char* id,
                                                         const char* vip_flags);

typedef struct tvbox_proxy_response {
    int status_code;              // 0 表示 Spider 返回 null
    const char* content_type;
    const char* headers_json;     // JSON 对象，头名称和头值均为字符串
    const unsigned char* body;
    size_t body_size;
} tvbox_proxy_response;

// params_json 为已解码参数的 JSON 对象，NULL 或空串相当于 {}。
// response 由调用方提供，字段指针由 DLL 持有，直到下一次代理调用或销毁引擎。
// 返回 0 表示调用成功，非零时 response 清零，详情见 tvbox_last_error。
// 转发 Spider.proxyUrl 的请求时保留 URL 参数，引擎会消耗保留参数 __tvbox_spider_proxy=1。
TVBOX_API int TVBOX_CALL tvbox_proxy(void* engine, const char* key, const char* params_json,
                                     tvbox_proxy_response* response);
TVBOX_API int TVBOX_CALL tvbox_playback_proxy(void* engine, const char* key, const char* params_json,
                                              tvbox_proxy_response* response);

// ---------------- 诊断 ----------------

// 最近一次错误信息（无错误返回空串）
TVBOX_API const char* TVBOX_CALL tvbox_last_error(void* engine);

#ifdef __cplusplus
} // extern "C"
#endif
