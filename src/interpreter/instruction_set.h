#pragma once

#include <cstdint>

#include "dex/dex_format.h"

namespace tvbox {

// 解码后的 Dalvik 指令（统一视图，屏蔽不同格式的字段差异）
//
//   a/b/c      —— 寄存器编号或小立即数（依格式而定）
//   literal    —— 32 位立即数 / 分支偏移 / 字面量
//   index      —— 常量池索引（字符串、类型、方法、字段、原型）
//   arg_regs   —— invoke 的参数寄存器列表（35c）
//   first_reg  —— invoke/range 的起始寄存器（3rc）
struct DecodedInstruction {
    uint8_t opcode = 0;
    DexOpcodeFormat format = kFmt10x;
    uint32_t pc = 0;        // 指令起始位置（代码单元索引）
    uint32_t width = 1;     // 指令宽度（代码单元）

    int32_t a = 0;
    int32_t b = 0;
    int32_t c = 0;
    int32_t literal = 0;
    int64_t wide_literal = 0;   // const-wide 系列
    bool is_wide_constant = false;

    uint32_t index = 0;
    uint32_t proto_index = 0;

    uint8_t arg_count = 0;
    uint16_t arg_regs[5] = {0, 0, 0, 0, 0};
    uint16_t first_reg = 0;
};

class InstructionDecoder {
public:
    // 解码 pc 处的指令；越界或格式非法返回 false
    static bool decode(const uint16_t* insns, uint32_t insns_size, uint32_t pc,
                       DecodedInstruction& out);

    static const char* opcodeName(uint8_t opcode);

    // 分类辅助
    static bool isInvoke(uint8_t opcode);
    static bool isReturn(uint8_t opcode);
    static bool isBranch(uint8_t opcode);
};

} // namespace tvbox
