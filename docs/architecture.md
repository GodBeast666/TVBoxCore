# 架构与支持边界

## 运行路径

```text
宿主
  └─ 稳定 C ABI（include/tvbox_core.h）
       └─ Engine：配置、源生命周期、选项、缓存和批量调度
            ├─ CMS source：HTTP 请求与 CMS JSON/XML 响应
            └─ Spider source：JAR/ZIP → DEX 索引 → Spider 实例 → DEX 解释器
                 ├─ Java / Android / Spider host API
                 └─ WinHTTP（Windows 默认）或可选静态 curl 后端
```

生产执行路径在 DLL 内实现。测试分析工具只负责准备输入、调用 C API、收集结果及按显式选项抽查媒体；JVM 对照是独立的可选开发流程，不参与 DLL 的源加载或播放。

## 主要模块

| 目录 | 职责 |
| --- | --- |
| `include/` | 宿主可见的 C ABI |
| `src/core/` | engine 生命周期、配置、源管理、缓存和 C API |
| `src/spider/` | Spider 方法分派、CMS 源与播放路径处理 |
| `src/dex/` | JAR/ZIP 读取、DEX 解析、跨 DEX 索引与缓存 |
| `src/interpreter/` | Dalvik 指令执行、对象堆、动态调用和 Java 执行语义 |
| `src/runtime/` | Spider 常用 Java/Android 类库与 host 方法 |
| `src/http/` | WinHTTP/curl 传输、请求响应、Cookie 和相关协议辅助 |
| `src/html/`、`src/json/`、`src/utils/` | 原生 HTML、JSON、字符串、加密和通用设施 |
| `tests/` | C API 探针、DEX/运行时回归和分析工具 |

## 配置源与调用入口

TVBox 配置里的 type `0/1/4` 由 CMS HTTP 实现加载；type `3` 进入 JAR/DEX Spider 路径。type `2` Android 专属源、type `5` Kazumi 源及未知类型当前会被跳过。虽然代码存在可选 JS helper 和 Python bridge 的编译选项，这不表示配置中的 JS/Python 源适配已完成；默认交付构建关闭这两个选项。

Spider 加载大致经过载体读取、DEX 索引、入口类选择、host 准备、类初始化、实例构造和 `init(ext)`。未提供类名提示时，loader 从 DEX 类中选择候选 Spider。具体方法签名按 Spider 契约解析，缺少方法、执行错误和有效空结果应分别处理。

## 并发、缓存与所有权

- 同一 engine 句柄由宿主串行调用；不同 engine 可并发。批量首页/搜索在 engine 内使用可配置的 1–20 并发数。
- 每个源拥有独立 HTTP client，避免 Cookie 状态跨源共享。
- 缓存目录可由宿主指定；默认 Windows 路径为 `%LOCALAPPDATA%\TVboxCore`。
- Spider 列表/搜索结果缓存默认 60 秒，可由 `result_cache_ttl_ms` 设为 0（关闭）到 3,600,000 毫秒。
- DLL 返回的字符串由内部缓冲持有，不是调用方所有。按头文件约定，在下一次相关调用之前复制需要长期保存的数据。

## 交付边界

默认 Windows 交付使用系统 WinHTTP。发布脚本检查核心 DLL 的导入项只包含允许的 Windows 系统组件和 CRT API-set，并检查 C API 导出。第三方静态库会增加 DLL 文件体积，但不会因此产生相应的第三方运行时 DLL。

显式配置 `TVBOX_UNICORN_ROOT` 会启用 ARM64 JNI 辅助变体，并部署独立的 `unicorn.dll`；这不是默认单 DLL 交付配置。`TVBOX_ENABLE_PYTHON`、`TVBOX_ENABLE_JSAPI` 也会引入额外构建/运行依赖，不属于默认发布构建。

可选 curl 后端把 libcurl、OpenSSL 和 CA bundle 纳入构建。其 TLS 信任库和网络行为与 WinHTTP 不完全相同，详情见[构建指南](build.md)和[第三方声明](../THIRD-PARTY-NOTICES.md)。
