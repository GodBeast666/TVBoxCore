# Windows x64 构建

以下命令使用 CMake 3.21 或更高版本及 Visual Studio 2022 的 C++ Build Tools。也可使用支持 C++17 的其他 Windows x64 工具链。默认使用系统 WinHTTP。

首次配置会下载并校验 zlib 1.3.2，用于 Spider 的 GZIP 输出。zlib 静态链接到 DLL。离线构建时，将官方源码包解压后通过 `-DFETCHCONTENT_SOURCE_DIR_ZLIB=C:/deps/zlib-1.3.2` 指定目录。

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix build/install
```

安装目录包含 `bin/TVBoxCore.dll`、`lib/` 下的导入库和 `include/tvbox_core.h`。Debug 配置使用 `TVBoxCored.dll`，工具链生成 PDB 时一并安装。用 Visual Studio 构建时，可在 `build/bin/Release` 或 `build/bin/Debug` 找到未安装的 DLL。

| 选项 | Windows 默认值 | 用途 |
| --- | --- | --- |
| `TVBOX_HTTP_BACKEND` | `winhttp` | 设为 `curl` 时需要 CMake 能找到 libcurl |
| `TVBOX_BUILD_TESTS` | `ON` | 构建直接链接 DLL 的 C API 和 Spider 测试程序 |
| `TVBOX_TEST_JAR` | 空 | 指向包含 `ContractSpider` 和 `LegacySearchSpider` 两个夹具类的 DEX JAR |
| `TVBOX_TEST_HOST_JAR` | 空 | 指向包含 `HostExtensionSpider` 的 DEX JAR，启用 `spider_host_extensions` 测试 |
| `TVBOX_ENABLE_PYTHON` | `OFF` | 构建 Python 辅助桥，需要 Python3 开发库 |
| `TVBOX_ENABLE_JSAPI` | `OFF` | 构建 JS 辅助函数。通过 `TVBOX_GUMBO_INCLUDE_DIR` 和 `TVBOX_GUMBO_LIBRARY` 指定 Gumbo 头文件目录和库 |

`tvbox_c_api_smoke` 可直接运行，覆盖 DLL 导入、版本、引擎生命周期和失败诊断。配置 `TVBOX_TEST_JAR` 后，`spider_contract` 还会校验五个业务方法、搜索重载、播放 VIP 列表和初始化失败。JAR 夹具可用 MisaTV 的测试工具链生成，运行 DLL 和测试宿主无需 Java。

对已支持的字节置换 Guard 归档格式，DLL 根据原始 JAR 内 `assets/*.guard` 的 ZIP 目录结构识别载荷，在内存中还原 ZIP 并加载其中的 DEX。原始 JAR 中的类优先。直接用原始 JAR 即可验收，运行时无需 Java 或 Android。

开发对照仍支持显式旁载。若原始 JAR 同目录的 `payload-dex/<原始JAR SHA-256>.jar` 存在，加载器优先使用它。验证包内载荷时使用单独的空缓存目录。入口类存在而实际 Spider 缺失时，错误为 `DexNative.getSpider: no constructible Spider`。

测试 MisaTV 的原生运行时时，可把已有的配套 DEX JAR 放进应用数据目录的 `jvm_cache/native-payloads/<原始JAR SHA-256>.jar`。MisaTV 会根据已缓存的原始 JAR 计算 SHA-256，首次命中时将配套文件放入 `jvm_cache/jars/payload-dex`。便携版的应用数据目录是 `MisaTV.exe` 同级的 `userdata`。

频道分析工具可勾选「JVM 调用追踪」，命令行对应 `--jvm-trace`。参考 JVM 会加载 Java Agent，在分析报告目录生成 `jvm-trace.log`。记录包括 Spider 入口调用、摘要与加密算法及输出长度、OkHttp 请求的主机、状态码和长度。AiDj 另记录注册数据的字段结构、压缩大小，以及注册返回的设备 ID 是否为零。默认使用本机分析工具目录下的完整 Java 21，修狗 TV 也可通过 `--jvm-trace-java` 指定包含 `java.instrument` 的 Java 21。

```bat
cmake -S . -B build -DTVBOX_TEST_JAR=C:/fixtures/contract-dex.jar
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

调试时用 `tvbox_set_option(engine, "log_level", "debug")` 启用 Debug 日志，再用 `log_file` 指定日志文件。查询 API 失败详情可调用 `tvbox_last_error`。

## Spider 契约对照

用 Java 8 目标和 MisaTV 的 `stubs.jar`、`json-20180813.jar` 编译 `tests/fixtures/ContractSpider.java` 与 `tests/fixtures/LegacySearchSpider.java`，将两个类打入同一个 JAR。用 `dx` 生成 DEX JAR，再用 `dex2jar` 从该 DEX JAR 生成 JVM 对照 JAR。

```text
python tests/compare_spider_parameters.py <MisaTV-JVM目录> <dex2jar输出> <DEX-JAR> <spider_contract_probe.exe>
```

## OkHttp POST 对照

将 `tests/fixtures/HttpPostSpider.java` 用 Java 8 目标和 MisaTV 的 `stubs.jar`、OkHttp、Okio 编译成类 JAR，再用 MisaTV 的 `dx` 转成 DEX JAR，最后用 `dex2jar` 生成 JVM 对照 JAR。对照脚本只访问本机临时回显服务，比较请求方法、Content-Type 和原始请求体。

```text
python tests/compare_http_post.py <MisaTV-JVM目录> <dex2jar输出> <DEX-JAR> <TVBoxCore.dll>
```

## SpiderApi 批量请求对照

用 Java 8 目标和 MisaTV 的 `stubs.jar`、`gson-2.10.1.jar` 编译 `tests/fixtures/MultiReqSpider.java`。将类 JAR 用 `dx` 转成 DEX JAR，再用 `dex2jar` 生成 JVM 对照 JAR。脚本启动本机回显服务，验证请求确实并发、结果按输入顺序返回，并比对请求体、请求头、状态错误和空值。

```text
python tests/compare_multi_req.py <MisaTV-JVM目录> <dex2jar输出> <DEX-JAR> <TVBoxCore.dll>
```

## 跨 DEX 对照

脚本用 MisaTV 的 JDK、`dx` 和 `dex2jar` 构建双 DEX 测试包，并使用同一份包验证 JVM 与 DLL 的首页结果。覆盖次 DEX 中的类选择、继承与接口分派、字段访问、静态调用、自定义异常和源状态隔离。

```text
python tests/compare_multi_dex.py <MisaTV-JVM目录> <TVBoxCore.dll> [TVBoxCored.dll]
```

## 动态调用对照

脚本用 MisaTV 自带的 Smali 与 dex2jar 工具构建 DEX 测试包，并用 ASM 补齐 JVM 校验需要的栈映射。对照覆盖四种调用指令、Lambda 的 bridge 分发与序列化互操作、句柄组合与权限限制、可变调用点更换目标、`VarHandle` 的缓冲区视图与跨线程发布、字符串拼接、宽参数、签名异常和 bootstrap 复用。

```text
python tests/compare_dynamic_invoke.py <MisaTV-JVM目录> <TVBoxCore.dll> [TVBoxCored.dll]
```

## 播放代理对照

用同一个 DEX JAR 对照 MisaTV 的 SpiderHost 桥和实际本机 HTTP 代理。脚本校验实例方法覆盖、继承回退、Java 异常、无响应、响应头、流游标和含零字节的二进制正文。JVM 测试类路径排除 `proxy-bridge.jar`，使 HTTP 代理加载样本 JAR 自带的同名静态分发类。

```text
python tests/compare_spider_proxy.py <MisaTV-JVM目录> <TVBoxCore.dll> [TVBoxCored.dll]
```

## 接口源频道分析

双击项目根目录的 launch_source_analyzer.cmd 打开 Windows 桌面窗口。在「源地址或文件」粘贴 HTTP(S) 地址、本地路径或 file URI，点击「加载源」或按回车，也可点「本地文件」选取。每次加载会重新读取入口和子订阅。左栏显示各级订阅和频道，独立源显示为一个 key 为 direct 的频道。选中频道后点击「分析频道」，在「阶段对照」查看逐步结果，在「完整报告」查看载体路径和差异详情。「打开报告目录」可访问报告文件。

使用 Windows x64 Python 3.10+。工具接受订阅、JAR、裸 DEX、JS、Python、PHP 和 CMS JSON/XML 文件或 URL，也可导入 MisaTV 的 shared_preferences.json。它递归展开 urls，对 sites 中的频道编号。省略 --channel 时，从终端输入编号或唯一 key。

后台自动化使用 --list --json 取频道树和编号，再以 --channel "<编号或 key>" --json 分析指定频道。标准输出为一个 JSON 对象。列清单时，subscriptions 包含各级订阅的父子路径、HTTP 状态和错误，channels 包含该频道所属的订阅路径。分析频道时返回报告内容与两个报告文件的绝对路径。后台调用直接读取标准输出和退出码，可从其他工作目录用脚本、订阅文件的绝对路径运行。

~~~powershell
python tests/analyze_source.py "<源 URL 或本地路径>" --list --json
python tests/analyze_source.py "<订阅>" --channel "<编号或 key>" --json
python tests/analyze_source.py "<独立源>" --channel direct --json
~~~

JAR/DEX 报告的「载体」包含请求下载链接、重定向后的最终链接或原始本地文件的绝对路径。下载链接保留查询参数。原始字节及已读取的旁载 DEX 保存在 launch_source_analyzer.cmd 同级的 source-analyzer-cache 下。报告提供缓存绝对路径和 SHA-256，使用 --out 时缓存仍写入工具目录。「JAR 分层检查」保留 ZIP 条目加密标志、逐个 DEX 的校验与字符串统计、加载器和 native API 引用、资产样本熵值及 ELF 架构。本地批量扫描按 SHA-256 合并重复文件，并保留每份文件的路径。

在线 JAR/DEX 按完整请求 URL 查找上次响应的强 ETag 或 Last-Modified。服务器返回 HTTP 304 时，校验本地文件后直接读取。服务器未提供可用的版本标记时，重新下载并比较 SHA-256，内容相同则复用同一缓存路径。文件缺失、损坏或服务器返回新版本时，读取最新正文。「缓存状态」记录本次结果。

```powershell
python tests/inspect_jar_protection.py "<JAR 路径或缓存目录>"
python tests/inspect_jar_protection.py "<JAR 路径或缓存目录>" --json
```

分析工具的运行时集中在项目根目录的 analyzer-runtime。xiugou 下放置 XiugouTV 的 Java 运行时、Companion、GraalJS、Python 和其依赖、Node.js、PHP 及随包许可证。misatv 下放置 MisaTV SpiderHost、JDK、dex2jar 和对应的本机配套包。native 下放置 TVBoxCore DLL、依赖 DLL 和 DEX 清单工具。components.sha256 记录主要二进制的指纹。刷新依赖或原生构建后，可重新运行 scripts/install_analyzer_runtime.ps1。

- JAR/DEX 默认同时跑 TVBoxCore 和 XiugouTV Companion。自动模式下，XiugouTV 初始化失败时可尝试 MisaTV SpiderHost，并保留原始失败。--reference xiugou 和 --reference misatv 可以固定参考运行时。--jvm-runtime、--jvm-jar 和 --jvm-companion 可覆盖 MisaTV 参考环境。配套 DEX 可放在 analyzer-runtime/jvm-companions，以原始 JAR 的 SHA-256 命名。
- Python、JS、PHP、CatNode 交给 XiugouTV Companion，复用对应宿主接口。HTTP type:4 使用独立的 XiugouTV 请求协议探针，CMS JSON/XML 走 TVBoxCore。报告中的「参考运行时」注明实际引擎，JSON 输出保留 JVM 字段用于现有自动化兼容。
- 独立 class JAR 走 JVM。多个候选入口可以在「高级参数」填 Spider 入口类，或使用 --class-name。裸 DEX 执行时临时封装为 classes.dex JAR，载体缓存仍保存原始 DEX。
- 独立 JS 可分析 XiugouTV 的 ext.js 函数映射或自包含的 Spider 方法。drpy 规则文件需要在「高级参数」提供 drpy2.js 引擎 URL，后台对应 --js-engine。直接输入 drpy2.js 引擎时可用「源扩展 ext」或 --ext 提供规则地址。依赖其他宿主配置的脚本可从原订阅加载。
- 本地 CMS JSON/XML 按响应快照读取，报告分类、条目及包含播放字段的条目数量。输入在线 CMS 接口 URL 可继续测试分类、搜索、详情和播放地址。
- --dll 可指定新构建的 DLL，--native-only 只运行原生探针，--jar 可指定原始载体。读取本地 JAR 时，相邻且与原始 JAR SHA-256 对应的 payload-dex 会一并复制到本次工作目录。

默认抽查首页返回的前三个分类，并搜索「地球」。用 --category 指定一个或多个分类，用 --page 和 --extend 固定分页及筛选输入。用 --keyword 指定关键词，传空字符串可跳过搜索。详情和播放优先选择两侧共有的结果作为下一阶段输入，也支持 --detail-id 和 --flag。每次运行只分析选中的频道。报告写入 build/source-analysis 下的新目录，也可用 --out 指定新目录。

- report.md 适合定位首个异常阶段。report.json 保留调用状态、耗时、JAR 和 DLL 指纹、运行时错误、可取得的 HTTP 状态和字段差异路径。
- 订阅支持 JSON、带注释的 JSON、Base64、可识别的附加 Base64、HTML pre 及 2423 载体。CatNode .js.md5 入口通过本地 Companion 导入。直连 CMS JSON/XML 地址在清单中显示为 direct 频道。
- 在线响应、会话状态和临时签名可能影响差分。持久报告保留响应摘要和指纹。播放步骤验证地址解析，宿主实际播放单独验证。
- 退出码 0 表示已执行的分析未发现对照差异或运行时错误，1 表示发现差异、失败或缺少所需 JVM 对照，2 表示入口或频道探针不可用。报告会说明因缺少上一步输入而跳过的阶段。

