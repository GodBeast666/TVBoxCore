# Windows 构建指南

## 默认交付构建

默认使用 LLVM-MinGW Clang、Windows x64、WinHTTP 后端。入口脚本会配置 Release、关闭可选 Python/JSAPI/Unicorn、构建 DLL 和回归探针，再按流程运行 CTest、检查导入/导出并发布 DLL 与第三方声明。

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_dll.ps1
```

输出位于 `build/` 下；默认发布目录为 `build/oneclick-release/bin/`。`build_dll.ps1` 是薄入口，具体行为由 `build_regression.ps1` 实现。可选参数：

| 参数 | 用途 |
| --- | --- |
| `-CoreOnly` | 构建与校验，但不复制到发布目录 |
| `-HttpBackend winhttp\|curl` | 选择传输后端；默认 `winhttp` |
| `-BuildRoot <路径>` | 覆盖构建目录 |
| `-PublishDir <路径>` | 覆盖发布目录 |
| `-SkipTests` | 跳过回归；必须同时指定 `-CoreOnly`，不会发布 |

首次构建需联网获取 CMake 固定版本的 zlib、LibTomMath、Nayuki QR encoder 和 Lexbor 源码。构建产物、下载缓存和生成文件都保存在 `build/` 中，不应作为源码提交。

## Visual Studio 构建

仓库 GitHub Actions 使用 Visual Studio 2022 x64 构建默认 WinHTTP DLL，执行安装步骤并上传 SDK 文件。此流程用于验证 MSVC 构建；它不运行一键脚本中的 CTest 和 LLVM-MinGW 导入表验收。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DTVBOX_HTTP_BACKEND=winhttp
cmake --build build --config Release --target TVBoxCore --parallel
cmake --install build --config Release --prefix staging
```

安装内容包括 DLL、公共头文件和 MSVC 导入库。

## curl 变体

curl 是显式选择的构建变体，不是 Windows 默认交付路径。它要求静态 libcurl、OpenSSL 和固定的 Mozilla CA bundle。依赖获取及静态编译脚本：

```powershell
python scripts/fetch_http_backend_deps.py
python scripts/fetch_ca_bundle.py
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_openssl_static.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_curl_static.ps1
cmake -S . -B build/curl-backend -G "MinGW Makefiles" -DTVBOX_HTTP_BACKEND=curl
cmake --build build/curl-backend --parallel 8
```

也可运行 `scripts/build_regression.ps1 -HttpBackend curl`。该路径把依赖放在 `build/third-party/`，默认使用独立的 `build/curl-backend/`，不会覆盖 WinHTTP 的 DLL。构建说明、版本及哈希以 `scripts/third-party-deps.lock`、CMake 声明和[第三方声明](../THIRD-PARTY-NOTICES.md)为准。

curl 变体内嵌 CA bundle，不等同于 Windows 系统/企业根证书库；HTTP/2 和系统/WPAD 代理自动发现也未启用。curl 构建的一键流程会做构建及二进制导入/导出校验，但跳过 WinHTTP 专属 CTest 断言，且不会走默认发布步骤。

## 开发选项

- `TVBOX_BUILD_TESTS` 默认开启。
- `TVBOX_ENABLE_JSAPI` 默认关闭，需要 Gumbo 开发文件；不表示完整 drpy/JS 源支持。
- `TVBOX_ENABLE_PYTHON` 默认关闭，需要 Python 开发库，并改变运行时依赖属性。
- `TVBOX_UNICORN_ROOT` 默认空；设置后启用可选 ARM64 JNI 路径，并将 `unicorn.dll` 作为额外交付依赖。
- `TVBOX_TRACE_SPIDER_RECEIVERS` 默认关闭，用于诊断 Spider 方法接收者。

默认发布脚本会显式关闭前三个可选依赖开关（JS/Python/Unicorn），但普通 CMake 配置可以单独选择它们。开启这些选项后，应重新核对 DLL 依赖、体积和许可，不要将其描述为默认单 DLL 构建。
