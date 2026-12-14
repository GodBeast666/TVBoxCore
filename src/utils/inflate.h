#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace tvbox {

// 解压 RAW DEFLATE 数据流（RFC 1951，不带 zlib 头）。
// 返回值：成功 true；数据损坏或截断时返回 false，output 内容未定义。
bool inflateRaw(const uint8_t* input, size_t input_size, std::vector<uint8_t>& output,
                size_t size_hint = 0);

// 解压带 zlib 头（RFC 1950，0x78 开头）的数据流
bool inflateZlib(const uint8_t* input, size_t input_size, std::vector<uint8_t>& output,
                 size_t size_hint = 0);

} // namespace tvbox
