# Spider 行为契约与 DEX 兼容范围

本文说明 TVBoxCore 当前实现遵循的调用形态和如何描述兼容性。Spider 行为以 JAR/DEX 中的方法为准；TVBoxCore 在原生解释器中执行，不承诺覆盖完整 Android/JVM API。

## 加载顺序

JAR/ZIP 作为 DEX 容器读取，随后建立类/方法索引并选择 Spider 入口。可用源配置中的类提示约束入口；未指定时由 loader 在具体 DEX 类中选择候选。执行阶段包括 host 初始化、类静态初始化、构造、`init(ext)` 和后续业务调用。DEX Bundle 支持多 DEX 索引，类与方法可跨 DEX 查找。

排查时应先记录最早失败阶段：容器读取、DEX 解析、入口类选择、host/类初始化、构造、`init`，再到具体业务方法。初始化错误不能记成首页/分类空结果；合法空字符串也不等同于异常。

## 业务方法形态

实现通过反射式签名解析调用可用的 Spider 方法。常见 TVBox Spider 方法包括：

| 阶段 | 常见语义 |
| --- | --- |
| `homeContent(boolean)` | 首页分类与条目 |
| `homeVideoContent()` | 首页推荐 |
| `categoryContent(tid, page, filter, extend)` | 分类分页与筛选 |
| `detailContent(ids)` | 条目详情及播放线路/ID |
| `searchContent(keyword, quick)` | 旧式搜索入口 |
| `searchContent(keyword, quick, page)` | 分页搜索入口 |
| `playerContent(flag, id, vipFlags)` | 播放参数解析 |
| proxy/live/action/视频检测方法 | 按 Spider 实际声明及支持情况调用 |

真实 descriptor、参数对象和 fallback 顺序以 `src/spider/spider_interface.cpp` 及 runtime 调用解析为准。建议用本地最小样本锁定参数顺序、默认值、返回值类型和异常。

## 宿主 API 与限制

`src/runtime/`、`src/interpreter/` 提供 Spider 运行常见的 Java、Android、集合、网络、JSON、正则、加密和线程行为。它们是面向已测试 Spider 的兼容层，不等同于完整 Android Framework、完整 JVM 或完整 Rhino。

未实现的方法、DEX 指令或外部系统能力应明确报错，不能将 Windows shell、Java 子进程或分析工具作为静默 fallback。扩展兼容性时应先用样本确定调用链，再补通用运行时语义，并保留最小复现。

可选 `TVBOX_UNICORN_ROOT` 变体会启用额外的 ARM64 JNI 执行路径并依赖 `unicorn.dll`，不属于默认发布目标。默认生产配置的原生实现不依赖该组件。

## 兼容问题最小报告

记录以下信息，且对凭据、签名和私有 URL 脱敏：

1. DLL 版本/哈希、HTTP 后端、配置源类型。
2. JAR SHA-256、Spider 类名和 `ext` 的脱敏形式。
3. 首个失败阶段、方法名/descriptor、DEX 文件及指令位置（若日志可得）。
4. 固定输入、预期与实际返回值类型/JSON，以及 `tvbox_last_error`。
5. 最小可复现 fixture；跨 DEX、动态调用、线程或 JNI 改动应使用能命中相应路径的样本。

## 建议的逐级对照

固定同一 JAR 哈希和调用参数，分别比较加载/初始化、首页、分类、搜索、详情和播放。分类必须实际调用 `categoryContent`；首页分类清单不算分类通过。播放测试使用详情返回的真实线路标记与播放 ID。JSON 按字段和值类型比较；播放另外记录请求头和媒体路径，并将临时签名/CDN 差异单独注明。
