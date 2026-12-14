// R3: native bridge for methods registered through JNI_OnLoad + RegisterNatives.
//
// 166 (and other 加固壳) declare `native` methods in DEX with no bytecode; the
// implementing entry points do NOT exist as `Java_*` exported symbols. The
// library only exports `JNI_OnLoad`, and registers its entries dynamically.
// `runArm64Method` looks up an exported symbol and therefore always misses.
//
// This helper drives the same guest library through `runArm64LoaderIO`-style
// execution: load the ELF, call `JNI_OnLoad`, capture the `RegisterNatives`
// table, then invoke the registered entry for the requested method.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace tvbox {

struct Arm64RegisteredMethod {
    std::string name;
    std::string signature;
};

// Describes what the guest produced during one registered-method invocation.
struct Arm64RegisteredCall {
    // Returned object handle for reference-returning methods (0 = null).
    uint64_t object = 0;
    // Name of the Java class the guest asked to load, when it reached a
    // DexClassLoader lookup (the decrypt-to-dex handoff point).
    std::string requested_class;
    // Generated archive bytes when the guest produced a container in its VFS.
    std::vector<uint8_t> archive;
}

// Callbacks the host supplies so the guest can touch real interpreter state.
struct Arm64RegisteredHooks {
    // Resolve a guest class/instance handle to a host Value index (>=1), 0 = null.
    std::function<uint64_t()> nullMessage;
};

// Returns true when the library exports JNI_OnLoad and the requested
// name+signature was registered through RegisterNatives.
bool runArm64RegisteredMethod(std::vector<uint8_t> elf, const std::string& name,
                              const std::string& signature, Arm64RegisteredCall& result,
                              const std::vector<uint8_t>& stream_input = {},
                              const std::string& guest_cache_dir = "/data/local/tmp",
                              const std::string& package_name = "com.fongmi.android.tv");

// Lists what a library registers, without invoking an entry. Useful for diagnostics.
std::vector<Arm64RegisteredMethod> listArm64RegisteredMethods(std::vector<uint8_t> elf,
                                                             const std::string& package_name);

} // namespace tvbox
