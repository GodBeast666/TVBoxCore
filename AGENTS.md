# TVBoxCore 开发约定

## 项目目标

交付供 Windows x64 宿主直接调用的原生 DLL 和稳定 C API，逐步替代 TVBox JAR Spider 的外部 JVM 桥。长期坚持三个原则：**单 DLL、体积效率优先、核心功能原生实现**。

- 默认生产路径只依赖 DLL 和 Windows 系统组件，不启动 JVM/JRE 或外部 Java 进程。
- DEX、Spider 常用 Java/Android 运行语义、HTTP 和播放处理属于核心 DLL；分析工具只准备输入、调用 C API、显示结果和执行显式测试探针。
- 可选开发构建若引入额外 DLL/解释器/运行库，必须在构建和交付说明中清楚标注，不能称作默认单 DLL 产物。

## 实现要求

- 以现有代码和 C API 为基础，沿实际调用链修复最早出现的差异；先用最小样本确认缺失的方法、descriptor、DEX 指令或对象语义，再实现可复用行为。
- 避免按频道 key、站源名称或 Spider 类名硬编码行为。兼容规则应以协议、方法签名、输入结构或可验证的运行时语义为依据。
- 引入依赖前核对许可证、维护状态、Windows x64 构建和运行时导入；固定版本/哈希，记录来源及其是否进入 DLL 或发布包。
- 保留 `include/tvbox_core.h` 的 ABI、错误语义、UTF-8 约定、线程约束和返回缓冲区生命周期。确需变更时同步更新 API 文档和使用示例。
- 区分加载、初始化、业务空结果、Java 异常、缺少实现、网络失败及代理拒绝，不把失败折叠成空列表。

## 文档约定

- README 面向项目使用者，只保留定位、支持范围、快速构建和文档导航。
- 接口以公共头文件为准；架构、构建、Spider 兼容、工具行为和第三方许可分别维护在对应文档。
- 描述可选或实验功能时，写明启用开关、运行依赖、交付影响和未验证边界。不要把分析工具行为表述成 DLL 功能。
- 文档中的命令和路径应从仓库根目录可运行，不依赖作者个人目录、账号或机器状态。

## 对照与诊断

- 固定 JAR SHA-256 和输入，逐级核对加载/初始化、首页、分类、搜索、详情、播放；实际调用 `categoryContent` 才算分类验收。
- 播放 ID 和线路标记应来自同一轮详情结果。JSON 按字段和值类型比较；播放另核对请求头、媒体路径和阶段。临时签名/CDN 差异单独记录。
- 使用 `tests/fixtures/` 中覆盖相应运行语义的最小样本；真实频道回归记录配置/JAR 指纹。不要把 Cookie、令牌、签名 URL、网盘缓存或私有频道配置提交到仓库。
- 复用项目日志和 `tvbox_last_error`。需要新增诊断时记录源 key、阶段、类/方法 descriptor、DEX 文件/指令位置、HTTP 状态和耗时；敏感值必须脱敏。
- 报告每阶段通过、失败或未执行，不以首页分类清单代替分类调用，也不以播放 URL 返回代替媒体读取或播放器验收。

## 构建与回归

默认 Windows x64 交付流程：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_dll.ps1
```

入口委托给 `scripts/build_regression.ps1`，默认构建 WinHTTP 变体、执行适用的 CTest、检查 DLL 导入/导出并发布到 `build/oneclick-release/bin/`。curl、Visual Studio CI 和可选 JS/Python/Unicorn 构建各有不同验收边界，按 [docs/build.md](docs/build.md) 描述，不互相混称。

原生分析示例：

```powershell
python tests/analyze_source.py <配置文件> --channel <频道 key 或编号> --native-only --dll build/oneclick-release/bin/TVBoxCore.dll
```

分析工具用于验证 DLL C API；不可用其解释器、网盘适配或中继代替核心实现。需区分工具执行的探针与宿主实际播放行为。
