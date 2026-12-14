<div align="center">

# TVBoxCore

### 原生 Windows 媒体源运行库

宿主通过稳定的 C API 调用 DLL，原生执行 CMS 与 JAR/DEX Spider。

[![Build Windows x64](https://github.com/GodBeast666/TVBoxCore/actions/workflows/build-windows.yml/badge.svg)](https://github.com/GodBeast666/TVBoxCore/actions/workflows/build-windows.yml)
![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?logo=windows&logoColor=white)
![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-3.15%2B-064F8C?logo=cmake&logoColor=white)
![API](https://img.shields.io/badge/C%20API-v1-6C5CE7)
![License](https://img.shields.io/badge/license-Apache--2.0-3DA639?logo=apache&logoColor=white)

**🧩 原生 DEX 执行　·　📦 单 DLL 交付　·　🔌 稳定 C API　·　⚡ 体积效率优先**

</div>

项目坚持三个原则：**单 DLL、体积效率优先、核心功能原生实现**。生产路径不启动 JVM/JRE，不依赖分析工具，也不把核心解析逻辑放在工具侧。默认 Windows 构建使用 WinHTTP 和 Windows 系统组件；发布脚本会检查 DLL 导入表。

## 当前支持范围

| 配置类型 | 当前行为 |
| --- | --- |
| `0`、`1`、`4` | CMS HTTP JSON/XML 源 |
| `3` | JAR/DEX Spider，由 DLL 内的 DEX 解释器执行 |
| `2` | Android 专属源，跳过 |
| `5` | Kazumi 规则源，暂不支持 |
| 其他 | 未知类型，跳过 |

配置文件可包含多种源；单独的 `tvbox_load_source` 用于加载 JAR/DEX Spider。JS、Python helper 接口或构建选项不代表 TVBox 配置中的 JS/Python 源已受支持。

## Windows x64 构建

### 一键构建、回归与发布

在具备 PowerShell、CMake、Ninja 或 MinGW Makefiles，以及 LLVM-MinGW Clang 工具链的 Windows 环境运行：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_dll.ps1
```

脚本配置并构建默认 WinHTTP 变体、运行 CTest、检查 DLL 的系统导入与 `tvbox_*` 导出，再将 `TVBoxCore.dll` 和第三方声明复制到 `build/oneclick-release/bin/`。首次构建需要联网获取 CMake 固定版本的源码依赖。`build/` 是生成目录，不属于源码交付。

`scripts/build_dll.ps1` 将参数传给 `scripts/build_regression.ps1`。后者支持 `-CoreOnly`、`-HttpBackend winhttp|curl`、`-BuildRoot`、`-PublishDir` 和 `-SkipTests`；跳过测试时只能使用 `-CoreOnly`，不会发布。

### Visual Studio

GitHub Actions 使用 Visual Studio 2022 x64 构建 WinHTTP 变体并运行 `cmake --install`，产出 DLL、静态导入库和公共头文件。该工作流不等同于上面的一键 CTest 与发布校验流程。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DTVBOX_HTTP_BACKEND=winhttp
cmake --build build --config Release --target TVBoxCore --parallel
cmake --install build --config Release --prefix staging
```

完整配置、依赖和变体说明见[构建指南](docs/build.md)。

## 宿主接入

公共 ABI 定义在 [`include/tvbox_core.h`](include/tvbox_core.h)。将头文件和 DLL 提供给宿主，按 `cdecl`、UTF-8 字符串调用。典型流程是：

1. 调用 `tvbox_create()` 创建独立引擎。
2. 按需调用 `tvbox_set_cache_dir()`、`tvbox_set_option()` 和 `tvbox_set_cloud_cookies()`。
3. 调用 `tvbox_load_config()`、`tvbox_load_config_url()` 或 `tvbox_load_source()` 加载源。
4. 调用首页、分类、搜索、详情及播放接口；失败后立即读取 `tvbox_last_error()`。
5. 使用完毕后调用 `tvbox_destroy()`。

同一 engine 句柄须串行调用；不同句柄可并发使用。`const char*` 返回值由 DLL 持有，调用同类接口或再次调用 `tvbox_*` 后可能失效，宿主若需保留必须立即复制。所有字符串均为 UTF-8。ABI、返回值和接口示例见 [C API 参考](docs/api.md)。

## 文档

- [C API 参考与宿主接入示例](docs/api.md)
- [架构与支持边界](docs/architecture.md)
- [构建、依赖与构建变体](docs/build.md)
- [Spider 行为契约与 DEX 兼容范围](docs/spider-compatibility.md)
- [分析工具与回归方法](docs/testing-tools.md)
- [开发约定](AGENTS.md)
- [第三方组件与许可声明](THIRD-PARTY-NOTICES.md)

## 报告兼容问题

请提供 DLL 版本或哈希、源类型、Spider 类名、JAR 的 SHA-256、失败阶段、最小复现参数和 `tvbox_last_error()`。提交前移除 Cookie、令牌、签名 URL、个人路径及私有配置。
