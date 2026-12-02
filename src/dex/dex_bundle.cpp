#include "dex/dex_bundle.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

#include "dex/jar_reader.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace tvbox {

namespace {

constexpr size_t kMaxEmbeddedDexArchiveSize = 64u << 20;

uint8_t decodeGuardByte(uint8_t byte) {
    switch (byte) {
        case 1: case 2: case 5: case 6: return static_cast<uint8_t>(byte ^ 7);
        default: return byte;
    }
}

bool hasGuardArchiveFooter(const std::vector<uint8_t>& bytes) {
    constexpr size_t footer_size = 22;
    constexpr size_t max_comment_size = 65535;
    if (bytes.size() < footer_size) return false;
    // The ZIP end record becomes PK 02 01 under this format's byte permutation.
    constexpr std::string_view signature = "PK\x02\x01";
    const auto last = bytes.size() - footer_size;
    const auto first = last - std::min(last, max_comment_size);
    for (size_t offset = last;; --offset) {
        if (std::equal(signature.begin(), signature.end(), bytes.begin() + offset)) {
            const auto read = [&](size_t field, size_t width) {
                uint32_t value = 0;
                for (size_t i = 0; i < width; ++i) {
                    value |= static_cast<uint32_t>(decodeGuardByte(bytes[offset + field + i])) << (8 * i);
                }
                return value;
            };
            const size_t directory = read(16, 4);
            const size_t directory_size = read(12, 4);
            if (read(20, 2) == last - offset && directory_size >= 46 &&
                directory < offset && directory_size == offset - directory &&
                bytes[directory] == 'P' && bytes[directory + 1] == 'K' &&
                bytes[directory + 2] == 6 && bytes[directory + 3] == 5) return true;
        }
        if (offset == first) return false;
    }
}

void appendBuiltinParents(const std::string& type, std::vector<std::string>& parents) {
    if (type == "Ljava/security/SecureRandom;") {
        parents.emplace_back("Ljava/util/Random;");
    } else if (type == "Lcom/github/catvod/net/OkDns;" || type == "Lokhttp3/dnsoverhttps/DnsOverHttps;") {
        parents.emplace_back("Lokhttp3/Dns;");
    } else if (type == "Ljava/lang/Class;") {
        parents.emplace_back("Ljava/io/Serializable;");
        parents.emplace_back("Ljava/lang/reflect/GenericDeclaration;");
        parents.emplace_back("Ljava/lang/reflect/Type;");
        parents.emplace_back("Ljava/lang/invoke/TypeDescriptor$OfField;");
        parents.emplace_back("Ljava/lang/constant/Constable;");
    } else if (type == "Ljava/lang/reflect/GenericDeclaration;") {
        parents.emplace_back("Ljava/lang/reflect/AnnotatedElement;");
    } else if (type == "Ljava/lang/reflect/ParameterizedType;" || type == "Ljava/lang/reflect/GenericArrayType;" ||
               type == "Ljava/lang/reflect/WildcardType;" ||
               type == "Ljava/lang/reflect/TypeVariable;") {
        parents.emplace_back("Ljava/lang/reflect/Type;");
    } else if (type == "Ljava/lang/invoke/TypeDescriptor$OfField;") {
        parents.emplace_back("Ljava/lang/invoke/TypeDescriptor;");
    } else if (type == "Ljava/lang/StringBuilder;" || type == "Ljava/lang/StringBuffer;") {
        parents.emplace_back("Ljava/lang/Appendable;");
        parents.emplace_back("Ljava/lang/CharSequence;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/lang/String;") {
        parents.emplace_back("Ljava/lang/CharSequence;");
        parents.emplace_back("Ljava/lang/Comparable;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/ArrayDeque;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/Deque;");
        parents.emplace_back("Ljava/lang/Cloneable;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Deque;") {
        parents.emplace_back("Ljava/util/Queue;");
    } else if (type == "Ljava/util/Collections$UnmodifiableList;") {
        parents.emplace_back("Ljava/util/List;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Collections$UnmodifiableCollection$1;") {
        parents.emplace_back("Ljava/util/Iterator;");
    } else if (type == "Ljava/util/Collections$EmptyMap;") {
        parents.emplace_back("Ljava/util/AbstractMap;");
        parents.emplace_back("Ljava/util/Map;");
    } else if (type == "Ljava/util/HashMap;") {
        parents.emplace_back("Ljava/util/AbstractMap;");
    } else if (type == "Ljava/util/AbstractMap;") {
        parents.emplace_back("Ljava/util/Map;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/ArrayList;" || type == "Ljava/util/Arrays$ArrayList;" ||
        type == "Ljava/util/Vector;" || type == "Ljava/util/AbstractSequentialList;") {
        parents.emplace_back("Ljava/util/AbstractList;");
    } else if (type == "Ljava/util/LinkedList;") {
        parents.emplace_back("Ljava/util/AbstractSequentialList;");
    } else if (type == "Ljava/util/Stack;") {
        parents.emplace_back("Ljava/util/Vector;");
    } else if (type == "Ljava/util/HashSet;" || type == "Ljava/util/TreeSet;") {
        parents.emplace_back("Ljava/util/AbstractSet;");
    } else if (type == "Ljava/util/LinkedHashSet;") {
        parents.emplace_back("Ljava/util/HashSet;");
    } else if (type == "Ljava/util/AbstractList;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/List;");
    } else if (type == "Ljava/util/AbstractSet;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/Set;");
    } else if (type == "Ljava/util/AbstractCollection;" || type == "Ljava/util/List;" ||
               type == "Ljava/util/Set;" || type == "Ljava/util/Queue;") {
        parents.emplace_back("Ljava/util/Collection;");
    } else if (type == "Ljava/util/Collection;") {
        parents.emplace_back("Ljava/lang/Iterable;");
    } else if (type == "Lokhttp3/FormBody;" || type == "Lokhttp3/MultipartBody;") {
        parents.emplace_back("Lokhttp3/RequestBody;");
    }
}

} // namespace

bool DexBundle::load(const std::string& jar_path, std::string& error) {
    entries_.clear();
    class_names_.clear();
    class_entries_.clear();
    guard_config_.reset();
    error.clear();

    JarReader reader;
    if (!reader.openFile(jar_path)) {
        error = reader.lastError();
        return false;
    }
    JarReader companion;
    const auto directory = fsutil::joinPath(fsutil::parentPath(jar_path), "payload-dex");
    if (fsutil::isDirectory(directory)) {
        const auto path = fsutil::joinPath(directory, reader.sha256() + ".jar");
        if (fsutil::exists(path) && !companion.openFile(path)) {
            error = "Spider payload: " + companion.lastError();
            return false;
        }
    }
    loadGuardConfig(reader);
    return loadArchives(reader, companion.isOpen() ? &companion : nullptr, error);
}

void DexBundle::loadGuardConfig(const JarReader& reader) {
    if (const auto* asset = reader.find("assets/ftyguard_v8.so"); asset &&
        asset->uncompressed_size <= (4u << 20) && asset->compressed_size <= (4u << 20)) {
        std::vector<uint8_t> library;
        if (reader.extract(*asset, library)) guard_config_ = GuardConfig::fromArm64Library(library);
        TVBOX_LOGD("loader", "Guard configuration codec %s", guard_config_ ? "available" : "unrecognized");
    }

}

bool DexBundle::loadArchives(const JarReader& reader, const JarReader* companion, std::string& error) {
    if (!appendJar(reader, "", error)) return false;
    if (companion) {
        if (appendJar(*companion, "payload/", error)) return true;
        error = "Spider payload: " + error;
        return false;
    }

    for (const auto& asset : reader.entries()) {
        constexpr std::string_view prefix = "assets/";
        constexpr std::string_view suffix = ".guard";
        const std::string_view name = asset.name;
        if (name.size() <= prefix.size() + suffix.size() ||
            name.substr(0, prefix.size()) != prefix || name.substr(name.size() - suffix.size()) != suffix ||
            asset.uncompressed_size > kMaxEmbeddedDexArchiveSize ||
            asset.compressed_size > kMaxEmbeddedDexArchiveSize) continue;

        std::vector<uint8_t> bytes;
        if (!reader.extract(asset, bytes) || !hasGuardArchiveFooter(bytes)) continue;
        std::transform(bytes.begin(), bytes.end(), bytes.begin(), decodeGuardByte);

        JarReader embedded;
        if (!embedded.openMemory(std::move(bytes))) {
            error = asset.name + ": " + embedded.lastError();
            return false;
        }
        std::string payload_error;
        if (!appendJar(embedded, "payload/", payload_error)) {
            error = asset.name + ": " + payload_error;
            return false;
        }
        TVBOX_LOGD("loader", "从原始 JAR 载入 Spider 载荷：%s", asset.name.c_str());
        return true;
    }
    return true;
}

bool DexBundle::appendJar(const JarReader& reader, const std::string& entry_prefix, std::string& error) {
    const auto names = reader.dexNames();
    if (names.empty()) {
        error = "JAR 中不含 classes.dex";
        return false;
    }

    const size_t initial_size = entries_.size();
    for (const auto& name : names) {
        const auto entry = entry_prefix + name;
        std::vector<uint8_t> bytes;
        auto dex = std::make_unique<DexFile>();
        if (!reader.extract(name, bytes) || !dex->loadFromMemory(std::move(bytes))) {
            const auto& reason = dex->lastError().empty() ? reader.lastError() : dex->lastError();
            if (error.empty()) error = entry + ": " + reason;
            TVBOX_LOGW("loader", "跳过 %s：%s", entry.c_str(), reason.c_str());
            continue;
        }
        addDex(entry, std::move(dex));
    }
    return entries_.size() != initial_size;
}

void DexBundle::addDex(std::string name, std::unique_ptr<DexFile> dex) {
    for (const auto& class_name : dex->getClassNames()) {
        if (class_entries_.emplace(class_name, entries_.size()).second) {
            class_names_.push_back(class_name);
        } else {
            TVBOX_LOGD("loader", "重复类 %s，保留前序 DEX 定义", class_name.c_str());
        }
    }
    entries_.push_back({std::move(name), std::move(dex)});
}

const DexFile* DexBundle::findDex(const std::string& class_name) const {
    const auto found = class_entries_.find(class_name);
    return found == class_entries_.end() ? nullptr : entries_[found->second].dex.get();
}

const ClassInfo* DexBundle::findClass(const std::string& class_name) const {
    const DexFile* dex = findDex(class_name);
    return dex == nullptr ? nullptr : dex->findClass(class_name);
}

const std::string& DexBundle::entryName(const DexFile& dex) const {
    for (const auto& entry : entries_) {
        if (entry.dex.get() == &dex) return entry.name;
    }
    static const std::string unknown = "DEX";
    return unknown;
}

ResolvedMethod DexBundle::declaredMethod(const std::string& class_name, const std::string& name,
                                    const std::string& descriptor) const {
    const DexFile* dex = findDex(class_name);
    if (dex == nullptr) return {};
    const uint32_t index = dex->findMethod(class_name, name, descriptor);
    if (index == NO_INDEX) return {};
    return {dex, dex->getMethod(index)};
}

ResolvedMethod DexBundle::findMethod(const std::string& class_name, const std::string& name,
                                const std::string& descriptor) const {
    std::vector<std::string> interfaces;
    std::unordered_set<std::string> visited;
    std::string current = class_name;
    while (!current.empty() && visited.insert(current).second) {
        if (auto method = declaredMethod(current, name, descriptor)) return method;
        const auto* info = findClass(current);
        if (info == nullptr) break;
        interfaces.insert(interfaces.end(), info->interfaces.begin(), info->interfaces.end());
        current = info->super_name;
    }
    while (!interfaces.empty()) {
        std::string interface = std::move(interfaces.back());
        interfaces.pop_back();
        if (!visited.insert(interface).second) continue;
        if (auto method = declaredMethod(interface, name, descriptor); method && method.method->hasCode()) return method;
        const auto* info = findClass(interface);
        if (info != nullptr) interfaces.insert(interfaces.end(), info->interfaces.begin(), info->interfaces.end());
    }
    return {};
}

bool DexBundle::isAssignable(const std::string& actual, const std::string& target) const {
    if (actual.empty() || target.empty()) return false;
    if (actual == target || target == "Ljava/lang/Object;") return true;

    std::unordered_set<std::string> visited;
    std::vector<std::string> pending{actual};
    while (!pending.empty()) {
        std::string current = std::move(pending.back());
        pending.pop_back();
        if (current == target) return true;
        if (!visited.insert(current).second) continue;
        const auto* info = findClass(current);
        if (info == nullptr) {
            if (current == "Landroid/app/Application;") pending.push_back("Landroid/content/Context;");
            if (current == "Ldalvik/system/DexClassLoader;") pending.push_back("Ljava/lang/ClassLoader;");
            appendBuiltinParents(current, pending);
            if (current == "Ljava/util/LinkedHashMap;") pending.push_back("Ljava/util/HashMap;");
            continue;
        }
        pending.insert(pending.end(), info->interfaces.begin(), info->interfaces.end());
        if (!info->super_name.empty()) pending.push_back(info->super_name);
    }
    return false;
}

std::string DexBundle::fieldOwner(const std::string& class_name, const std::string& name,
                                  const std::string& type, bool is_static) const {
    std::unordered_set<std::string> visited;
    std::vector<std::string> pending{class_name};
    while (!pending.empty()) {
        std::string current = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        const auto* info = findClass(current);
        if (info == nullptr) continue;
        const auto& fields = is_static ? info->static_fields : info->instance_fields;
        for (const auto& field : fields) {
            if (field.name == name && field.type == type) return current;
        }
        if (!info->super_name.empty()) pending.push_back(info->super_name);
        if (is_static) pending.insert(pending.end(), info->interfaces.rbegin(), info->interfaces.rend());
    }
    return {};
}

} // namespace tvbox
