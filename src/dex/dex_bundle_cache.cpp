#include "dex/dex_bundle.h"

#include <array>
#include <chrono>
#include <mutex>

#include "dex/cache_format.h"
#include "dex/jar_reader.h"
#include "utils/crypto_utils.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace tvbox {
namespace {
constexpr size_t kSnapshotLimit = 256u << 20;
constexpr std::string_view kFormat = "TVBOX-DEX-INDEX-2";

// Accept only names the archive loader itself emits, including when reading a disk index.
std::string dexPath(std::string_view name, const std::string& main_dir, const std::string& payload_dir) {
    const bool payload = name.substr(0, 8) == "payload/";
    if (payload) name.remove_prefix(8);
    if (!JarReader::isDexName(name)) return {};
    return fsutil::joinPath(payload ? payload_dir : main_dir, std::string(name));
}

bool fileMatches(const std::string& path, std::string_view data) {
    std::string existing;
    return fsutil::fileSize(path) == data.size() && fsutil::readFile(path, existing) && data == existing;
}

bool storeBytes(const std::string& path, std::string_view data) {
    if (fileMatches(path, data)) return true;
    return fsutil::createDirectories(fsutil::parentPath(path)) && fsutil::writeFileAtomic(path, data);
}

struct Bucket {
    std::mutex mutex;
    std::unordered_map<std::string, std::weak_ptr<const DexBundle>> live;
};

#ifdef _WIN32
// Atomic replacement protects readers; this lock also avoids duplicate cold builds across processes.
class SnapshotLock {
public:
    explicit SnapshotLock(const std::string& identity) {
        handle_ = CreateMutexA(nullptr, FALSE, ("Local\\TVBoxCore-DexIndex1-" + identity).c_str());
        if (handle_) {
            const auto wait = WaitForSingleObject(handle_, INFINITE);
            owned_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        }
    }
    ~SnapshotLock() {
        if (owned_) ReleaseMutex(handle_);
        if (handle_) CloseHandle(handle_);
    }
private:
    HANDLE handle_ = nullptr;
    bool owned_ = false;
};
#endif
}

std::shared_ptr<const DexBundle> DexBundle::acquire(const std::string& jar_path, const std::string& cache_dir,
                                                    std::string& error) {
    const auto started = std::chrono::steady_clock::now();
    error.clear();
    JarReader reader, companion;
    if (!reader.openFile(jar_path)) {
        error = reader.lastError();
        return {};
    }
    const auto digest = reader.sha256();
    const auto directory = fsutil::joinPath(cache_dir, digest);
    const auto archive_path = fsutil::cachedJarPath(cache_dir, digest);
    auto sidecar_dir = fsutil::parentPath(jar_path);
    // Earlier remote downloads looked for their explicit companion under cache_dir/payload-dex.
    if (fsutil::absolutePath(jar_path) == fsutil::absolutePath(archive_path)) sidecar_dir = cache_dir;
    const auto sidecar = fsutil::joinPath(fsutil::joinPath(sidecar_dir, "payload-dex"), digest + ".jar");
    std::string identity = digest;
    std::string companion_hash;
    auto payload_dir = fsutil::joinPath(directory, "payload");
    // Older indices for this archive layout may contain only the outer DEX.
    std::string index_name = reader.find(kRotatedGuardAsset) ? "index-v2-embedded-v2.idx" : "index-v2.idx";
    if (fsutil::exists(sidecar)) {
        if (!companion.openFile(sidecar)) {
            error = "Spider payload: " + companion.lastError();
            return {};
        }
        companion_hash = companion.sha256();
        identity += "-" + companion_hash;
        payload_dir = fsutil::joinPath(cache_dir, companion_hash);
        index_name = "index-v2-" + companion_hash + ".idx";
    }
    const auto path = fsutil::absolutePath(fsutil::joinPath(directory, index_name));
    auto report = [&](const char* source) {
        auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        TVBOX_LOGD("loader", "JAR index %s sha256=%.12s elapsed_ms=%.3f", source, digest.c_str(), ms);
    };
    static std::array<Bucket, 64> buckets;
    auto& bucket = buckets[std::hash<std::string>{}(path) % buckets.size()];
    std::lock_guard<std::mutex> guard(bucket.mutex);
    const auto found = bucket.live.find(path);
    if (found != bucket.live.end()) {
        if (auto bundle = found->second.lock()) {
            report("memory");
            return bundle;
        }
    }
    for (auto it = bucket.live.begin(); it != bucket.live.end();) {
        if (it->second.expired()) it = bucket.live.erase(it);
        else ++it;
    }
    // Published cache files are atomically replaced and restore validates the index identity and
    // every DEX checksum. Hot readers need not queue behind another process's disk read/rebuild.
#ifdef _WIN32
    const auto archiveReady = [&](const std::string& source, const std::string& target, const JarReader& jar) {
        return fsutil::absolutePath(source) == fsutil::absolutePath(target) || fileMatches(target, jar.bytes());
    };
    if (archiveReady(jar_path, archive_path, reader) &&
        (!companion.isOpen() || archiveReady(sidecar, fsutil::cachedJarPath(cache_dir, companion_hash), companion))) {
        auto hot = std::make_shared<DexBundle>();
        if (hot->restore(path, identity, payload_dir)) {
            hot->attachArchive(std::move(reader));
            bucket.live.emplace(path, hot);
            report("disk");
            return hot;
        }
    }
    SnapshotLock publish(identity);
#endif
    const auto saveJar = [&](const std::string& source, const std::string& target, const JarReader& jar) {
        // The bytes at source have already been hashed from the same open-file snapshot.
        return fsutil::absolutePath(source) == fsutil::absolutePath(target) || storeBytes(target, jar.bytes());
    };
    if (!saveJar(jar_path, archive_path, reader) ||
        (companion.isOpen() && !saveJar(sidecar, fsutil::cachedJarPath(cache_dir, companion_hash), companion))) {
        TVBOX_LOGW("loader", "JAR archive cache write failed");
    }
    auto bundle = std::make_shared<DexBundle>();
    const bool restored = bundle->restore(path, identity, payload_dir);
    if (!restored) {
        // A failed restore may have decoded part of a multi-DEX archive.
        bundle = std::make_shared<DexBundle>();
        if (!bundle->loadArchives(reader, companion.isOpen() ? &companion : nullptr, error)) return {};
        if (!error.empty()) { // Preserve partial-load behavior without persisting an incomplete bundle.
            bundle->attachArchive(std::move(reader));
            report("partial");
            return bundle;
        }
        if (!bundle->persist(path, identity, payload_dir)) {
            TVBOX_LOGD("loader", "JAR index disk write skipped");
        }
    }
    bundle->attachArchive(std::move(reader));
    bucket.live.emplace(path, bundle);
    report(restored ? "disk" : "built");
    return bundle;
}

bool DexBundle::persist(const std::string& path, const std::string& identity, const std::string& payload_dir) const {
    std::string bytes(kFormat);
    const auto directory = fsutil::parentPath(path);
    cache_format::appendBlock(bytes, identity);
    for (const auto& entry : entries_) {
        const auto& dex = *entry.dex;
        const auto target = dexPath(entry.name, directory, payload_dir);
        std::string_view code(reinterpret_cast<const char*>(dex.data()), dex.dataSize());
        if (target.empty() || !storeBytes(target, code)) return false;
        cache_format::appendBlock(bytes, entry.name);
        cache_format::appendBlock(bytes, crypto::sha256Bytes(code));
        std::string index;
        dex.writeIndex(index);
        if (bytes.size() + index.size() + 4 + 64 > kSnapshotLimit) return false;
        cache_format::appendBlock(bytes, index);
    }
    bytes += crypto::sha256Bytes(bytes);
    return fsutil::writeFileAtomic(path, bytes);
}

bool DexBundle::restore(const std::string& path, const std::string& identity, const std::string& payload_dir) {
    const size_t size = fsutil::fileSize(path);
    std::string bytes;
    if (size < kFormat.size() + 64 || size > kSnapshotLimit || !fsutil::readFile(path, bytes) || bytes.size() != size) return false;
    std::string_view data(bytes.data(), size - 64);
    if (data.substr(0, kFormat.size()) != kFormat || crypto::sha256Bytes(data) != bytes.substr(size - 64)) return false;
    data.remove_prefix(kFormat.size());
    std::string_view recorded;
    if (!cache_format::takeBlock(data, recorded) || recorded != identity) return false;
    const auto directory = fsutil::parentPath(path);
    while (!data.empty()) {
        std::string_view name, hash, index;
        if (!cache_format::takeBlock(data, name) || !cache_format::takeBlock(data, hash) ||
            !cache_format::takeBlock(data, index)) return false;
        const auto file = dexPath(name, directory, payload_dir);
        std::vector<uint8_t> code;
        if (file.empty() || hash.size() != 64 || fsutil::fileSize(file) > kSnapshotLimit ||
            !fsutil::readFileBytes(file, code) || code.empty() ||
            crypto::sha256Bytes({reinterpret_cast<const char*>(code.data()), code.size()}) != hash) return false;
        auto dex = std::make_unique<DexFile>();
        if (!dex->loadIndexed(std::move(code), index)) return false;
        addDex(std::string(name), std::move(dex));
    }
    return !entries_.empty();
}
} // namespace tvbox
