#pragma once

#include <mutex>

#include "dex/arm64_loader_io.h"
#include "dex/dex_parser.h"
#include "dex/guard_config.h"

namespace tvbox {

inline constexpr char kRotatedGuardAsset[] = "assets/wexshinidie.guard";

class JarReader;
class Arm64Elf;
std::string jniLongSymbol(const MethodInfo& method);

struct ResolvedMethod {
    const DexFile* dex = nullptr;
    const MethodInfo* method = nullptr;

    explicit operator bool() const { return method != nullptr; }
};

// Class definitions in the source JAR followed by its companion or embedded payload.
class DexBundle {
public:
    bool appendJar(const JarReader& reader, const std::string& entry_prefix, std::string& error);
    bool load(const std::string& jar_path, std::string& error);
    static std::shared_ptr<const DexBundle> acquire(const std::string& jar_path, const std::string& cache_dir,
                                                    std::string& error);

    const std::vector<std::string>& classNames() const { return class_names_; }
    const std::optional<GuardConfig>& guardConfig() const { return guard_config_; }
    std::vector<std::string> arm64Libraries() const;
    std::shared_ptr<const Arm64Elf> arm64Image(const std::string& name) const;
    // Resolve only verified JNI forwarding constructors, never a signature-only fallback.
    bool forwardsConstructor(const DexFile& dex, const MethodInfo& method) const;
    bool hasResource(const std::string& name) const;
    bool readResource(const std::string& name, std::vector<uint8_t>& bytes) const;
    const DexFile* findDex(const std::string& class_name) const;
    const ClassInfo* findClass(const std::string& class_name) const;
    const std::string& entryName(const DexFile& dex) const;

    ResolvedMethod declaredMethod(const std::string& class_name, const std::string& name,
                             const std::string& descriptor) const;
    // Explicit child-loader lookup only. Normal resolution keeps the first definition.
    ResolvedMethod payloadMethod(const std::string& class_name, const std::string& name,
                                 const std::string& descriptor) const;
    ResolvedMethod findMethod(const std::string& class_name, const std::string& name,
                         const std::string& descriptor) const;
    bool isAssignable(const std::string& actual, const std::string& target) const;
    // 直接父类/接口：优先取 DEX 定义，其次取内置类层次映射（ArrayList→AbstractList→…）。
    // 用于把内置方法表沿继承链向上查找。
    std::vector<std::string> superTypes(const std::string& type) const;
    std::string fieldOwner(const std::string& class_name, const std::string& name,
                           const std::string& type, bool is_static) const;

private:
    bool loadArchives(const JarReader& reader, const JarReader* companion, std::string& error);
    bool expandArm64Payload(const JarReader& reader, std::string& error);
    void attachArchive(JarReader&& reader);
    void loadGuardConfig(const JarReader& reader);
    bool restore(const std::string& path, const std::string& identity, const std::string& payload_dir);
    bool persist(const std::string& path, const std::string& identity, const std::string& payload_dir) const;
    void addDex(std::string name, std::unique_ptr<DexFile> dex);

    struct Entry {
        std::string name;
        std::unique_ptr<DexFile> dex;
    };

    std::shared_ptr<const JarReader> archive_;
    mutable std::mutex archive_mutex_;  // JarReader records extraction errors on the reader.
    mutable std::unordered_map<std::string, bool> constructor_forwarders_;
    mutable std::string image_name_;
    mutable std::shared_ptr<const Arm64Elf> image_;
    std::vector<Entry> entries_;
    std::vector<std::string> class_names_;
    std::unordered_map<std::string, size_t> class_entries_;
    std::optional<GuardConfig> guard_config_;
    // Set when an ARM64 payload was expanded into this bundle; the DEX bridge
    // uses it to decide whether getLoader can hand out the system loader.
    bool expanded_payload_ = false;
    std::string package_name_ = "com.fongmi.android.tv";
public:
    // True when an ARM64 payload was expanded into this bundle.
    bool hasExpandedPayload() const { return expanded_payload_; }
    void setPackageName(const std::string& name) { package_name_ = name; }
};

} // namespace tvbox
