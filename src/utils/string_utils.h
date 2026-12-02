#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace tvbox {
namespace str {

// ---------------- 基础处理 ----------------

std::string trim(const std::string& s);
std::string trimLeft(const std::string& s);
std::string trimRight(const std::string& s);

std::string toLower(const std::string& s);
std::string toUpper(const std::string& s);
char16_t upperCodeUnit(char16_t value);
char16_t lowerCodeUnit(char16_t value);
bool isLetterOrDigit(char16_t value);

bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);
bool contains(const std::string& s, const std::string& sub);

int indexOf(const std::string& s, const std::string& sub, int from = 0);
int lastIndexOf(const std::string& s, const std::string& sub);

std::string replaceAll(const std::string& s, const std::string& from, const std::string& to);
std::string replaceFirst(const std::string& s, const std::string& from, const std::string& to);

// 按分隔串切分（from 为空时按单字符切分）
std::vector<std::string> split(const std::string& s, const std::string& sep);
std::string join(const std::vector<std::string>& parts, const std::string& sep);

std::string repeat(const std::string& s, int times);

// ---------------- 数值转换 ----------------

int32_t parseInt(const std::string& s, int32_t def = 0);
int64_t parseLong(const std::string& s, int64_t def = 0);
double parseDouble(const std::string& s, double def = 0.0);
bool parseBool(const std::string& s, bool def = false);

// Java 风格的数字转字符串（整数带 .0，指数用 E）
std::string formatDouble(double value);
std::string formatFloat(float value);

bool isDigits(const std::string& s);

// ---------------- UTF-8 / UTF-16 ----------------

// UTF-8 字节串转为码点个数（不是字节数）
size_t utf8Length(const std::string& s);

// UTF-16 代码单元个数，等价于 Java 的 String.length()
size_t utf16Length(const std::string& s);

std::u16string utf8ToUtf16(const std::string& s);
std::string utf16ToUtf8(const std::u16string& s);
std::string normalizeUtf8Surrogates(const std::string& s);

// 截取前 n 个码点
std::string utf8Substr(const std::string& s, size_t start, size_t count);

// 校验是否为合法 UTF-8
bool isValidUtf8(const std::string& s);

// ---------------- 编解码 ----------------

std::string urlEncode(const std::string& s);
std::string urlDecode(const std::string& s);

std::string base64Encode(const uint8_t* data, size_t len);
std::string base64Encode(const std::string& s);
bool base64Decode(const std::string& in, std::string& out);

std::string hexEncode(const uint8_t* data, size_t len);
bool hexDecode(const std::string& in, std::string& out);

// ---------------- 网页抓地址 ----------------

// 从网页文本里挖出 http(s) 地址，按"像不像配置接口"排序后返回。
// 用于导航页：真正的接口地址藏在页面的 data-clipboard-text / onclick / href 里。
std::vector<std::string> extractUrls(const std::string& text, size_t limit = 12);

// 判断一段文本像不像 TVBox 配置（JSON 且含 sites/urls/spider 之一）
bool looksLikeConfig(const std::string& text);

// 从二进制 body（如伪装成 JPEG 的配置文件）里提取嵌入的 TVBox 配置 JSON。
// 策略：
//   1. 如果 body 本身以 '{' 开头（UTF-8 JSON），直接返回。
//   2. 扫描 body 中所有长度 ≥ 200 的 Base64 段，尝试解码后检测是否为配置。
//   3. 扫描 body 中首个 '{' 至末尾的原始字节，尝试 UTF-8 解析。
// 成功返回配置 JSON 字符串，失败返回空串。
std::string extractBase64Config(const std::string& body);

} // namespace str
} // namespace tvbox
