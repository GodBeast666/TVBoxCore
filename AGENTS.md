# TVBoxCore 开发约定

## 目标

交付供宿主直接调用的 Windows x64 原生 DLL 和稳定 C API，逐步替代 MisaTV 的 TVBox JAR Spider JVM 桥。生产路径不依赖 JVM、JRE 或外部 Java 进程。开发和测试可用 MisaTV 的 JVM 与 dex2jar 采集对照结果。

MisaTV 作为联调宿主时，选中 TVBoxCore 后所有 JAR Spider 调用只走原生 DLL。缺类、初始化失败和调用失败直接报告原生错误。JVM 仅在独立对照测试时手动启用，不能计入原生兼容结果。

## 实现

- 优先复用项目现有实现、Windows API 和成熟的 GitHub 开源组件。HTTP、ZIP、JSON、正则等通用能力先评估复用。引入依赖时核对许可证、维护情况、Windows x64 构建和运行时依赖，固定版本或提交并记录来源。
- 沿实际调用链修复最早出现的差异。用样本确认缺失的库方法或 DEX 语义，再做通用实现。避免按站源或类名硬编码行为。保留现有 C API 的 ABI、错误语义和返回值生命周期。

## 对照与验收

1. 以 `C:/迅雷下载/xiugou-tv-main/android-bridge/src/com/fongmi/companion/` 为主要行为参照，优先核对 `SpiderServer.java`、`DexSpiderLoader.java`、`ParseStage.java` 和 `selfcheck/SiteSelfCheck.java`，逐项映射 loader、Spider 参数、返回值及错误阶段。XiugouTV 使用 JVM，这些代码只作为语义和调用顺序参照，TVBoxCore 的生产路径仍保持 Windows 原生。
2. 参考 `C:/迅雷下载/MisaTV-main` 下的 `assets/jvm/src/SpiderHost.java` 和 `lib/services/jar_spider/`，补充采集 JVM 桥实际收到的 JAR、类名、`ext`、方法签名、参数、返回值和异常。
3. 固定 JAR 哈希和输入，逐级比较加载、初始化、首页、分类、搜索、详情和播放。首页声明的分类不能替代实际 `categoryContent` 验收。播放 ID 从详情提取。JSON 按字段和值类型比较，播放另核对请求头和媒体路径，单独记录临时签名与 CDN 差异。
4. 用 `tests/spider_contract_probe.cpp` 和 `tests/fixtures/ContractSpider.java` 做本地回归，用 `csp_Bili` 做已知真实源回归。跨 DEX、动态调用等兼容性改动使用能命中对应路径的样本。
5. 可直接在本机 Windows 环境运行构建、调试、宿主联调和真实源测试。分别记录 DLL 构建与导出、C API 结果、获取播放地址及宿主实际播放，标明已通过、失败和未执行的项目。

## 调试

- 性能验收同时记录频道首次打开、同会话再次打开、首次搜索和同词重复搜索。固定关键词、页码、quick 和 JAR 哈希，核对分类及条目 ID，区分缓存命中与执行速度。缓存设计参照 XiugouTV 的实例隔离、有界容量、成功结果筛选和有效期。
- 原生搜索分三种状态验收：独立空缓存目录首次调用、同进程同词复访、新进程复用上一轮磁盘缓存。分别记录初始化与搜索耗时、结果数量及指纹；通过 Debug 日志核对 JAR 索引来源和搜索结果缓存命中。冷测使用新目录，保留用户已有缓存。

- 复用现有日志和 `tvbox_last_error`。提供可开关的 Debug 日志，记录源 key、调用阶段、类和方法签名、DEX 文件及指令位置、HTTP 状态和耗时。脱敏 Cookie、令牌、签名 URL 和私有配置。
- 将加载和初始化错误传给宿主。区分缺少方法或指令、Java 异常、网络失败与业务空结果。修复时保留最小复现、对照输出和仍待验证的范围。

## 一键构建

- 只构建 Windows x64 DLL 并运行 C API 回归：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_dll.ps1`
- 构建 DLL、运行 C API 回归、更新 MisaTV 运行时并构建 Windows Release 客户端：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_regression.ps1`
- MisaTV 联调构建通过 `MISA_ONLINE_UPDATE_CHECKS=false` 关闭客户端和 MPV 扩展的在线更新检测。
- 脚本使用 `C:\BuildTools\TVBoxCoreValidation-20261128` 中的 CMake、Ninja 和 llvm-mingw，使用 `C:\BuildTools\misatv-sdk\flutter` 构建 MisaTV，并将 `C:\BuildTools\nuget\nuget.exe` 加入 PATH。MisaTV Windows 构建使用 Visual Studio Installer 注册在 `C:\BuildTools\VS2022BuildTools` 的 MSVC、MSBuild 和 CMake 工具，通过系统 `vswhere.exe` 定位。Windows SDK 由安装器管理，位于系统的 `Windows Kits` 目录。
- 为规避中文路径对部分 Windows 构建工具的影响，脚本临时把 `C:\迅雷下载` 映射为 `T:`，源码通过 ASCII 路径访问，并在结束时移除映射。两种模式均使用当前用户权限，MisaTV 已生成的插件符号链接可直接复用。首次创建插件链接需要 Windows 开发者模式或管理员权限，应根据实际报错处理。
- 完整构建产物位于 `MisaTV-main\build\windows\x64\runner\Release`。两种模式的日志均写入 `build\build_regression.log`。
- SDK 迁移后由脚本执行 `flutter pub get --offline --enforce-lockfile` 刷新依赖路径。编译前读取 WebView 插件 CMake 中的版本，预先安装其 NuGet 依赖，避免依赖下载和插件编译并行造成缺少头文件。
