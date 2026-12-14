#include "dex/arm64_constructor.h"
#include "dex/jni_cpu.h"
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>

using namespace tvbox;

static bool cpuTests(const Arm64Elf& elf) {
    using namespace tvbox::jni64;
    auto address = [&](const char* name) {
        for (size_t i = 0; i < elf.symbols().size(); ++i)
            if (elf.name(i) == name) return base + elf.symbols()[i].value;
        throw std::runtime_error("missing test label");
    };
    Cpu cpu(elf);
    auto run = [&](uint64_t pc) {
        for (int i = 0; i < 16; ++i) if (!(pc = cpu.step(pc))) return;
        throw std::runtime_error("test did not return");
    };
    const auto scalar = address("scalar_test");
    auto check = [&](double number, uint32_t result, bool unordered, bool negative, bool zero) {
        uint64_t raw;
        std::memcpy(&raw, &number, sizeof(raw));
        cpu.setDouble(raw);
        run(scalar);
        return cpu.reg(X0) == result && cpu.reg(X1) == unordered && cpu.reg(X2) == negative && cpu.reg(X3) == zero;
    };
    if (!check(2.9, 2, false, false, false) || !check(-1.8, 0xffffffff, false, true, false) ||
        !check(-0.0, 0, false, false, true) || !check(2147483648.0, 0x7fffffff, false, false, false) ||
        !check(-1e30, 0x80000000, false, true, false) ||
        !check(std::numeric_limits<double>::quiet_NaN(), 0, true, false, false)) return false;
    cpu.word(env, 0x12345678);
    cpu.set(X0, env); cpu.set(X1, env + 1); cpu.set(X2, env + 2); cpu.set(X3, env + 4);
    run(address("lane_test"));
    uint64_t data;
    cpu.read(env, &data, sizeof(data));
    if (data != 0x123412345678ULL || cpu.reg(X4) != 0x56 || cpu.reg(X5) != 0x78 ||
        cpu.reg(X6) != 0x1234000000000000ULL) return false;
    Cpu other(elf);
    other.read(env, &data, sizeof(data));
    if (data) return false;
    auto rejects = [](auto action, const char* reason) {
        try { action(); } catch (const std::runtime_error& e) { return std::strstr(e.what(), reason) != nullptr; }
        return false;
    };
    return rejects([&] { cpu.word(scalar, 0); }, "write outside") &&
           rejects([&] { cpu.word(env + 0x1ffff, 0); }, "write outside") &&
           rejects([&] { cpu.step(env); }, "invalid JNI instruction address") &&
           rejects([&] { cpu.step(scalar + 1); }, "invalid JNI instruction address") &&
           rejects([&] { cpu.step(address("invalid_test")); }, "unsupported JNI instruction 00000000");
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> image(std::istreambuf_iterator<char>{input}, {});
    if (image.empty()) return 2;
    Arm64InstanceFields fields{};
    bool enabled = false;
    int monitors = 0;
    fields.resolve = [](const auto& owner, const auto& name, const auto& type, bool is_static) {
        if (is_static || owner != "Lsample/Base;" || name != "enabled" || type != "Z")
            throw std::runtime_error("wrong field");
        return owner + "->" + name + ":" + type;
    };
    fields.setBoolean = [&](uint64_t receiver, const auto& key, bool value) {
        if (receiver != 7 || key != "Lsample/Base;->enabled:Z") throw std::runtime_error("wrong target");
        enabled = value;
    };
    fields.getBoolean = [&](uint64_t receiver, const auto&) { return receiver == 7 && enabled; };
    fields.monitor = [&](const auto& values, bool enter) {
        if (std::get<uint64_t>(values.at(0)) != 7 || enter != (monitors == 0)) return false;
        ++monitors;
        return true;
    };
    fields.callStatic = [](const auto& owner, const auto& name, const auto& signature, const auto& values) {
        if (owner != "Lsample/Base;" || name != "scale" || signature != "(D)D" || std::get<double>(values.at(0)) != 1.25)
            throw std::runtime_error("wrong double argument");
        const double number = 2.5;
        uint64_t bits;
        std::memcpy(&bits, &number, sizeof(bits));
        return bits;
    };
    fields.callNonvirtualObject = [&](uint64_t receiver, const auto& owner, const auto& name,
                                       const auto& signature, const auto& values) -> uint64_t {
        if (receiver != 7 || owner != "Lsample/Base;" || name != "pick" || monitors != 1 ||
            signature != "(DLjava/lang/Object;)Ljava/lang/Object;" || std::get<double>(values.at(0)) != 2.5 ||
            !std::holds_alternative<Arm64ReceiverArgument>(values.at(1))) return 0;
        return 9;
    };
    Arm64InitArgs init;
    init.arguments.push_back({7, true});
    uint64_t result = 0;
    const Arm64Elf elf(std::move(image));
    if (!cpuTests(elf)) return 5;
    if (!runArm64Method(elf, "bridge_test", {}, init, {}, fields, &result)) return 3;
    return enabled && monitors == 2 && result == 9 ? 0 : 4;
}
