#include "python/python_bridge.h"

#include "utils/logger.h"

#ifdef TVBOX_ENABLE_PYTHON
#include <Python.h>
#endif

namespace tvbox {

#ifdef TVBOX_ENABLE_PYTHON
namespace {
const char* kLogTag = "python";
bool g_initialized = false;
} // namespace
#endif

bool isPythonAvailable() {
#ifdef TVBOX_ENABLE_PYTHON
    return true;
#else
    return false;
#endif
}

std::string pythonVersion() {
#ifdef TVBOX_ENABLE_PYTHON
    if (!g_initialized) {
        Py_Initialize();
        g_initialized = true;
    }
    return Py_GetVersion();
#else
    return std::string();
#endif
}

bool runPython(const std::string& code, std::string& output, std::string& error) {
    output.clear();
    error.clear();

#ifdef TVBOX_ENABLE_PYTHON
    if (!g_initialized) {
        Py_Initialize();
        g_initialized = true;
    }

    PyObject* main_module = PyImport_AddModule("__main__");
    PyObject* globals = main_module != nullptr ? PyModule_GetDict(main_module) : nullptr;
    if (globals == nullptr) {
        error = "无法获取 Python 主模块";
        return false;
    }

    PyObject* result = PyRun_String(code.c_str(), Py_file_input, globals, globals);
    if (result == nullptr) {
        PyObject* type = nullptr;
        PyObject* value = nullptr;
        PyObject* traceback = nullptr;
        PyErr_Fetch(&type, &value, &traceback);

        PyObject* text = value != nullptr ? PyObject_Str(value) : nullptr;
        if (text != nullptr) {
            const char* utf8 = PyUnicode_AsUTF8(text);
            if (utf8 != nullptr) error = utf8;
            Py_DECREF(text);
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);

        if (error.empty()) error = "Python 执行失败";
        TVBOX_LOGW(kLogTag, "%s", error.c_str());
        return false;
    }

    if (PyObject* text = PyObject_Str(result)) {
        const char* utf8 = PyUnicode_AsUTF8(text);
        if (utf8 != nullptr) output = utf8;
        Py_DECREF(text);
    }
    Py_DECREF(result);
    return true;
#else
    (void)code;
    error = "本次构建未启用 Python 支持（CMake 选项 TVBOX_ENABLE_PYTHON）";
    return false;
#endif
}

void shutdownPython() {
#ifdef TVBOX_ENABLE_PYTHON
    if (g_initialized) {
        Py_FinalizeEx();
        g_initialized = false;
    }
#endif
}

} // namespace tvbox
