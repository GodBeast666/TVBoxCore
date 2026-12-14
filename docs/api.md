# C API 参考

规范以 [`include/tvbox_core.h`](../include/tvbox_core.h) 为准。本页解释常见接入流程和跨接口约定；新增或变更导出接口时，必须同步更新头文件和本页。

## ABI 约定

- Windows 导出调用约定为 `__cdecl`；非 Windows 构建使用默认 C 调用约定。
- 所有文本输入和输出均为 UTF-8。接口本身不接收宽字符字符串。
- 创建引擎后，同一 engine 句柄的调用必须串行；不同句柄可以并行。
- DLL 拥有 `const char*` 返回内容。通常它只在下一次相关调用或再次调用 `tvbox_*` 前有效；需要保留时应立即复制。
- `int` 状态接口通常以 `0` 表示成功，非零表示失败。具体例外和枚举见各声明注释。
- 失败后尽快读取 `tvbox_last_error(engine)`；某些无 engine 的计算函数返回自身的错误码。

## 最小宿主流程

```c
#include "tvbox_core.h"
#include <stdio.h>

int main(void) {
    void *engine = tvbox_create();
    if (!engine) return 1;

    if (tvbox_load_config_url(engine, "https://example.invalid/tvbox.json") != 0) {
        fprintf(stderr, "load failed: %s\n", tvbox_last_error(engine));
        tvbox_destroy(engine);
        return 2;
    }

    const char *keys = tvbox_source_keys(engine);
    if (keys) {
        /* Copy keys before making another tvbox_* call if they must be retained. */
        puts(keys);
    }

    tvbox_destroy(engine);
    return 0;
}
```

将 `example.invalid` 替换为宿主可信的配置地址。配置可用 `tvbox_load_config` 从 JSON 文本载入，或用 `tvbox_load_config_url` 下载；`tvbox_load_source` 单独载入 JAR/DEX Spider。

## 接口分组

| 分组 | 接口 |
| --- | --- |
| 版本与生命周期 | `tvbox_version`、`tvbox_api_version`、`tvbox_create`、`tvbox_destroy` |
| 配置与源管理 | `tvbox_set_option`、`tvbox_set_cache_dir`、`tvbox_get_cache_dir`、`tvbox_set_cloud_cookies`、`tvbox_load_config`、`tvbox_load_config_url`、`tvbox_load_source`、`tvbox_unload_source`、`tvbox_source_keys` |
| Spider 内容 | `tvbox_home_content`、`tvbox_home_batch`、`tvbox_home_video_content`、`tvbox_live_content`、`tvbox_category_content`、`tvbox_detail_content`、`tvbox_search_content`、`tvbox_search_content_ex`、`tvbox_search_batch`、`tvbox_action` |
| 播放与交互 | `tvbox_player_content`、`tvbox_player_content_ex`、`tvbox_proxy`、`tvbox_playback_proxy`、`tvbox_manual_video_check`、`tvbox_is_video_format`、`tvbox_set_dialog_handler`、`tvbox_set_thread_dialog_handler` |
| 并发与诊断 | `tvbox_set_search_concurrency`、`tvbox_get_search_concurrency`、`tvbox_last_error` |
| 独立计算 | `tvbox_sha256_batch`、`tvbox_pow_solve` |

参数顺序、结构体布局、空值语义和返回指针有效期均以头文件声明为准。`tvbox_home_batch` 和 `tvbox_search_batch` 对单个源分别保留成功数据或错误；批处理参数/调度错误则整体返回 `NULL`。

## 常用配置项

通过 `tvbox_set_option(engine, name, value)` 设置字符串值。选项完整语义请查头文件中的注释。

| 选项 | 用途 |
| --- | --- |
| `cache_dir` | 与 `tvbox_set_cache_dir` 等效 |
| `timeout_ms`、`user_agent`、`verify_ssl` | 为后续加载源配置网络默认值 |
| `result_cache_ttl_ms` | 设置 JAR Spider 列表/搜索结果缓存时长；0 关闭，最大 3,600,000 ms |
| `android.package_name` | 设置 Spider 看到的 Android 包名 |
| `dns.doh_url` | 为新加载的 Spider 指定 HTTPS DNS 后备地址 |
| `local_proxy_host`、`local_proxy_port` | 声明宿主本地代理地址；由宿主负责服务和端口分派 |
| `local_proxy_probe_port(s)` | 声明需要响应探测的逻辑端口 |
| `media_proxy_port` | 声明宿主播放代理端口，启用对应的媒体路径处理 |
| `same_file_preview` | 启用受限的同集普画回退逻辑 |
| `normalize_catalog_json` | 启用特定格式首页 JSON 的窄范围修复 |
| `public_playback_fallback` | 启用受限的公开播放补充解析 |

这些选项不会把工具侧逻辑移入 DLL：表中列出的核心行为由 DLL 执行。默认值和加载前配置要求可能因选项而异，集成时以头文件注释及实现为准。

## 宿主注意事项

- 代理响应正文可能含 NUL 字节；用 `body_size`，不要把它当作以 NUL 结尾的文本。
- 代理结构体的指针由 DLL 持有，到下一次代理调用或 engine 销毁为止。
- 对话框回调可能并发触发，因此必须线程安全；回调内不得重入同一个 engine。回调及 `user_data` 必须存活到正在处理的对话框结束。
- 网络 Cookie 使用 `tvbox_set_cloud_cookies` 的 JSON 结构；只应提供宿主有权使用的凭据，并避免记录到日志。
- `tvbox_sha256_batch` 输出不可与输入重叠；具体 worker 范围和错误码见头文件。
