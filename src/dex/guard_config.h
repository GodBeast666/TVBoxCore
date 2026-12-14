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
    std::optional<std::string> encrypt(const std::string& input) const;
    std::optional<std::string> decrypt(const std::string& input) const;

private:
    void transform(std::string& bytes) const;
    std::array<uint8_t, 13> key_{};
};

} // namespace tvbox
