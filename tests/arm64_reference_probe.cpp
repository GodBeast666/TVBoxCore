#include "dex/arm64_constructor.h"
#include "dex/dex_bundle.h"
#include <stdexcept>

using namespace tvbox;

int main() {
    MethodInfo native{};
    native.class_name = "Lsample/网_盘;";
    native.name = "get$";
    native.descriptor = "([Ljava/lang/String;I)V";
    if (jniLongSymbol(native) != "Java_sample__07f51_1_076d8_get_00024___3Ljava_lang_String_2I") return 8;
    const auto decode = [](uint64_t handle, bool is_static = false) {
        return decodeArm64Reference(handle, is_static, {"LExample;"}, {"sample"});
    };
    if (!std::holds_alternative<Arm64ReceiverArgument>(decode(1))) return 1;
    if (std::get<uint64_t>(decode(0)) != 0 || std::get<uint64_t>(decode(0x400000001ULL)) != 1) return 2;
    if (std::get<std::string>(decode(16)) != "sample") return 3;
    if (std::get<Arm64ClassArgument>(decode(0x100000000ULL, true)).descriptor != "LExample;") return 4;
    for (uint64_t handle : {1ULL, 15ULL, 17ULL, 0x100000001ULL, 0x400000000ULL, 0x500000000ULL}) {
        try {
            decode(handle, true);
            return 5;
        } catch (const std::runtime_error&) {}
    }
    if (arm64ReceiverId(1, false) != 0 || arm64ReceiverId(0x400000007ULL, true) != 7) return 6;
    for (uint64_t handle : {0ULL, 1ULL, 16ULL, 0x100000000ULL, 0x400000000ULL, 0x500000000ULL}) {
        try {
            arm64ReceiverId(handle, true);
            return 7;
        } catch (const std::runtime_error&) {}
    }
    return 0;
}
