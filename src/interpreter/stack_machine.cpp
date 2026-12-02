#include "interpreter/stack_machine.h"

namespace tvbox {

void CallFrame::reset(const MethodInfo& method_info, const MethodCode& method_code,
                      const DexFile& dex_file) {
    method = &method_info;
    dex = &dex_file;
    defining_loader = nullptr;
    managed_entry = false;
    method_decoded = nullptr;
    code = method_code;
    pc = 0;

    registers.assign(code.registers_size, Value());
    has_result = false;
    result = Value();
    has_exception = false;
    exception = Value();
}

Value& CallFrame::discardedRegister() {
    static thread_local Value dummy; // 越界时返回一个可写但会被丢弃的槽位
    dummy = Value();
    return dummy;
}

const Value& CallFrame::emptyRegister() {
    static const Value empty;
    return empty;
}

StackMachine::StackMachine(int max_depth)
    : max_depth_(max_depth < 8 ? 8 : max_depth) {}

StackMachine::~StackMachine() = default;

CallFrame* StackMachine::push(const MethodInfo& method, const MethodCode& code,
                              const DexFile& dex) {
    if (depth_ >= static_cast<size_t>(max_depth_)) return nullptr;

    if (depth_ == frames_.size()) {
        frames_.push_back(std::make_unique<CallFrame>());
    }

    CallFrame* frame = frames_[depth_].get();
    frame->reset(method, code, dex);
    ++depth_;
    return frame;
}

void StackMachine::pop() {
    if (depth_ == 0) return;
    --depth_;
}

CallFrame* StackMachine::current() {
    if (depth_ == 0) return nullptr;
    return frames_[depth_ - 1].get();
}

const CallFrame* StackMachine::current() const {
    if (depth_ == 0) return nullptr;
    return frames_[depth_ - 1].get();
}

bool StackMachine::isConstructing(const std::string& class_name, JavaObject* defining_loader) const {
    for (size_t i = 0; i < depth_; ++i) {
        const auto& method = *frames_[i]->method;
        if (method.class_name == class_name && method.name == "<init>" &&
            (defining_loader == nullptr || frames_[i]->defining_loader == defining_loader)) return true;
    }
    return false;
}

void StackMachine::reset() {
    depth_ = 0;
}

} // namespace tvbox
