#pragma once

#include <string>

namespace tvbox {
namespace platform {

// UTF-8 <-> UTF-16 转换（Windows 内部使用宽字符 API）
std::wstring wideFromUtf8(const std::string& text);
std::string utf8FromWide(const std::wstring& text);

// 当前模块（DLL）的完整路径，失败返回空串
std::string modulePath();
std::string moduleDirectory();

// 最近一次系统错误描述（GetLastError）
std::string lastSystemError();

// 把 DLL 所在目录加入搜索路径，便于加载同目录下的第三方 DLL
bool addModuleDirectoryToSearchPath();

// 当前进程是否为 64 位
bool isProcess64Bit();

} // namespace platform
} // namespace tvbox
