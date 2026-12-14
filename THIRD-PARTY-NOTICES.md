# 第三方组件声明（Third-Party Notices）

本仓库以 Apache-2.0（见 [`LICENSE`](LICENSE)）分发。本文件列出默认 Windows 构建和可选构建变体
使用的第三方组件。具体某个 DLL 包含哪些组件，取决于 HTTP 后端及构建选项：默认 WinHTTP 构建不包含
libcurl、OpenSSL 或 curl 专用 CA bundle；显式选择 curl 后端时才包含它们。zlib、LibTomMath、
Nayuki QR-Code-generator 和 Lexbor 由默认目标静态链接。

发布者应在发布包中**随附本文件**（与 `TVBoxCore.dll` 同目录或同压缩包内）。当前发布流程
`scripts/build_dll.ps1` → `scripts/build_regression.ps1` 会检查本文件存在（见下文"交付包纳入"）。

- 最近核对依赖与构建组成：2026-12-14；组件版本及哈希以仓库锁定清单为准
- 依赖清单的机器可读版本：[`scripts/third-party-deps.lock`](scripts/third-party-deps.lock)
- 下载校验实现：[`scripts/fetch_http_backend_deps.py`](scripts/fetch_http_backend_deps.py)、[`scripts/fetch_ca_bundle.py`](scripts/fetch_ca_bundle.py)

> **静态链接 ≠ 免除义务。** 下文标注为静态链接的组件会进入相应构建变体的 DLL。默认发布流程
> 会检查核心 DLL 的导入项；构建与导入表校验见 [`scripts/build_regression.ps1`](scripts/build_regression.ps1)。

---

## 1. OpenSSL 3.5.10（LTS）

| 项 | 值 |
|---|---|
| 版本 | 3.5.10（LTS，RELEASE_DATE 2026-12-01） |
| 许可证 | Apache License 2.0 |
| 版权 | Copyright 1995-2026 The OpenSSL Project Authors. All Rights Reserved. Copyright (c) 1998-2026 The OpenSSL Project. All rights reserved. |
| 来源 URL | https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz |
| 源码 SHA256 | `809C73022DFBDA5DC7C6C6908CB838D59CBBACE61C02F4E6B5CBF0B3C456CA03` |
| 大小 | 53,337,293 B |
| 用途 | curl 后端的 TLS 实现（替代本机不可用的 Schannel/SSPI） |
| 构建方式 | `scripts/build_openssl_static.ps1`：`mingw64 no-shared no-module no-engine no-legacy no-asm no-tests no-apps no-docs` |
| 归档 SHA256 | `libcrypto.a` = `29DFC0832595A192F10AA90C3D90A4873C4FB825E33BD1091C9EE7861958C3B5`；`libssl.a` = `B5B0B563C4B199FBCC2B0FFBE47718D4FA83C68F289A49280BB1D0385D034E94` |
| 许可全文 | https://www.apache.org/licenses/LICENSE-2.0（仓库内副本：`build/third-party/src/openssl-3.5.10/LICENSE.txt`） |
| 修改说明 | 未修改源码；仅通过 `Configure` 裁剪特性并静态编译 |

OpenSSL 3.x 的 Apache-2.0 许可与本仓库 Apache-2.0 兼容，无需额外声明条款。

## 2. libcurl 8.23.0

| 项 | 值 |
|---|---|
| 版本 | 8.23.0 |
| 许可证 | curl license（MIT 风格） |
| 版权 | Copyright (c) 1996 - 2026, Daniel Stenberg, <daniel@haxx.se>, and many contributors, see the THANKS file. All rights reserved. |
| 来源 URL | https://curl.se/download/curl-8.23.0.tar.gz |
| 源码 SHA256 | `E3DE77CFA6367083C776A26647FC9F633B538C06C3BAA73D931A252AC8F72B49` |
| 大小 | 4,465,093 B |
| 用途 | curl 后端的 HTTP/1.1 传输层（TLS 后端 = OpenSSL，压缩 = zlib） |
| 构建方式 | `scripts/build_curl_static.ps1`：`CURL_USE_OPENSSL=ON`、`CURL_USE_SCHANNEL=OFF`、`CURL_ZLIB=ON`、无 HTTP/2/SSH2/IDN/LDAP |
| 归档 SHA256 | `libcurl.a` = `EB1E12E8F7057777C3E27443ABBD5D7E15FB5BC71E4EC65E4D9F36D9266012E7` |
| 许可全文 | 见下文第 6 节（仓库内副本：`build/third-party/src/curl-8.23.0/COPYING`） |
| 修改说明 | 未修改源码 |

curl license 要求：复制、分发时必须保留上述版权声明与许可声明（已在本文档中保留全文）。

## 3. zlib 1.3.2

| 项 | 值 |
|---|---|
| 版本 | 1.3.2 |
| 许可证 | zlib License |
| 版权 | Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler |
| 来源 URL | https://zlib.net/fossils/zlib-1.3.2.tar.gz |
| 源码 SHA256 | `bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16`（由根 `CMakeLists.txt` 的 `FetchContent` `URL_HASH` 固定） |
| 用途 | HTTP 内容解码（gzip/deflate）：Java 桥默认给请求加 `Accept-Encoding: gzip`；**同时**供 OpenSSL/其它组件复用 |
| 构建方式 | 根 `CMakeLists.txt` 的 `FetchContent`，`ZLIB_BUILD_STATIC=ON` 产出 `libzs.a`，由 `build_curl_static.ps1` 链接进 `libcurl.a` |
| 许可全文 | 见下文第 7 节 |
| 修改说明 | 未修改源码 |

> 说明：在启用 curl 后端之前，zlib 已经由 `TVBoxCore.dll` 静态链接（用于响应解压）；本仓库此前
> 未在其分发包中声明，本次随本文件一并补录。

## 4. Mozilla CA 根证书包（数据文件，非软件）

| 项 | 值 |
|---|---|
| 内容 | Bundle of CA Root Certificates，源自 Mozilla |
| 数据版本 | Mozilla as of: Thu Dec 3 04:12:02 2026 GMT（113 张根证书） |
| 法律性质 | 证书本身是**公开的信任锚数据**；curl.se 分发的 `cacert.pem` 依据 **MPL 2.0**（Mozilla）提供，证书内容不受版权限制（属事实性数据），但该集合的整理受 MPL-2.0 约束 |
| 来源 URL | https://curl.se/ca/cacert.pem（镜像：https://raw.githubusercontent.com/curl/curl/master/scripts/cacert.pem） |
| 文件 SHA256 | `E356A5219F234DA64B8589947E3A6F1ED9FC0906358C8D354D804BF3C0FF2F12` |
| 大小 | 189,475 B |
| 用途 | curl 后端的**唯一信任源**（随包内嵌，编译为只读字符串表 `generated/tvbox_ca_bundle.inc`，运行时 `CURLOPT_CAINFO_BLOB` 交给 OpenSSL） |
| 获取/校验 | `scripts/fetch_ca_bundle.py`：SHA256 固定在脚本 `PINNED_SHA256` 常量中，下载后校验失败即拒绝；`--verify` 可离线复核 |
| 内嵌生成 | `scripts/embed_ca_bundle.py` → `generated/tvbox_ca_bundle.inc`（C++ 字符串表，只读） |
| 更新责任 | **本项目**：bundle 不会自动更新；刷新时须按上述 SHA 固定流程复核后同步更新 `PINNED_SHA256`、本文档与 `scripts/third-party-deps.lock` |

**与 Windows 系统信任库的差异（必须知晓）**：内嵌 Mozilla bundle **不是** Windows 系统/企业根库。
组策略部署的企业私有 CA、Windows 自动更新的根证书、企业中间 CA 均不在 bundle 内，因此这类站点在
`verify_ssl=1` 时会被拒绝。这不是缺陷而是本机限制下（系统证书库不可读）的显式取舍；项目不试图修改
系统证书库（约束）。

`verify_ssl=false` 只影响**调用方显式要求关闭校验**的场景（既有产品语义，`src/spider/spider_context.h`
默认 `false`）；本方案未新增任何关闭证书校验的代码路径。curl 后端在开启校验时固定
`VERIFYPEER=1 / VERIFYHOST=2`，且显式设置最低 TLS 版本 `CURL_SSLVERSION_TLSv1_2`。

## 5. 其它既有静态依赖（本次补录）

以下组件在 curl 后端之前已静态链接进 `TVBoxCore.dll`，本次一并补录声明。

### 5.1 LibTomMath 1.3.0

| 项 | 值 |
|---|---|
| 许可证 | The LibTom license（Unlicense / 公有领域） |
| 版权 | 公有领域（LibTomMath 作者放弃版权利益） |
| 来源 URL | https://codeload.github.com/libtom/libtommath/tar.gz/refs/tags/v1.3.0 |
| 源码 SHA256 | `6d099e93ff00fa9b18346f4bcd97dcc48c3e91286f7e16c4ac5515a7171c3149` |
| 用途 | `java.math.BigInteger` / RSW 站点校验 |
| 许可全文 | 见下文第 8 节 |

### 5.2 Lexbor 2.6.0

| 项 | 值 |
|---|---|
| 许可证 | Apache License 2.0 |
| 版权 | Copyright 2018-2024 Alexander Borisov and Lexbor contributors |
| 来源 URL | https://codeload.github.com/lexbor/lexbor/tar.gz/refs/tags/v2.6.0 |
| 源码 SHA256 | `E9BB1AA8027AB92F11D5E8E6E7DC9B7BD632248C11A288EEC95ADE97BB7951A3` |
| 用途 | 原生 HTML5 树构建与 CSS 选择器 |
| 许可全文 | 与 OpenSSL 相同（Apache-2.0 全文，见第 6 节之外的 Apache-2.0 标准文本或仓库 `LICENSE`） |

### 5.3 Unicorn 2.1.4（可选开发变体）

显式设置 CMake `TVBOX_UNICORN_ROOT` 会启用 ARM64 JNI 路径，并将 `unicorn.dll` 作为独立运行时
文件复制/安装。该组件非静态链接；分发此变体时须一并提供对应 Unicorn 版本的 GPLv2 许可文本并
履行其分发义务。默认一键构建显式清空该选项，不包含此组件。

### 5.4 Nayuki QR-Code-generator 1.8.0（MIT）

只静态链接 C++ 编码器，供 ZXing QR_CODE 兼容层使用，无新增运行时 DLL。

- 来源：https://codeload.github.com/nayuki/QR-Code-generator/tar.gz/refs/tags/v1.8.0
- SHA256：`2ec0a4d33d6f521c942eeaf473d42d5fe139abcfa57d2beffe10c5cf7d34ae60`

```text
Copyright (c) Project Nayuki. (MIT License)
https://www.nayuki.io/page/qr-code-generator-library

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software is furnished to do so,
subject to the following conditions:
- The above copyright notice and this permission notice shall be included in
  all copies or substantial portions of the Software.
- The Software is provided "as is", without warranty of any kind, express or
  implied, including but not limited to the warranties of merchantability,
  fitness for a particular purpose and noninfringement. In no event shall the
  authors or copyright holders be liable for any claim, damages or other
  liability, whether in an action of contract, tort or otherwise, arising from,
  out of or in connection with the Software or the use or other dealings in the
  Software.
```

---

## 6. 许可全文：curl license（libcurl 8.23.0）

```text
COPYRIGHT AND PERMISSION NOTICE

Copyright (c) 1996 - 2026, Daniel Stenberg, <daniel@haxx.se>, and many
contributors, see the THANKS file.

All rights reserved.

Permission to use, copy, modify, and distribute this software for any purpose
with or without fee is hereby granted, provided that the above copyright
notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF THIRD PARTY RIGHTS. IN
NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
OR OTHER DEALINGS IN THE SOFTWARE.

Except as contained in this notice, the name of a copyright holder shall not
be used in advertising or otherwise to promote the sale, use or other dealings
in this Software without prior written authorization of the copyright holder.
```

## 7. 许可全文：zlib License（zlib 1.3.2）

```text
Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler

This software is provided 'as-is', without any express or implied warranty. In
no event will the authors be held liable for any damages arising from the use
of this software.

Permission is granted to anyone to use this software for any purpose, including
commercial applications, and to alter it and redistribute it freely, subject to
the following restrictions:

1. The origin of this software must not be misrepresented; you must not claim
   that you wrote the original software. If you use this software in a product,
   an acknowledgment in the product documentation would be appreciated but is
   not required.
2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.

 Jean-loup Gailly        Mark Adler
 jloup@gzip.org          madler@alumni.caltech.edu
```

## 8. 许可全文：The LibTom license（LibTomMath 1.3.0）

```text
The LibTom license

This is free and unencumbered software released into the public domain.

Anyone is free to copy, modify, publish, use, compile, sell, or distribute this
software, either in source code form or as a compiled binary, for any purpose,
commercial or non-commercial, and by any means.

In jurisdictions that recognize copyright laws, the author or authors of this
software dedicate any and all copyright interest in the software to the public
domain. We make this dedication for the benefit of the public at large and to
the detriment of our heirs and successors. We intend this dedication to be an
overt act of relinquishment in perpetuity of all present and future rights to
this software under copyright law.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

## 9. 许可全文：Apache License 2.0（OpenSSL / Lexbor / 本仓库）

Apache-2.0 全文见仓库根 [`LICENSE`](LICENSE)，或 https://www.apache.org/licenses/LICENSE-2.0。
该许可要求分发时保留许可副本（`LICENSE` 已在本仓库根）并在存在 `NOTICE` 文件时一并转发；
OpenSSL 3.5.10 与 Lexbor 2.6.0 均未随源码提供单独的 `NOTICE` 文件。

## 10. 构建期工具（不进入交付物，无分发义务）

| 工具 | 版本 | 用途 | 许可证 |
|---|---|---|---|
| Strawberry Perl（portable） | 5.32.1.1 | 仅用于 OpenSSL `Configure`（构建期） | Perl 5 license（Artistic/GPL 双许可），**不随 DLL 分发** |
| llvm-mingw | 20261117（clang 23.1.6，UCRT） | 构建工具链 | Apache-2.0 with LLVM Exceptions |
| CMake | 4.4.4 | 构建系统 | BSD-3-Clause |
| Python 3.11 | 3.11.4 | 依赖获取/代码生成脚本 | PSF-2.0 |

## 11. 按构建变体纳入交付包

`THIRD-PARTY-NOTICES.md` 应与发布产物一起分发，便于接收者识别该构建实际使用的组件和许可。
默认 WinHTTP 一键构建静态包含 zlib、LibTomMath、Nayuki QR-Code-generator 和 Lexbor。
显式 curl 构建额外静态包含 OpenSSL、libcurl，并将 Mozilla CA bundle 数据嵌入 DLL：

- 发布脚本（`scripts/build_regression.ps1`）在发布前检查本文件存在；
- `scripts/build_dll.ps1` 的一键流程同样经 `build_regression.ps1`；
- 默认 WinHTTP 构建不包含 OpenSSL、libcurl 或 Mozilla CA bundle；curl 变体包含这些额外组件。
- 若额外启用 `TVBOX_UNICORN_ROOT`，还会分发 `unicorn.dll`；对应 GPLv2 许可材料须另行随包提供（见 5.3）。

## 12. 复核命令

```powershell
# 依赖版本 / SHA256（机器可读锁）
python scripts/fetch_http_backend_deps.py --verify
python scripts/fetch_ca_bundle.py --verify
Get-Content scripts/third-party-deps.lock

# 交付 DLL 里的实际链接版本
build\curl-backend\bin\tvbox_curl_version_probe.exe   # curl 后端：curl 8.23.0 / OpenSSL 3.5.10 / zlib 1.3.2

# 确认没有第三方 DLL 依赖（静态链接成立）
llvm-readobj --coff-imports build\curl-backend\bin\TVBoxCore.dll | Select-String 'Name:'
```
