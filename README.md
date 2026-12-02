# TVBoxCore

纯 C++17 实现的 TVBox 源解析库，内置 Dalvik 字节码解释器，**不依赖 JVM**。
编译产物是一个 Windows 64 位 DLL，供壳软件通过 C 接口调用。

## 它解决什么问题

TVBox 的"Spider 源"本质是编译成 `classes.dex` 的 Java 代码。要在原生程序里跑起来，
传统做法是塞一个 Android Runtime，代价是几十 MB 和复杂的部署。TVBoxCore 换成自己实现：

- 直接解析 `jar` 里的 `classes.dex`（内置 ZIP/DEFLATE 读取，Spider GZIP 输出使用静态链接的 zlib）
- 用栈机解释执行 Dalvik 字节码
- 用 C++ 实现了一套精简的 Java 运行时（String / StringBuilder / List / Map / JSON / Regex）
- 对宿主导出稳定的 C API
- 支持通过同目录 `payload-dex/<原始JAR SHA-256>.jar` 合并加固 Spider 的解包 DEX

## 当前状态

| 模块 | 状态 | 说明 |
|------|------|------|
| dex | ✅ | DEX 解析、指令表全覆盖、JAR 读取、DEFLATE 解压 |
| interpreter | ✅ | 全指令集解释执行，含 invoke 分派、异常表、静态字段 |
| runtime | ✅ | java.lang / java.util / org.json / java.util.regex 常用方法 |
| spider | ✅ | Spider 定位、实例化、homeContent 等业务方法转发 |
| http | ✅ | Windows 默认 WinHTTP，可选 libcurl |
| json | ✅ | 解析与序列化，支持路径取值 |
| utils | ✅ | 日志、字符串、文件、内存池、解压 |
| core | ✅ | Engine 与导出 C API |
| python | ⚠️ | 可选编译项，默认关闭 |

## 快速开始

```cpp
#include <tvbox_core.h>

void* engine = tvbox_create();

// 方式一：从配置 URL 加载
tvbox_load_config_url(engine, "http://example.com/config.json");

// 方式二：直接加载单个源
tvbox_load_source(engine, "demo", "示例源", "spider.jar", "");

const char* home = tvbox_home_content(engine, "demo", 1);   // 返回 JSON
const char* play = tvbox_player_content(engine, "demo", "flag", "id");

tvbox_destroy(engine);
```

构建与依赖见 [docs/BUILDING.md](docs/BUILDING.md)，接口说明见 [docs/API_REFERENCE.md](docs/API_REFERENCE.md)。

## 已知限制

- 只支持**单 dex**：多 dex 的 jar 会选用包含 Spider 类的那个 dex，跨 dex 引用无法解析
- 网络能力取决于 Spider 的实现方式：直接依赖 `okhttp`/`OkHttp` 等 Android 库的源无法运行，
  这类调用会走"未实现的内置方法"分支返回默认值
- 不支持多线程并发调用同一个 Engine 实例
- 异常处理支持 try/catch，但不支持 finally 的完整语义

## 目录结构

```
src/
├── core/           # Engine 与导出 C API
├── dex/            # DEX 解析、指令表、JAR 读取
├── interpreter/    # 字节码解释器、栈机、对象堆、Value
├── runtime/        # 精简 Java 类库（内置方法）
├── spider/         # Spider 接口、上下文、加载器
├── http/           # WinHTTP 和 libcurl 后端
├── json/           # JSON 解析与构造
├── utils/          # 日志、字符串、文件、内存池、DEFLATE
├── platform/       # Windows 平台层与 DLL 入口
└── python/         # 可选 Python 集成
```
