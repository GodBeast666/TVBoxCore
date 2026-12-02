# C API 参考

所有公开接口声明在可供 C 和 C++ 使用的 `include/tvbox_core.h`。
字符串一律 UTF-8；返回 `const char*` 的内容由引擎内部缓冲持有，
**下一次调用同类函数后即失效**，需要长期保存请自行拷贝。

## 基础信息

```c
const char* tvbox_version(void);      // "1.0.0"
int         tvbox_api_version(void);  // 1
```

## 生命周期

```c
void* tvbox_create(void);             // 失败返回 NULL
void  tvbox_destroy(void* engine);
```

## 配置

```c
int tvbox_set_option(void* engine, const char* name, const char* value);
```

支持的选项：

| 名称 | 取值 | 说明 |
|------|------|------|
| `log_level` | trace/debug/info/warn/error/off | 默认 error |
| `log_file` | 文件路径 | 日志写入文件 |
| `cache_dir` | 目录 | 下载的 jar 缓存目录 |
| `timeout_ms` | 整数 | 网络超时，默认 15000 |
| `verify_ssl` | "0"/"1" | 是否校验证书，默认 0（TVBox 源常用自签证书） |
| `user_agent` | 字符串 | 默认 UA |

## 加载源

```c
// 从 TVBox 配置 JSON 批量加载 type=3 的源
int tvbox_load_config(void* engine, const char* config_json);

// 从配置 URL 下载并加载（http/https，自动去掉 UTF-8 BOM）
int tvbox_load_config_url(void* engine, const char* config_url);

// 单独加载：jar_path 可为本地路径或 http(s) 地址（会自动下载并缓存）
int tvbox_load_source(void* engine, const char* key, const char* name,
                      const char* jar_path, const char* ext);

int         tvbox_unload_source(void* engine, const char* key);
const char* tvbox_source_keys(void* engine);      // 逗号分隔
```

返回 0 表示成功。

## Spider 业务

```c
const char* tvbox_home_content(void* engine, const char* key, int filter);
const char* tvbox_home_batch(void* engine, const char* keys_json, int filter);
const char* tvbox_home_video_content(void* engine, const char* key);
const char* tvbox_live_content(void* engine, const char* key, const char* url);
const char* tvbox_category_content(void* engine, const char* key, const char* tid,
                                   const char* page, int filter, const char* extend_json);
const char* tvbox_detail_content(void* engine, const char* key, const char* ids);
const char* tvbox_search_content(void* engine, const char* key, const char* keyword, int quick);
const char* tvbox_search_content_ex(void* engine, const char* key, const char* keyword,
                                    int quick, const char* page);
const char* tvbox_player_content(void* engine, const char* key, const char* flag, const char* id);
const char* tvbox_player_content_ex(void* engine, const char* key, const char* flag,
                                    const char* id, const char* vip_flags);
```

`ids` 为逗号分隔的 vod_id 列表。业务接口返回 Spider 产出的原文，失败返回 `NULL`。

- `tvbox_home_batch` 并行加载多个已加载源的首页。例如，先调用 `tvbox_set_search_concurrency(engine, 8)`，再调用 `tvbox_home_batch(engine, "[\"a\",\"b\"]", 1)`。批量首页和批量搜索共用同一引擎的 1–20 线程设置，默认 20。
- 批量首页按源 key 首次出现的顺序返回 `[{"key":...,"data":...,"error":...}]`，每个 key 只执行一次。成功时 `data` 是首页原文，`error` 为 `null`。单个源失败时 `data` 为 `null`，错误写入该项的 `error`。空 key 数组返回 `[]`，参数错误通过 `tvbox_last_error` 获取。
- `tvbox_home_video_content` 返回首页推荐列表 JSON。按 MisaTV 的调用顺序，宿主在 `tvbox_home_content` 的列表为空时调用它，原首页分类仍由宿主保留。
- `tvbox_live_content` 返回直播订阅原文，例如 M3U，保留换行。`url == NULL` 等同于传入空字符串。
- 这两个接口面向 JAR Spider。返回非空指针指向的空字符串表示调用成功但没有内容。缺失方法、Spider 异常或源不支持时返回 `NULL`，可调用 `tvbox_last_error` 读取诊断。

- `tvbox_search_content_ex` 接收字符串页码。`page == NULL` 时使用 `"1"`，空字符串原样传入。优先调用三参搜索，旧 Spider 仍使用两参搜索。`quick` 保持既有语义，非零时传入 `true`。复现 MisaTV JVM 桥的搜索调用时传 `0`。
- `tvbox_player_content_ex` 按逗号拆分 `vip_flags`，移除每项首尾至 U+0020 的字符，跳过空项，保留顺序和重复值。`NULL` 和空字符串都对应空列表。
- 两个旧入口分别使用第一页和空 VIP 列表。新增参数仅供 JAR Spider 使用。宿主动态加载较早的 DLL 时，可通过导出符号探测两个新增入口。

## JAR Spider 播放代理

`tvbox_proxy` 调用已加载 Spider 的 `proxy(Map)`。当 JAR 未包含桌面 Spider 基类实现且实例继承该基类时，按 MisaTV 的桌面桩调用 `proxyLocal(Map)`。
`tvbox_playback_proxy` 调用该源 JAR 内的静态 `com.github.catvod.spider.Proxy.proxy(Map)`。播放和代理请求应使用同一引擎和源 key，以共享 Spider 的状态。

两个入口都接收已完成 URL 解码的 JSON 对象。字符串、数字和布尔值传入 Java 字符串，JSON `null` 传入 Java `null`。空字符串或空指针使用空参数表。

- 返回 `0` 且 `status_code == 0` 表示 Spider 返回 `null`。正常 HTTP 响应包括状态、MIME、可选的第 4 项响应头和正文。
- 正文支持 `ByteArrayInputStream` 及 HTTP(S) `URL.openStream()` 返回的缓冲流。代理消耗剩余字节，宿主按 `body_size` 读取，可以含 `00`。正文为空时 `body == NULL`。
- 响应指针有效期到同引擎下一次调用任一代理入口或销毁引擎。失败时输出结构清零，通过 `tvbox_last_error` 读取原因。所需结构与声明见 `include/tvbox_core.h`。
- HTTP 监听、按 URL 路由和写回响应由宿主负责。宿主如需兼容旧 DLL，可探测这两个导出符号。

## 诊断

```c
const char* tvbox_last_error(void* engine);   // 无错误返回空串
```
