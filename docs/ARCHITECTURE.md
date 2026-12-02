# 架构说明

## 分层

```
            壳软件（C API）
                  │
        ┌─────────▼─────────┐
        │   core / Engine   │  多源管理、配置、jar 下载缓存
        └─────────┬─────────┘
        ┌─────────▼─────────┐
        │  spider / Spider  │  定位 Spider 类、实例化、方法转发
        └─────────┬─────────┘
        ┌─────────▼──────────────────┐
        │ interpreter / 字节码解释器  │◄──── runtime / 内置方法
        └─────────┬──────────────────┘
        ┌─────────▼─────────┐
        │   dex / DexFile   │  解析 classes.dex
        └─────────┬─────────┘
        ┌─────────▼─────────┐
        │  utils / platform │  日志、文件、解压、Win32
        └───────────────────┘
```

## 执行一次 Spider 调用的完整链路

1. `Engine::loadSource` 读取 jar（本地或下载），`JarReader` 解 ZIP 中央目录，
   用内置 DEFLATE 解出 `classes.dex`
2. `DexFile::parse` 一次性解析字符串/类型/原型/字段/方法/类定义与全部 class_data，
   只存紧凑结构；类信息与方法信息（含字符串）按需构建并缓存
3. `SpiderLoader::findSpiderClasses` 扫描声明了 `homeContent` + `categoryContent` 的非抽象类
4. `Spider::create` 用 `ObjectHeap` 建实例，`Spider::init` 调用 Java 侧 `init(Context, String)`
5. 业务方法调用进入 `BytecodeInterpreter`：
   - `invoke-*` 先查 `BuiltinRegistry`（`java/*`、`org/json/*` 等前缀）
   - 未命中则按 receiver 实际类型做虚分派，再 `runFrame` 递归解释执行
   - 结果经 `Value` 返回，字符串转成 JSON 文本交给上层
6. 上层用 `JsonParser` 解析结果

## 关键设计决策

**寄存器模型**：Dalvik 中 `long`/`double` 占两个寄存器，本项目只用低号寄存器保存完整值，
高号闲置。所有指令实现遵守同一约定，因此自洽且省去大量拆装代码。

**对象内存**：`ObjectHeap` 是 arena，`collect()` 一次性回收。Java 侧没有长生命周期对象
（每次调用结束即失效），这比实现 GC 简单得多，也更快。

**单 dex 限制**：`MethodInfo` 依赖所属 `DexFile` 的方法索引，跨 dex 的索引空间不同。
多 dex 需要引入 bundle 抽象，当前未实现，加载时会选用包含 Spider 类的那个 dex。

**内置方法查找顺序**：精确签名 → 类名+方法名（忽略重载）→ 未实现返回默认值。
第三级保证缺少某个 JDK 方法不会让整条链路崩掉，只是结果可能为空。

**字符串语义**：内部统一 UTF-8，但 `String.length()` / `substring()` / `charAt()`
按 UTF-16 单元计算，与 Java 行为一致（中文按字计，emoji 按 2 计）。
