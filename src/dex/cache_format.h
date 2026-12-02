#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace tvbox::cache_format {

// Native little-endian, versioned disk format; no process pointers are serialized.
inline void appendBlock(std::string& out, std::string_view data) {
    const auto size = static_cast<uint32_t>(data.size());
    out.append(reinterpret_cast<const char*>(&size), sizeof(size));
    out.append(data);
}

inline bool takeBlock(std::string_view& in, std::string_view& data) {
    uint32_t size;
    if (in.size() < sizeof(size)) return false;
    std::memcpy(&size, in.data(), sizeof(size));
    in.remove_prefix(sizeof(size));
    if (size > in.size()) return false;
    data = in.substr(0, size);
    in.remove_prefix(size);
    return true;
}

template<class T> void appendVector(std::string& out, const std::vector<T>& values) {
    static_assert(std::is_trivially_copyable_v<T>);
    appendBlock(out, values.empty() ? std::string_view{} : std::string_view(
        reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T)));
}

template<class T> bool takeVector(std::string_view& in, std::vector<T>& out, size_t limit) {
    std::string_view data;
    if (!takeBlock(in, data) || data.size() % sizeof(T) || data.size()/sizeof(T) > limit) return false;
    out.resize(data.size()/sizeof(T));
    if (!out.empty()) std::memcpy(out.data(), data.data(), data.size());
    return true;
}

} // namespace tvbox::cache_format
