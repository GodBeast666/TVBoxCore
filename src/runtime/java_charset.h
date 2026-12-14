#pragma once

#include <optional>
#include <string>

namespace tvbox {

// Empty strings are valid conversions. nullopt indicates an unsupported charset.
std::optional<std::string> encodeJavaText(const std::string& utf8, const std::string& name);
std::optional<std::string> decodeJavaText(std::string bytes, const std::string& name);

} // namespace tvbox
