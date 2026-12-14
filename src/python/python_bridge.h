#pragma once

#include <string>

namespace tvbox {

// Python 集成是可选的编译项（默认关闭），以保持 DLL 体积与部署简单。
// 启用方式：CMake 中设置 -DTVBOX_ENABLE_PYTHON=ON，并确保能找到 Python3 开发库。
bool isPythonAvailable();

// 执行一段 Python 代码。
// 成功返回 true，output 写入标准输出；失败返回 false 并填充 error。
bool runPython(const std::string& code, std::string& output, std::string& error);

// Python 解释器初始化状态
std::string pythonVersion();

// 释放解释器（进程退出前可选调用）
void shutdownPython();

} // namespace tvbox
