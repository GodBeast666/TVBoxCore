#include <iostream>
#include <string>
#include <vector>

#include "http/dns_message.h"

namespace {

std::string reply(uint16_t type, const std::string& data) {
    auto packet = tvbox::dns::query("example.com", type);
    packet[2] = static_cast<char>(0x81);
    packet[3] = static_cast<char>(0x80);
    packet[7] = 2;
    const auto alias_offset = packet.size() + 12;
    packet.append("\xc0\x0c\0\x05\0\x01\0\0\0\x3c\0\x08", 12);
    packet.append("\x05" "alias\xc0\x0c", 8);
    packet.push_back(static_cast<char>(0xc0));
    packet.push_back(static_cast<char>(alias_offset));
    packet.push_back('\0');
    packet.push_back(static_cast<char>(type));
    packet.append("\0\x01\0\0\0\x3c\0", 7);
    packet.push_back(static_cast<char>(data.size()));
    packet.append(data);
    return packet;
}

} // namespace

int main() {
    using namespace tvbox::dns;
    const std::string ipv4("\x7f\0\0\x01", 4);
    const std::string ipv6("\x20\x01\x0d\xb8\0\0\0\0\0\0\0\0\0\0\0\x01", 16);
    const auto packet = reply(kA, ipv4);
    auto truncated = packet;
    truncated.pop_back();
    auto wrong_rcode = packet;
    wrong_rcode[3] = static_cast<char>(0x83);
    auto wrong_id = packet;
    wrong_id[1] = 1;
    if (query("Example.Com.", kA) != query("example.com", kA) ||
        !query("example..com", kA).empty() ||
        addresses(packet, "example.com", kA) != std::vector<std::string>{ipv4} ||
        addresses(reply(kAaaa, ipv6), "example.com", kAaaa) != std::vector<std::string>{ipv6} ||
        !addresses(packet, "other.com", kA).empty() || !addresses(packet, "example.com", kAaaa).empty() ||
        !addresses(wrong_id, "example.com", kA).empty() || !addresses(wrong_rcode, "example.com", kA).empty() ||
        !addresses(truncated, "example.com", kA).empty()) {
        std::cerr << "DNS wire format probe failed\n";
        return 1;
    }
    return 0;
}
