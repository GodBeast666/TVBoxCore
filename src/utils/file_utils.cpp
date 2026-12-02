#include "utils/file_utils.h"

#include <filesystem>
#include <atomic>
#include <cstdlib>
#include <stdexcept>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <unistd.h>
#endif

namespace tvbox {
namespace fsutil {

namespace {

#ifdef _WIN32
std::wstring toWide(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wide[0], len);
    if (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    return wide;
}

std::string toUtf8(const std::wstring& wide) {
    if (wide.empty()) return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &utf8[0], len, nullptr, nullptr);
    if (!utf8.empty() && utf8.back() == '\0') utf8.pop_back();
    return utf8;
}
#endif

// Windows 下用宽字符打开文件，保证中文路径可用
bool openForRead(const std::string& path, std::ifstream& stream) {
#ifdef _WIN32
    stream.open(toWide(path), std::ios::binary | std::ios::in);
#else
    stream.open(path, std::ios::binary | std::ios::in);
#endif
    return stream.is_open();
}

bool openForWrite(const std::string& path, std::ofstream& stream) {
#ifdef _WIN32
    stream.open(toWide(path), std::ios::binary | std::ios::out | std::ios::trunc);
#else
    stream.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
#endif
    return stream.is_open();
}

std::filesystem::path toPath(const std::string& path) {
#ifdef _WIN32
    return std::filesystem::path(toWide(path));
#else
    return std::filesystem::path(path);
#endif
}

std::string fromPath(const std::filesystem::path& path) {
#ifdef _WIN32
    return toUtf8(path.wstring());
#else
    return path.string();
#endif
}

// 扩展名比较不区分大小写（.JAR 与 .jar 等价）
bool hasExtension(const std::string& path, const std::string& ext) {
    std::string actual = fromPath(toPath(path).extension());
    if (actual.size() != ext.size()) return false;
    for (size_t i = 0; i < actual.size(); ++i) {
        char a = actual[i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

} // namespace

bool readFile(const std::string& path, std::string& out) {
    out.clear();

    std::ifstream stream;
    if (!openForRead(path, stream)) return false;

    stream.seekg(0, std::ios::end);
    std::streamsize size = stream.tellg();
    if (size < 0) return false;
    stream.seekg(0, std::ios::beg);

    out.resize(static_cast<size_t>(size));
    if (size > 0 && !stream.read(&out[0], size)) {
        out.clear();
        return false;
    }
    return true;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();

    std::ifstream stream;
    if (!openForRead(path, stream)) return false;

    stream.seekg(0, std::ios::end);
    std::streamsize size = stream.tellg();
    if (size < 0) return false;
    stream.seekg(0, std::ios::beg);

    out.resize(static_cast<size_t>(size));
    if (size > 0 && !stream.read(reinterpret_cast<char*>(out.data()), size)) {
        out.clear();
        return false;
    }
    return true;
}

bool writeFile(const std::string& path, const std::string& data) {
    return writeFileBytes(path, reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

bool writeFileAtomic(const std::string& path, std::string_view data) {
    static std::atomic<uint64_t> sequence{0};
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    const auto temp = path + "." + std::to_string(pid) + "." + std::to_string(sequence++) + ".tmp";
    bool published = false;
    if (writeFileBytes(temp, reinterpret_cast<const uint8_t*>(data.data()), data.size())) {
#ifdef _WIN32
        published = MoveFileExW(toWide(temp).c_str(), toWide(path).c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        std::error_code ec;
        std::filesystem::rename(toPath(temp), toPath(path), ec);
        published = !ec;
#endif
    }
    if (!published) removeFile(temp);
    return published;
}

bool writeFileBytes(const std::string& path, const uint8_t* data, size_t length) {
    if (length > 0 && data == nullptr) return false;

    std::ofstream stream;
    if (!openForWrite(path, stream)) return false;

    if (length > 0) {
        stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(length));
    }
    stream.flush();
    return stream.good();
}

bool exists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(toPath(path), ec);
}

bool isDirectory(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_directory(toPath(path), ec);
}

size_t fileSize(const std::string& path) {
    std::error_code ec;
    auto size = std::filesystem::file_size(toPath(path), ec);
    if (ec) return 0;
    return static_cast<size_t>(size);
}

bool createDirectories(const std::string& path) {
    std::error_code ec;
    std::filesystem::create_directories(toPath(path), ec);
    return !ec;
}

bool removeFile(const std::string& path) {
    std::error_code ec;
    return std::filesystem::remove(toPath(path), ec);
}

std::vector<std::string> listFiles(const std::string& dir, const std::string& ext) {
    std::vector<std::string> files;

    std::error_code ec;
    auto directory = toPath(dir);
    if (!std::filesystem::is_directory(directory, ec)) return files;

    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;

        std::string path = fromPath(entry.path());
        if (!ext.empty() && !hasExtension(path, ext)) continue;
        files.push_back(path);
    }

    return files;
}

std::string fileName(const std::string& path) {
    return fromPath(toPath(path).filename());
}

std::string fileStem(const std::string& path) {
    return fromPath(toPath(path).stem());
}

std::string fileExtension(const std::string& path) {
    return fromPath(toPath(path).extension());
}

std::string parentPath(const std::string& path) {
    return fromPath(toPath(path).parent_path());
}

std::string joinPath(const std::string& base, const std::string& child) {
    if (base.empty()) return child;
    std::filesystem::path p = toPath(base);
    p /= toPath(child);
    return fromPath(p);
}

std::string absolutePath(const std::string& path) {
    std::error_code ec;
    auto abs = std::filesystem::absolute(toPath(path), ec);
    if (ec) return path;
    return fromPath(abs.lexically_normal());
}

std::string executableDirectory() {
#ifdef _WIN32
    wchar_t buffer[MAX_PATH * 4];
    DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
    if (length == 0 || length >= sizeof(buffer) / sizeof(buffer[0])) return ".";

    std::filesystem::path module_path(buffer);
    return toUtf8(module_path.parent_path().wstring());
#else
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return ".";
    return self.parent_path().string();
#endif
}

std::string tempDirectory() {
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec) return ".";
    std::string text = fromPath(dir);
    while (!text.empty() && (text.back() == '/' || text.back() == '\\')) text.pop_back();
    return text;
}

std::string defaultCacheDirectory() {
#ifdef _WIN32
    wchar_t appdata[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appdata))) {
        return joinPath(toUtf8(appdata), "TVboxCore");
    }
    if (const auto* env = _wgetenv(L"LOCALAPPDATA"); env && *env) return joinPath(toUtf8(env), "TVboxCore");
#else
    if (const char* env = std::getenv("XDG_CACHE_HOME"); env && *env) return joinPath(env, "TVboxCore");
    if (const char* env = std::getenv("HOME"); env && *env) return joinPath(joinPath(env, ".cache"), "TVboxCore");
#endif
    throw std::runtime_error("无法定位当前用户的应用数据目录");
}

std::string cachedJarPath(const std::string& root, const std::string& digest) {
    return joinPath(joinPath(root, digest), digest + ".jar");
}

} // namespace fsutil
} // namespace tvbox
