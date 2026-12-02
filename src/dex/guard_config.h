#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace tvbox {

class GuardConfig {
public:
    static std::optional<GuardConfig> fromArm64Library(const std::vector<uint8_t>& elf);
    std::optional<std::string> decrypt(const std::string& input) const;

private:
    std::array<uint8_t, 13> key_{};
};

} // namespace tvbox
