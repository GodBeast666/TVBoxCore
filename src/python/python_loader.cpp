#include "python/python_loader.h"

#include "utils/file_utils.h"

namespace tvbox {

bool runPythonFile(const std::string& path, std::string& output, std::string& error) {
    output.clear();
    error.clear();

    if (!isPythonAvailable()) {
        error = "本次构建未启用 Python 支持";
        return false;
    }

    std::string code;
    if (!fsutil::readFile(path, code)) {
        error = "无法读取脚本：" + path;
        return false;
    }

    return runPython(code, output, error);
}

} // namespace tvbox
