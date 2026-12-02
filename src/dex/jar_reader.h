#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tvbox {

// ZIP/JAR 中的条目（来自中央目录）
struct JarEntry {
    std::string name;
    uint16_t method = 0;            // 0 = 存储, 8 = deflate
    uint16_t flags = 0;
    uint32_t crc32 = 0;
    uint32_t compressed_size = 0;
    uint32_t uncompressed_size = 0;
    uint32_t local_header_offset = 0;
};

// 只读 JAR/ZIP 读取器，用于从 TVBox 源包中取出 classes.dex。
// 内置 DEFLATE 解压，不依赖 zlib。
class JarReader {
public:
    JarReader() = default;

    bool openFile(const std::string& path);
    bool openMemory(std::vector<uint8_t> data);
    void clear();

    bool isOpen() const { return !entries_.empty(); }
    const std::string& lastError() const { return last_error_; }
    const std::vector<JarEntry>& entries() const { return entries_; }
    std::string sha256() const;
    std::string_view bytes() const { return {reinterpret_cast<const char*>(data_.data()), data_.size()}; }
    static bool isDexName(std::string_view name);

    const JarEntry* find(const std::string& name) const;
    bool contains(const std::string& name) const;

    // 解压单个条目
    bool extract(const JarEntry& entry, std::vector<uint8_t>& out) const;
    bool extract(const std::string& name, std::vector<uint8_t>& out) const;

    // 按 classes.dex、classes2.dex …… 顺序返回全部 dex 名称
    std::vector<std::string> dexNames() const;
    bool containsDex() const { return !dexNames().empty(); }

    // 解出全部 dex，返回成功解出的个数
    size_t extractAllDex(std::vector<std::vector<uint8_t>>& out) const;

private:
    bool parseCentralDirectory();
    uint16_t readU2(size_t offset) const;
    uint32_t readU4(size_t offset) const;

    std::vector<uint8_t> data_;
    std::string path_;
    mutable std::string last_error_;    // extract() 为 const，错误信息仍需可写
    std::vector<JarEntry> entries_;
};

// 便捷函数：打开 jar 并取出全部 dex
bool loadDexFromJar(const std::string& jar_path,
                    std::vector<std::vector<uint8_t>>& dex_list,
                    std::string* error = nullptr);

} // namespace tvbox
