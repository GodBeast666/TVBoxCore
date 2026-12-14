#include "dex/jar_reader.h"

#include <algorithm>

#include "utils/crypto_utils.h"
#include "utils/file_utils.h"
#include "utils/inflate.h"
#include "utils/logger.h"

namespace tvbox {

namespace {

const char* kLogTag = "jar";

constexpr uint32_t kEndOfCentralDirSignature = 0x06054b50;
constexpr uint32_t kCentralDirSignature = 0x02014b50;
constexpr uint32_t kLocalHeaderSignature = 0x04034b50;
constexpr uint16_t kStored = 0;
constexpr uint16_t kDeflate = 8;

// 单个条目解压上限，防止 zip bomb 拖垮进程
constexpr size_t kMaxEntrySize = 256u << 20;

} // namespace

bool JarReader::isDexName(std::string_view name) {
    if (name.size() < 11) return false;     // classes.dex 最短
    if (name.compare(0, 7, "classes") != 0) return false;
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".dex") != 0) return false;

    // 只接受 classes.dex 与 classesN.dex，排除子目录下的同名文件
    const auto middle = name.substr(7, name.size() - 11);
    if (middle.empty()) return true;
    return std::all_of(middle.begin(), middle.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

uint16_t JarReader::readU2(size_t offset) const {
    if (offset + 2 > data_.size()) return 0;
    return static_cast<uint16_t>(data_[offset] | (data_[offset + 1] << 8));
}

uint32_t JarReader::readU4(size_t offset) const {
    if (offset + 4 > data_.size()) return 0;
    return static_cast<uint32_t>(data_[offset]) |
           (static_cast<uint32_t>(data_[offset + 1]) << 8) |
           (static_cast<uint32_t>(data_[offset + 2]) << 16) |
           (static_cast<uint32_t>(data_[offset + 3]) << 24);
}

void JarReader::clear() {
    data_.clear();
    entries_.clear();
    last_error_.clear();
    path_.clear();
}

bool JarReader::openFile(const std::string& path) {
    clear();
    path_ = path;

    if (!fsutil::readFileBytes(path, data_)) {
        last_error_ = "无法读取文件：" + path;
        return false;
    }
    return parseCentralDirectory();
}

bool JarReader::openMemory(std::vector<uint8_t> data) {
    clear();
    data_ = std::move(data);
    return parseCentralDirectory();
}

std::string JarReader::sha256() const {
    return crypto::sha256Bytes(bytes());
}

bool JarReader::parseCentralDirectory() {
    entries_.clear();

    if (data_.size() < 22) {
        last_error_ = "文件太小，不是合法的 ZIP";
        return false;
    }
    if (data_.size() > kMaxEntrySize) {
        last_error_ = "JAR 体积超过限制";
        return false;
    }

    // 从尾部向前找 End Of Central Directory（最多回退 64KB + 22）
    size_t tail_start = 0;
    const size_t max_back = 65557;
    if (data_.size() > max_back) tail_start = data_.size() - max_back;

    size_t eocd = std::string::npos;
    for (size_t i = data_.size() - 22 + 1; i-- > tail_start;) {
        if (readU4(i) == kEndOfCentralDirSignature) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }

    if (eocd == std::string::npos) {
        last_error_ = "未找到 ZIP 中央目录（EOCD）";
        return false;
    }

    const uint16_t entry_count = readU2(eocd + 10);
    const uint32_t central_offset = readU4(eocd + 16);

    if (central_offset >= data_.size()) {
        last_error_ = "中央目录偏移非法";
        return false;
    }

    size_t cursor = central_offset;
    for (uint16_t i = 0; i < entry_count; ++i) {
        if (cursor + 46 > data_.size()) {
            last_error_ = "中央目录被截断";
            return false;
        }
        if (readU4(cursor) != kCentralDirSignature) {
            last_error_ = "中央目录签名错误";
            return false;
        }

        JarEntry entry;
        entry.flags = readU2(cursor + 8);
        entry.method = readU2(cursor + 10);
        entry.crc32 = readU4(cursor + 16);
        entry.compressed_size = readU4(cursor + 20);
        entry.uncompressed_size = readU4(cursor + 24);
        const uint16_t name_len = readU2(cursor + 28);
        const uint16_t extra_len = readU2(cursor + 30);
        const uint16_t comment_len = readU2(cursor + 32);
        entry.local_header_offset = readU4(cursor + 42);

        if (cursor + 46 + name_len > data_.size()) {
            last_error_ = "条目名称越界";
            return false;
        }
        entry.name.assign(reinterpret_cast<const char*>(data_.data() + cursor + 46), name_len);

        entries_.push_back(entry);
        cursor += 46u + name_len + extra_len + comment_len;
    }

    if (entries_.empty()) {
        last_error_ = "JAR 中没有任何条目";
        return false;
    }

    TVBOX_LOGD(kLogTag, "打开 %s：%zu 个条目", path_.empty() ? "(内存)" : path_.c_str(),
               entries_.size());
    return true;
}

const JarEntry* JarReader::find(const std::string& name) const {
    for (const auto& entry : entries_) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

bool JarReader::contains(const std::string& name) const {
    return find(name) != nullptr;
}

bool JarReader::extract(const JarEntry& entry, std::vector<uint8_t>& out) const {
    out.clear();

    if (entry.uncompressed_size > kMaxEntrySize) {
        last_error_ = "条目解压后体积超过限制：" + entry.name;
        return false;
    }

    const size_t local = entry.local_header_offset;
    if (local + 30 > data_.size() || readU4(local) != kLocalHeaderSignature) {
        last_error_ = "本地文件头非法：" + entry.name;
        return false;
    }

    const uint16_t name_len = readU2(local + 26);
    const uint16_t extra_len = readU2(local + 28);
    const size_t data_offset = local + 30 + name_len + extra_len;

    if (data_offset + entry.compressed_size > data_.size()) {
        last_error_ = "条目数据越界：" + entry.name;
        return false;
    }

    const uint8_t* source = data_.data() + data_offset;

    if (entry.method == kStored) {
        out.assign(source, source + entry.compressed_size);
        return true;
    }

    if (entry.method == kDeflate) {
        if (!inflateRaw(source, entry.compressed_size, out, entry.uncompressed_size)) {
            last_error_ = "DEFLATE 解压失败：" + entry.name;
            return false;
        }
        return true;
    }

    last_error_ = "不支持的压缩方式 " + std::to_string(entry.method) + "：" + entry.name;
    return false;
}

bool JarReader::extract(const std::string& name, std::vector<uint8_t>& out) const {
    const JarEntry* entry = find(name);
    if (entry == nullptr) {
        last_error_ = "条目不存在：" + name;
        out.clear();
        return false;
    }
    return extract(*entry, out);
}

std::vector<std::string> JarReader::dexNames() const {
    std::vector<std::string> names;
    for (const auto& entry : entries_) {
        if (isDexName(entry.name)) {
            names.push_back(entry.name);
        }
    }

    // classes.dex 在前，其余按编号排序
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return a.size() < b.size();
        return a < b;
    });
    return names;
}

size_t JarReader::extractAllDex(std::vector<std::vector<uint8_t>>& out) const {
    out.clear();

    size_t success = 0;
    for (const auto& name : dexNames()) {
        std::vector<uint8_t> dex;
        if (extract(name, dex) && !dex.empty()) {
            out.push_back(std::move(dex));
            ++success;
        } else {
            TVBOX_LOGW(kLogTag, "跳过 %s：%s", name.c_str(), last_error_.c_str());
        }
    }
    return success;
}

bool loadDexFromJar(const std::string& jar_path,
                    std::vector<std::vector<uint8_t>>& dex_list,
                    std::string* error) {
    dex_list.clear();

    JarReader reader;
    if (!reader.openFile(jar_path)) {
        if (error != nullptr) *error = reader.lastError();
        return false;
    }

    if (reader.extractAllDex(dex_list) == 0) {
        if (error != nullptr) {
            *error = reader.containsDex() ? "所有 dex 解压失败" : "JAR 中不含 classes.dex";
        }
        return false;
    }

    return true;
}

} // namespace tvbox
