#include "interpreter/instruction_set.h"

#include "dex/dex_utils.h"

namespace tvbox {

namespace {

inline uint16_t unit(const uint16_t* insns, uint32_t size, uint32_t index) {
    return index < size ? insns[index] : 0;
}

inline int32_t signExtend4(uint32_t value) {
    return (value & 0x8) ? static_cast<int32_t>(value | 0xFFFFFFF0u)
                         : static_cast<int32_t>(value);
}

inline int32_t signExtend8(uint32_t value) {
    return (value & 0x80) ? static_cast<int32_t>(value | 0xFFFFFF00u)
                          : static_cast<int32_t>(value);
}

inline int32_t signExtend16(uint32_t value) {
    return (value & 0x8000) ? static_cast<int32_t>(value | 0xFFFF0000u)
                            : static_cast<int32_t>(value);
}

inline int64_t signExtend32(uint64_t value) {
    return static_cast<int64_t>(value);
}

} // namespace

bool InstructionDecoder::decode(const uint16_t* insns, uint32_t insns_size, uint32_t pc,
                                 DecodedInstruction& out) {
    if (insns == nullptr || pc >= insns_size) return false;

    const uint16_t u0 = insns[pc];
    out = DecodedInstruction();
    out.opcode = static_cast<uint8_t>(u0 & 0xFF);
    out.pc = pc;
    out.format = getOpcodeFormat(static_cast<DexOpcode>(out.opcode));
    out.width = static_cast<uint32_t>(getFormatWidth(out.format));

    if (pc + out.width > insns_size) return false;    // 指令被截断

    const uint16_t u1 = unit(insns, insns_size, pc + 1);
    const uint16_t u2 = unit(insns, insns_size, pc + 2);
    const uint16_t u3 = unit(insns, insns_size, pc + 3);
    const uint16_t u4 = unit(insns, insns_size, pc + 4);

    switch (out.format) {
        case kFmt10x:
            break;

        case kFmt12x:
            out.a = (u0 >> 8) & 0x0F;
            out.b = (u0 >> 12) & 0x0F;
            break;

        case kFmt11n:
            out.a = (u0 >> 8) & 0x0F;
            out.literal = signExtend4((u0 >> 12) & 0x0F);
            break;

        case kFmt11x:
            out.a = (u0 >> 8) & 0xFF;
            break;

        case kFmt10t:
            out.literal = signExtend8((u0 >> 8) & 0xFF);
            break;

        case kFmt20t:
            out.literal = signExtend16(u1);
            break;

        case kFmt20bc:
            out.index = u1;
            break;

        case kFmt22x:
            out.a = (u0 >> 8) & 0xFF;
            out.b = u1;
            break;

        case kFmt21t:
        case kFmt21s:
            out.a = (u0 >> 8) & 0xFF;
            out.literal = signExtend16(u1);
            break;

        case kFmt21h: {
            out.a = (u0 >> 8) & 0xFF;
            // const/high16 取值高 16 位；const-wide/high16 取值高 48 位
            if (out.opcode == OP_CONST_HIGH16) {
                out.literal = static_cast<int32_t>(static_cast<int32_t>(u1) << 16);
            } else {
                out.is_wide_constant = true;
                out.wide_literal = static_cast<int64_t>(static_cast<int64_t>(u1) << 48);
            }
            break;
        }

        case kFmt21c:
            out.a = (u0 >> 8) & 0xFF;
            out.index = u1;
            break;

        case kFmt23x:
            out.a = (u0 >> 8) & 0xFF;
            out.b = u1 & 0xFF;
            out.c = (u1 >> 8) & 0xFF;
            break;

        case kFmt22b:
            out.a = (u0 >> 8) & 0xFF;
            out.b = u1 & 0xFF;
            out.literal = signExtend8((u1 >> 8) & 0xFF);
            break;

        case kFmt22t:
        case kFmt22s:
            out.a = (u0 >> 8) & 0x0F;
            out.b = (u0 >> 12) & 0x0F;
            out.literal = signExtend16(u1);
            break;

        case kFmt22c:
        case kFmt22cs:
            out.a = (u0 >> 8) & 0x0F;
            out.b = (u0 >> 12) & 0x0F;
            out.index = u1;
            break;

        case kFmt30t:
            out.literal = static_cast<int32_t>(
                static_cast<uint32_t>(u1) | (static_cast<uint32_t>(u2) << 16));
            break;

        case kFmt32x:
            out.a = u1;
            out.b = u2;
            break;

        case kFmt31i:
        case kFmt31t:
            out.a = (u0 >> 8) & 0xFF;
            out.literal = static_cast<int32_t>(
                static_cast<uint32_t>(u1) | (static_cast<uint32_t>(u2) << 16));
            break;

        case kFmt31c:
            out.a = (u0 >> 8) & 0xFF;
            out.index = static_cast<uint32_t>(u1) | (static_cast<uint32_t>(u2) << 16);
            break;

        case kFmt35c:
        case kFmt45cc: {
            out.arg_count = static_cast<uint8_t>((u0 >> 12) & 0x0F);
            out.index = u1;
            if (out.format == kFmt45cc) out.proto_index = u3;
            out.arg_regs[0] = u2 & 0x0F;
            out.arg_regs[1] = (u2 >> 4) & 0x0F;
            out.arg_regs[2] = (u2 >> 8) & 0x0F;
            out.arg_regs[3] = (u2 >> 12) & 0x0F;
            out.arg_regs[4] = (u0 >> 8) & 0x0F;
            break;
        }

        case kFmt3rc:
        case kFmt4rcc:
            out.arg_count = static_cast<uint8_t>((u0 >> 8) & 0xFF);
            out.index = u1;
            out.first_reg = u2;
            if (out.format == kFmt4rcc) out.proto_index = u3;
            break;

        case kFmt51l:
            out.a = (u0 >> 8) & 0xFF;
            out.is_wide_constant = true;
            out.wide_literal = signExtend32(
                static_cast<uint64_t>(u1) |
                (static_cast<uint64_t>(u2) << 16) |
                (static_cast<uint64_t>(u3) << 32) |
                (static_cast<uint64_t>(u4) << 48));
            break;
    }

    return true;
}

const char* InstructionDecoder::opcodeName(uint8_t opcode) {
    return getOpcodeName(static_cast<DexOpcode>(opcode));
}

bool InstructionDecoder::isInvoke(uint8_t opcode) {
    switch (opcode) {
        case OP_INVOKE_VIRTUAL:
        case OP_INVOKE_SUPER:
        case OP_INVOKE_DIRECT:
        case OP_INVOKE_STATIC:
        case OP_INVOKE_INTERFACE:
        case OP_INVOKE_VIRTUAL_RANGE:
        case OP_INVOKE_SUPER_RANGE:
        case OP_INVOKE_DIRECT_RANGE:
        case OP_INVOKE_STATIC_RANGE:
        case OP_INVOKE_INTERFACE_RANGE:
        case OP_INVOKE_CUSTOM:
        case OP_INVOKE_CUSTOM_RANGE:
        case OP_INVOKE_POLYMORPHIC:
        case OP_INVOKE_POLYMORPHIC_RANGE:
            return true;
        default:
            return false;
    }
}

bool InstructionDecoder::isReturn(uint8_t opcode) {
    switch (opcode) {
        case OP_RETURN_VOID:
        case OP_RETURN:
        case OP_RETURN_WIDE:
        case OP_RETURN_OBJECT:
            return true;
        default:
            return false;
    }
}

bool InstructionDecoder::isBranch(uint8_t opcode) {
    return (opcode >= OP_IF_EQ && opcode <= OP_IF_LEZ) ||
           opcode == OP_GOTO || opcode == OP_GOTO_16 || opcode == OP_GOTO_32;
}

} // namespace tvbox
