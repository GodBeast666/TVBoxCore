#pragma once

#include <string>

#include "python/python_bridge.h"

namespace tvbox {

// 从文件加载并执行 Python 脚本（同样受 TVBOX_ENABLE_PYTHON 控制）
bool runPythonFile(const std::string& path, std::string& output, std::string& error);

} // namespace tvbox
