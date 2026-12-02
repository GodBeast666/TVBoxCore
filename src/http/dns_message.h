#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tvbox::dns {

constexpr uint16_t kA = 1;
constexpr uint16_t kAaaa = 28;

std::string query(std::string_view hostname, uint16_t type);
std::vector<std::string> addresses(std::string_view reply, std::string_view hostname, uint16_t type);

} // namespace tvbox::dns
