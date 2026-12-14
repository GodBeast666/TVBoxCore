#include "utils/file_utils.h"

#include <filesystem>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <fcntl.h>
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

#ifdef _WIN32
static DWORD targetAttributes(std::filesystem::path& target) {
    auto attributes = GetFileAttributesW(target.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::error_code ec;
        target = std::filesystem::canonical(target, ec);
        if (ec) return INVALID_FILE_ATTRIBUTES;
        attributes = GetFileAttributesW(target.c_str());
    }
    return attributes;
}
#endif

bool checkFileAccess(const std::string& path, FileAccess access) {
    if (path.empty() || path.find('\0') != std::string::npos) return false;
#ifdef _WIN32
    auto target = toPath(path);
    const auto attributes = targetAttributes(target);
    if (attributes == INVALID_FILE_ATTRIBUTES) return false;
    return access != FileAccess::Write || (attributes & FILE_ATTRIBUTE_DIRECTORY) ||
           !(attributes & FILE_ATTRIBUTE_READONLY);
#else
    const auto mode = access == FileAccess::Read ? R_OK : access == FileAccess::Write ? W_OK : X_OK;
    return ::access(path.c_str(), mode) == 0;
#endif
}

bool setFileWritable(const std::string& path, bool enabled, bool owner_only) {
    if (path.empty() || path.find('\0') != std::string::npos) return false;
#ifdef _WIN32
    (void)owner_only;  // java.io.File uses the read-only attribute on Windows.
    auto target = toPath(path);
    auto attributes = targetAttributes(target);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    attributes = enabled ? attributes & ~FILE_ATTRIBUTE_READONLY : attributes | FILE_ATTRIBUTE_READONLY;
    return SetFileAttributesW(target.c_str(), attributes) != 0;
#else
    namespace fs = std::filesystem;
    auto mask = fs::perms::owner_write;
    if (!owner_only) mask |= fs::perms::group_write | fs::perms::others_write;
    std::error_code ec;
    fs::permissions(toPath(path), mask, enabled ? fs::perm_options::add : fs::perm_options::remove, ec);
    return !ec;
#endif
}

bool exists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(toPath(path), ec);
}

// 加固壳（Go 代理二进制 / .so）下载后会用 File.setExecutable(true) 作为
// "已经准备好"的标记；该方法缺失会走进异常分支，表现为每次加载都重新下载。
// Windows 没有 POSIX 执行位，Java 的语义是"文件存在且可访问即成功"。
bool setFileExecutable(const std::string& path, bool enabled, bool owner_only) {
    if (path.empty() || path.find('\0') != std::string::npos) return false;
    (void)enabled;
    (void)owner_only;
#ifdef _WIN32
    auto target = toPath(path);
    const auto attributes = targetAttributes(target);
    if (attributes == INVALID_FILE_ATTRIBUTES) return false;
    // 目录也允许设置（Java 不报错），保持一致。
    return true;
#else
    namespace fs = std::filesystem;
    auto mask = fs::perms::owner_exec;
    if (!owner_only) mask |= fs::perms::group_exec | fs::perms::others_exec;
    std::error_code ec;
    fs::permissions(toPath(path), mask, enabled ? fs::perm_options::add : fs::perm_options::remove, ec);
    return !ec;
#endif
}

// 最后修改时间（毫秒）。加固壳用它判断二进制是否需要更新。
bool fileModifiedTime(const std::string& path, int64_t& millis) {
    if (path.empty() || path.find('\0') != std::string::npos) return false;
    std::error_code ec;
    const auto target = toPath(path);
    const auto stamp = std::filesystem::last_write_time(target, ec);
    if (ec) return false;
    // 转换到 Unix 纪元毫秒：file_clock 的纪元与 system_clock 不同，用差值换算。
    const auto system_now = std::chrono::system_clock::now();
    const auto file_now = std::filesystem::file_time_type::clock::now();
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(stamp - file_now);
    millis = std::chrono::duration_cast<std::chrono::milliseconds>(system_now.time_since_epoch()).count()
             + delta.count();
    return true;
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

bool createNewDirectories(const std::string& path) {
    if (path.find('\0') != std::string::npos) return false;
    std::error_code error;
    return std::filesystem::create_directories(toPath(path), error);
}

bool createEmptyFileExclusive(const std::string& path, std::error_code& error) {
    error.clear();
    if (path.find('\0') != std::string::npos) {
        error = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
#ifdef _WIN32
    const auto file = CreateFileW(toWide(path).c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
        return true;
    }
    const auto code = GetLastError();
    if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS &&
        !(code == ERROR_ACCESS_DENIED && isDirectory(path))) {
        error.assign(static_cast<int>(code), std::system_category());
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (file >= 0) {
        ::close(file);
        return true;
    }
    if (errno != EEXIST) error.assign(errno, std::generic_category());
#endif
    return false;
}

bool removeFile(const std::string& path) {
    std::error_code ec;
    return std::filesystem::remove(toPath(path), ec);
}

bool renameFile(const std::string& from, const std::string& to) {
    if (from.empty() || to.empty()) return false;
    std::error_code error;
    std::filesystem::rename(toPath(from), toPath(to), error);
    return !error;
}

bool directoryNames(const std::string& dir, std::vector<std::string>& names) {
    std::error_code error;
    std::vector<std::string> entries;
    std::filesystem::directory_iterator it(toPath(dir), error), end;
    while (!error && it != end) {
        entries.push_back(fromPath(it->path().filename()));
        it.increment(error);
    }
    if (error) return false;
    names.swap(entries);
    return true;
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
