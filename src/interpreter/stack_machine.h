#pragma once

#include <array>
#include <memory>
#include <vector>

#include "dex/dex_parser.h"
#include "interpreter/instruction_set.h"
#include "interpreter/value.h"

namespace tvbox {

// 单个方法执行栈帧
//
// 寄存器模型：Dalvik 中 long/double 占两个寄存器，这里统一只用低号寄存器保存
// 完整值（Value 本身可容纳 int64/double），高号寄存器闲置。所有指令实现都遵守
// 这一约定，因此行为自洽且实现更简单。
class CallFrame {
public:
    void reset(const MethodInfo& method, const MethodCode& code, const DexFile& dex);

    const MethodInfo* method = nullptr;
    const DexFile* dex = nullptr;
    JavaObject* defining_loader = nullptr;
    // Pushed by the interpreter's own invoke path, whose arguments live in traced buffers.
    bool managed_entry = false;
    MethodCode code;
    std::vector<Value> registers;
    uint32_t pc = 0;

    bool has_result = false;
    Value result;

    bool has_exception = false;
    Value exception;

    Value& reg(uint32_t index) {
        if (index >= registers.size()) return discardedRegister();
        return registers[index];
    }
    const Value& reg(uint32_t index) const {
        if (index >= registers.size()) return emptyRegister();
        return registers[index];
    }
    void setReg(uint32_t index, const Value& value) {
        if (index < registers.size()) registers[index] = value;
    }
    void setReg(uint32_t index, Value&& value) {
        if (index < registers.size()) registers[index] = std::move(value);
    }


    struct CachedInstruction {
        const uint16_t* code = nullptr;
        DecodedInstruction instruction;
    };

    // Optional decode table owned by the interpreter, one slot per code unit of this method.
    CachedInstruction* method_decoded = nullptr;

    const DecodedInstruction* instruction() {
        if (method_decoded != nullptr && pc < code.insns_size) {
            auto& slot = method_decoded[pc];
            if (slot.code == nullptr) {
                if (!InstructionDecoder::decode(code.insns, code.insns_size, pc, slot.instruction)) return nullptr;
                slot.code = code.insns;
            }
            return &slot.instruction;
        }
        // Frames are reused by depth. The code item and offset together identify an instruction.
        auto& slot = decoded_[pc % decoded_.size()];
        if (slot.code != code.insns || slot.instruction.pc != pc) {
            slot.code = nullptr;
            if (!InstructionDecoder::decode(code.insns, code.insns_size, pc, slot.instruction)) return nullptr;
            slot.code = code.insns;
        }
        return &slot.instruction;
    }

    bool validRegister(uint32_t index) const { return index < registers.size(); }

private:
    static Value& discardedRegister();
    static const Value& emptyRegister();
    std::array<CachedInstruction, 256> decoded_{};
};

// 调用栈：按需复用 CallFrame，避免每次调用都分配
class StackMachine {
public:
    explicit StackMachine(int max_depth = 512);
    ~StackMachine();

    CallFrame* push(const MethodInfo& method, const MethodCode& code, const DexFile& dex);
    void pop();

    CallFrame* current();
    const CallFrame* current() const;
    // Frame storage by index, including reused frames above depth(); null past the end.
    CallFrame* frameAt(size_t index) { return index < frames_.size() ? frames_[index].get() : nullptr; }
    size_t allocatedFrames() const { return frames_.size(); }
    bool isConstructing(const std::string& class_name, JavaObject* defining_loader = nullptr) const;

    int depth() const { return static_cast<int>(depth_); }
    int maxDepth() const { return max_depth_; }
    bool empty() const { return depth_ == 0; }
    bool full() const { return depth_ >= static_cast<size_t>(max_depth_); }

    void reset();

private:
    std::vector<std::unique_ptr<CallFrame>> frames_;
    size_t depth_ = 0;
    int max_depth_;
};

} // namespace tvbox
