#pragma once

#include "dex/dex_parser.h"
#include "dex/guard_config.h"

namespace tvbox {

class JarReader;

struct ResolvedMethod {
    const DexFile* dex = nullptr;
    const MethodInfo* method = nullptr;

    explicit operator bool() const { return method != nullptr; }
};

// Class definitions in the source JAR followed by its companion or embedded payload.
class DexBundle {
public:
    bool load(const std::string& jar_path, std::string& error);
    static std::shared_ptr<const DexBundle> acquire(const std::string& jar_path, const std::string& cache_dir,
                                                    std::string& error);

    const std::vector<std::string>& classNames() const { return class_names_; }
    const std::optional<GuardConfig>& guardConfig() const { return guard_config_; }
    const DexFile* findDex(const std::string& class_name) const;
    const ClassInfo* findClass(const std::string& class_name) const;
    const std::string& entryName(const DexFile& dex) const;

    ResolvedMethod declaredMethod(const std::string& class_name, const std::string& name,
                             const std::string& descriptor) const;
    ResolvedMethod findMethod(const std::string& class_name, const std::string& name,
                         const std::string& descriptor) const;
    bool isAssignable(const std::string& actual, const std::string& target) const;
    std::string fieldOwner(const std::string& class_name, const std::string& name,
                           const std::string& type, bool is_static) const;

private:
    bool loadArchives(const JarReader& reader, const JarReader* companion, std::string& error);
    void loadGuardConfig(const JarReader& reader);
    bool restore(const std::string& path, const std::string& identity, const std::string& payload_dir);
    bool persist(const std::string& path, const std::string& identity, const std::string& payload_dir) const;
    void addDex(std::string name, std::unique_ptr<DexFile> dex);
    bool appendJar(const JarReader& reader, const std::string& entry_prefix, std::string& error);

    struct Entry {
        std::string name;
        std::unique_ptr<DexFile> dex;
    };

    std::vector<Entry> entries_;
    std::vector<std::string> class_names_;
    std::unordered_map<std::string, size_t> class_entries_;
    std::optional<GuardConfig> guard_config_;
};

} // namespace tvbox
