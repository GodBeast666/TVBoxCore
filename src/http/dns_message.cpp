#include "http/dns_message.h"

#include <algorithm>
#include <unordered_set>

#include "utils/string_utils.h"

namespace tvbox::dns {
namespace {

constexpr size_t kHeaderSize = 12;
constexpr uint16_t kInternet = 1;
constexpr uint16_t kCname = 5;

std::string normalize(std::string_view name) {
    if (!name.empty() && name.back() == '.') name.remove_suffix(1);
    return str::toLower(std::string(name));
}

void appendU16(std::string& bytes, uint16_t number) {
    bytes.push_back(static_cast<char>(number >> 8));
    bytes.push_back(static_cast<char>(number & 0xff));
}

uint16_t readU16(std::string_view bytes, size_t offset) {
    return (static_cast<unsigned char>(bytes[offset]) << 8) |
           static_cast<unsigned char>(bytes[offset + 1]);
}

bool readName(std::string_view bytes, size_t& offset, std::string& name) {
    size_t cursor = offset;
    bool compressed = false;
    name.clear();
    for (unsigned steps = 0; steps < 128 && cursor < bytes.size(); ++steps) {
        const auto length = static_cast<unsigned char>(bytes[cursor++]);
        if (length == 0) {
            if (!compressed) offset = cursor;
            return true;
        }
        if ((length & 0xc0) == 0xc0) {
            if (cursor >= bytes.size()) return false;
            const size_t pointer = ((length & 0x3f) << 8) | static_cast<unsigned char>(bytes[cursor++]);
            if (pointer >= cursor - 2) return false;
            if (!compressed) offset = cursor;
            compressed = true;
            cursor = pointer;
            continue;
        }
        if (length > 63 || length > bytes.size() - cursor) return false;
        if (!name.empty()) name.push_back('.');
        name.append(bytes.substr(cursor, length));
        if (name.size() > 253) return false;
        cursor += length;
    }
    return false;
}

struct Answer {
    std::string name;
    std::string value;
    bool alias;
};

} // namespace

std::string query(std::string_view hostname, uint16_t type) {
    const auto name = normalize(hostname);
    if (name.empty() || name.size() > 253 || name.back() == '.') return {};
    std::string bytes;
    for (const uint16_t value : {0, 0x0100, 1, 0, 0, 0}) appendU16(bytes, value);
    size_t start = 0;
    while (start < name.size()) {
        const auto dot = name.find('.', start);
        const auto end = dot == name.npos ? name.size() : dot;
        const auto label = std::string_view(name).substr(start, end - start);
        if (label.empty() || label.size() > 63 || std::any_of(label.begin(), label.end(), [](unsigned char ch) {
                return ch <= 0x20 || ch >= 0x7f || ch == '\\' || ch == '/';
            })) return {};
        bytes.push_back(static_cast<char>(label.size()));
        bytes.append(label);
        start = end + 1;
    }
    bytes.push_back('\0');
    appendU16(bytes, type);
    appendU16(bytes, kInternet);
    return bytes;
}

std::vector<std::string> addresses(std::string_view reply, std::string_view hostname, uint16_t type) {
    if (reply.size() < kHeaderSize || reply.size() > 65535 || readU16(reply, 0) != 0 ||
        (readU16(reply, 2) & 0xfa0f) != 0x8000 || readU16(reply, 4) != 1) return {};

    const auto expected = normalize(hostname);
    size_t offset = kHeaderSize;
    std::string name;
    if (!readName(reply, offset, name) || str::toLower(name) != expected || reply.size() - offset < 4 ||
        readU16(reply, offset) != type || readU16(reply, offset + 2) != kInternet) return {};
    offset += 4;

    std::vector<Answer> answers;
    const size_t length = type == kA ? 4 : 16;
    for (uint16_t count = readU16(reply, 6); count != 0; --count) {
        if (!readName(reply, offset, name) || reply.size() - offset < 10) return {};
        const auto answer_type = readU16(reply, offset);
        const auto answer_class = readU16(reply, offset + 2);
        const size_t size = readU16(reply, offset + 8);
        offset += 10;
        if (size > reply.size() - offset) return {};
        const auto end = offset + size;
        if (answer_class == kInternet && answer_type == type && size == length) {
            answers.push_back({str::toLower(name), std::string(reply.substr(offset, size)), false});
        } else if (answer_class == kInternet && answer_type == kCname) {
            std::string alias;
            if (!readName(reply, offset, alias) || offset != end) return {};
            answers.push_back({str::toLower(name), str::toLower(alias), true});
        }
        offset = end;
    }

    std::unordered_set<std::string> visited;
    std::vector<std::string> result;
    for (auto owner = expected; visited.insert(owner).second;) {
        std::string alias;
        for (const auto& answer : answers) {
            if (answer.name != owner) continue;
            if (answer.alias) alias = answer.value;
            else if (std::find(result.begin(), result.end(), answer.value) == result.end()) result.push_back(answer.value);
        }
        if (alias.empty()) break;
        owner = std::move(alias);
    }
    return result;
}

} // namespace tvbox::dns
