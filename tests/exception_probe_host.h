#pragma once

#include "interpreter/bytecode_interpreter.h"

namespace tvbox {
// Direct builtin calls leave Java exceptions pending until a DEX frame handles them.
// lastError() is a separate host error channel, not the Java exception type.
struct ExceptionProbeHost final : BytecodeInterpreter {
    using BytecodeInterpreter::BytecodeInterpreter;
    std::string exception;
    void throwException(const std::string& type, const std::string& message) override {
        exception = type;
        BytecodeInterpreter::throwException(type, message);
    }
};
} // namespace tvbox
