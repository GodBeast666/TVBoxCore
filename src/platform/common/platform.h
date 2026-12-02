#pragma once

#include <string>
#include <cstdint>

namespace tvbox {
namespace platform {

// 平台信息
std::string name();          // "Windows"
int64_t threadCpuTicks(); // 100 ns units, or -1 when unavailable
std::string architecture();  // "x64" / "x86" / "arm64"
std::string compiler();      // "MSVC 19.xx" / "GCC x.y"

// 运行时初始化（进程附加时调用一次），返回 false 表示环境不可用
bool initialize();
void shutdown();

// 一次性初始化（线程安全）
void ensureInitialized();

} // namespace platform
} // namespace tvbox
