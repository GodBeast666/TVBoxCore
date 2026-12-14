#include "platform/windows/win_utils.h"

#ifdef _WIN32
#include <windows.h>

#include <vector>
#endif

namespace tvbox {
namespace platform {

#ifdef _WIN32

std::wstring wideFromUtf8(const std::string& text) {
    if (text.empty()) return std::wstring();

    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 0) return std::wstring();

    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    if (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    return wide;
}

std::string utf8FromWide(const std::wstring& text) {
    if (text.empty()) return std::string();

    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 0) return std::string();

    std::string utf8(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), length, nullptr, nullptr);
    if (!utf8.empty() && utf8.back() == '\0') utf8.pop_back();
    return utf8;
}

namespace {

HMODULE currentModule() {
    HMODULE module = nullptr;
    // 取本函数所在模块的句柄（即 TVBoxCore.dll）
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&currentModule), &module);
    return module;
}

} // namespace

std::string modulePath() {
    std::vector<wchar_t> buffer(MAX_PATH * 4);
    const DWORD length =
        GetModuleFileNameW(currentModule(), buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return std::string();

    return utf8FromWide(std::wstring(buffer.data(), length));
}

std::string moduleDirectory() {
    const std::string path = modulePath();
    if (path.empty()) return std::string();

    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(0, slash);
}

std::string lastSystemError() {
    const DWORD code = GetLastError();
    if (code == 0) return std::string();

    wchar_t* message = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&message), 0, nullptr);

    std::string text;
    if (length != 0 && message != nullptr) {
        text = utf8FromWide(std::wstring(message, length));
        LocalFree(message);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
    }
    return text + "（错误码 " + std::to_string(code) + "）";
}

bool addModuleDirectoryToSearchPath() {
    const std::wstring directory = wideFromUtf8(moduleDirectory());
    if (directory.empty()) return false;
    return SetDllDirectoryW(directory.c_str()) != 0;
}

bool isProcess64Bit() {
    BOOL is_wow64 = FALSE;
    if (IsWow64Process(GetCurrentProcess(), &is_wow64)) {
        return is_wow64 == FALSE;
    }
    return sizeof(void*) == 8;
}

#else
// 非 Windows 平台：保留接口以便交叉编译与单元测试
std::wstring wideFromUtf8(const std::string&) { return std::wstring(); }
std::string utf8FromWide(const std::wstring&) { return std::string(); }
std::string modulePath() { return std::string(); }
std::string moduleDirectory() { return std::string(); }
std::string lastSystemError() { return std::string(); }
bool addModuleDirectoryToSearchPath() { return false; }
bool isProcess64Bit() { return sizeof(void*) == 8; }
#endif

} // namespace platform
} // namespace tvbox
