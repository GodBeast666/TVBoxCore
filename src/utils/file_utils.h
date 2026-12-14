#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace tvbox {
namespace fsutil {

// ---------------- 读写 ----------------

bool readFile(const std::string& path, std::string& out);
bool readFileBytes(const std::string& path, std::vector<uint8_t>& out);

bool writeFile(const std::string& path, const std::string& data);
bool writeFileAtomic(const std::string& path, std::string_view data);
bool writeFileBytes(const std::string& path, const uint8_t* data, size_t length);

// ---------------- 查询 ----------------

enum class FileAccess { Read, Write, Execute };
bool checkFileAccess(const std::string& path, FileAccess access);
bool setFileWritable(const std::string& path, bool enabled, bool owner_only);
// java.io.File.setExecutable：Windows 上无执行位，存在即成功。
bool setFileExecutable(const std::string& path, bool enabled, bool owner_only);
// 最后修改时间（Unix 纪元毫秒）。
bool fileModifiedTime(const std::string& path, int64_t& millis);
bool exists(const std::string& path);
bool isDirectory(const std::string& path);
size_t fileSize(const std::string& path);

// ---------------- 目录 ----------------

bool createDirectories(const std::string& path);
bool createNewDirectories(const std::string& path);
bool createEmptyFileExclusive(const std::string& path, std::error_code& error);
bool removeFile(const std::string& path);
bool renameFile(const std::string& from, const std::string& to);

// Immediate child names, including subdirectories. False on enumeration failure.
bool directoryNames(const std::string& dir, std::vector<std::string>& names);

// 列出目录下的文件（ext 为空表示不过滤，否则只保留后缀匹配项，如 ".jar"）
std::vector<std::string> listFiles(const std::string& dir, const std::string& ext = std::string());

// ---------------- 路径处理 ----------------

std::string fileName(const std::string& path);
std::string fileStem(const std::string& path);
std::string fileExtension(const std::string& path);   // 含点，如 ".jar"
std::string parentPath(const std::string& path);
std::string joinPath(const std::string& base, const std::string& child);
std::string absolutePath(const std::string& path);

// 可执行文件所在目录（Windows 下取 DLL 自身路径），失败返回 "."
std::string executableDirectory();

// 临时目录（不以分隔符结尾）
std::string tempDirectory();
std::string defaultCacheDirectory();
std::string cachedJarPath(const std::string& root, const std::string& digest);

} // namespace fsutil
} // namespace tvbox
