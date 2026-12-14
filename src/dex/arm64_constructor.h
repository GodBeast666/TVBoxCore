#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>
namespace tvbox {
class Arm64Elf;
struct Arm64EntryArg { uint64_t value; bool reference; };
struct Arm64InitArgs { std::vector<Arm64EntryArg> arguments; std::string static_owner; bool boolean_result = false; };
struct Arm64ClassArgument { std::string descriptor; };
// The JNI entry receiver is distinct from local reference IDs and null.
struct Arm64ReceiverArgument {};
using Arm64Arguments = std::vector<std::variant<int32_t, int64_t, uint64_t, double, std::string, bool, Arm64ClassArgument, Arm64ReceiverArgument>>;
Arm64Arguments::value_type decodeArm64Reference(uint64_t handle, bool is_static,
    const std::vector<std::string>& classes, const std::vector<std::string>& strings);
// Zero denotes the native entry receiver, not a null jobject.
uint64_t arm64ReceiverId(uint64_t handle, bool is_static);
struct Arm64InstanceFields {
    // Dispatch the exact declaring class, preserving both Java arguments.
    std::function<void(const std::string&, uint64_t, uint64_t)> nonvirtualInit;
    std::function<std::string(const std::string&, const std::string&, const std::string&, bool)> resolve;
    std::function<void(uint64_t, const std::string&, const std::optional<std::string>&)> setString;
    std::function<uint64_t(const std::string&, const std::string&, const std::string&, const Arm64Arguments&)> callStatic;
    std::function<void(uint64_t, const std::string&, uint64_t)> setReference;
    std::function<bool(uint64_t, const std::string&)> getBoolean;
    std::function<uint64_t(uint64_t, const std::string&)> getReference;
    std::function<bool(const std::string&, const std::string&)> getStaticBoolean;
    std::function<int32_t(const std::string&, const std::string&)> getStaticInt;
    std::function<uint64_t(const std::string&, const std::string&)> getStaticReference;
    std::function<void(const std::string&, const std::string&, uint64_t)> setStaticReference;
    std::function<void(uint64_t, const std::string&, bool)> setBoolean;
    std::function<uint64_t(uint64_t, const std::string&, const std::string&, const std::string&, const Arm64Arguments&)> callObject;
    std::function<uint64_t(const std::string&)> retainString;
    std::function<int32_t(uint64_t, const std::string&, const std::string&, const std::string&, const Arm64Arguments&)> callScalar;
    std::function<void(uint64_t, const std::string&, const std::string&, const std::string&, const Arm64Arguments&)> callVoid;
    std::function<uint64_t(int32_t, const std::string&, const Arm64Arguments&)> newObjectArray;
    std::function<void(uint64_t, int32_t, const Arm64Arguments&)> setObjectArrayElement;
    std::function<uint64_t(uint64_t, int32_t)> objectArrayElement;
    std::function<uint32_t(uint64_t)> arrayLength;
    std::function<std::vector<int8_t>(uint64_t, int32_t, int32_t)> byteArrayRegion;
    std::function<bool(uint64_t, const std::string&)> isInstance;
    std::function<uint64_t(const std::string&)> allocObject;
    std::function<void(uint64_t, const std::string&, const std::string&, const Arm64Arguments&)> constructObject;
    std::function<void(const std::string&, const std::string&)> throwNew;
    std::function<bool()> exceptionCheck;
    std::function<uint64_t()> exceptionOccurred;
    std::function<void()> exceptionClear;
    std::function<bool(const Arm64Arguments&, bool)> monitor;
    std::function<uint64_t(uint64_t, const std::string&, const std::string&, const std::string&, const Arm64Arguments&)> callNonvirtualObject;
    std::function<uint64_t(const std::string&)> retainClassObject;
};
// Executes a supported JNI entry in a private AArch64 address space.
// The callback performs the DEX constructor call requested by the guest.
bool runArm64Method(const Arm64Elf& elf, const std::string& symbol, std::optional<int32_t> argument, std::optional<Arm64InitArgs> init,
    const std::function<void(const std::string&, std::optional<int32_t>)>& callParent, const Arm64InstanceFields& fields, uint64_t* object_result);
}
