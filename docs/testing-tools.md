# 分析工具与回归方法

项目的测试分析工具在 `tests/`。它通过公共 C API 调用 DLL，用于准备频道样本、显示阶段结果和做有限的媒体探测。工具不是生产运行时；生产解析、Spider 执行、播放回退和代理处理必须由 DLL 完成。

## CLI 快速用法

列出配置内的频道：

```powershell
python tests/analyze_source.py .\source.json --list
```

选择一个频道，仅走原生 DLL：

```powershell
python tests/analyze_source.py .\source.json --channel <频道 key 或编号> --native-only --dll .\build\oneclick-release\bin\TVBoxCore.dll
```

固定频道、分类、页码和搜索词，便于复现：

```powershell
python tests/analyze_source.py .\source.json --channel <频道> --native-only --category <分类 ID> --page 1 --keyword <关键词> --dll .\build\oneclick-release\bin\TVBoxCore.dll
```

具体参数以 `python tests/analyze_source.py --help` 为准。配置也可以是支持的本地源文件或 URL；直接探测媒体或使用登录缓存前，先查看工具帮助及脚本行为，并确保测试源可信。

## JVM 行为对照

未传 `--native-only` 时，工具可能根据参数和本机运行时配置调用可选的 JVM 参考环境。该对照用于比较输入/输出，不属于 TVBoxCore DLL 生产调用链。JVM、dex2jar、SpiderHost 及配套运行时由测试者单独准备。若没有对应运行时，应使用 `--native-only`。

`--raw-spider` 用于关闭分析工具默认设置的首页 JSON 修复和公开播放补充选项，使 DLL 返回更接近 Spider 原始结果。普通宿主创建的 engine 默认不启用这两个工具辅助配置。

## 媒体探针边界

搜索参数可查看 `--probe-cloud-lines`、`--probe-preview-media`、`--probe-original-media` 和 `--probe-public-media`。这些探针只检查脚本明确覆盖的线路和有限字节范围；拿到 URL、Range 可读、解码出首帧和连续播放是不同验收阶段。

某些 Spider 的 `playerContent` 本身可能产生副作用，例如网盘转存或清理临时副本。使用登录信息或播放接口前应先审阅并信任目标 JAR，固定频道、详情 ID 和线路，并在输出报告中区分：调用是否执行、是否返回地址、媒体读取是否通过、是否有转存等副作用。不要把工具模拟/辅助播放结果描述为原生 DLL 能力。

## 本地回归与报告

一键构建脚本 `scripts/build_dll.ps1` 会构建 C API 探针并运行适用的 CTest。测试源码位于 `tests/`，fixture 位于 `tests/fixtures/`。对运行时改动，应选择能覆盖改动语义的 fixture；真实源回归应记录 JAR 哈希和输入，且不提交个人 Cookie、账号缓存、频道私密地址或签名媒体链接。

每次报告至少区分阶段状态：通过、失败、未执行。保留实际 C API 返回、错误文本及必要的请求状态/耗时。不得用首页声明的分类代替分类接口测试，也不得把搜索返回条目数当作播放验证。

## 工具维护

GUI 入口为 `测试分析工具启动器.cmd`，实现位于 `tests/analyze_source_gui.py`；命令行实现位于 `tests/analyze_source.py`。GUI、Python 依赖、浏览器驱动、播放器、网盘登录和本地用户缓存都是开发/测试工具链，不随默认 DLL 部署。修改工具的登录、转存或媒体行为时，更新对应审计脚本说明，并说明它是否可能变更远端账号或文件状态。
