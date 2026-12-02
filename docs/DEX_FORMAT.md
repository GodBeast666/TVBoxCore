# DEX 解析说明

## 已解析的结构

| 区段 | 说明 |
|------|------|
| 文件头 | 112 字节，校验魔数、字节序、文件大小 |
| string_ids | 字符串表，MUTF-8 解码为 UTF-8（含代理对合并） |
| type_ids | 类型描述符 |
| proto_ids | 方法原型（返回类型 + 参数列表） |
| field_ids | 字段表 |
| method_ids | 方法表 |
| class_defs | 类定义 |
| class_data | 字段/方法的增量编码（uleb128 diff） |
| code_item | 寄存器数、参数数、指令数组、异常表 |

## 容错策略

- 所有表在解析前做越界检查，越界即返回 false 并记录错误
- 单个类的 class_data 损坏时跳过该类，不影响其余解析
- 字符串含非法 UTF-8 序列时替换或丢弃，不中断
- 异常表损坏时保留指令，仅丢掉 try/catch 信息

## 指令表

`src/dex/dex_utils.cpp` 中含 0x00–0xFF 共 256 项完整指令表（名称 + 格式），
宽度由格式推导。解析器与解释器共用同一张表，保证一致。

## 与 JAR 的关系

`jar` 是 ZIP，`classes.dex` 通常以 DEFLATE 压缩。`JarReader` 解析中央目录，
`inflateRaw` 实现 RFC 1951 解压（固定/动态霍夫曼、stored 块），因此不需要 zlib。

多个 dex（`classes.dex`、`classes2.dex`…）都会被取出，但受单 dex 限制，
只使用其中包含 Spider 实现类的那个。
