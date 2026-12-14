#pragma once
#ifdef _WIN32
#include <winsock2.h>
#undef VOID
#include <mutex>
#include "runtime/builtin_methods.h"

namespace tvbox {
Value acceptJavaSocket(InterpreterHost& host, SOCKET& listener, std::mutex& mutex, bool& closed, int timeout);
void registerAcceptedSocketIo(BuiltinRegistry& registry);
}
#endif
