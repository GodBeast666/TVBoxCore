#ifdef _WIN32
#include "runtime/java_socket_io.h"
#include <ws2tcpip.h>
#include "http/worker_transport_stop.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

namespace tvbox {
namespace {
using Clock = std::chrono::steady_clock;
constexpr char kInput[] = "Ljava/net/SocketInputStream;";
constexpr char kOutput[] = "Ljava/net/SocketOutputStream;";
constexpr char kSocket[] = "Ljava/net/Socket;";
constexpr char kSocketError[] = "Ljava/net/SocketException;";

Value fail(InterpreterHost& host, const char* type, const std::string& detail) {
    host.throwException(type, detail);
    return {};
}

struct Connection final : JavaObject {
    Connection() : JavaObject(kSocket) {}
    ~Connection() override {
        if (socket != INVALID_SOCKET) closesocket(socket);
        if (winsock) WSACleanup();
    }
    bool traceReferences(HeapTracer& tracer) const override { traceObjectFields(tracer); return true; }
    SOCKET socket = INVALID_SOCKET;
    std::mutex mutex;
    int timeout = 0;
    bool winsock = false;
};

// Each syscall is nonblocking and shares the close mutex. The descriptor never
// escapes that lock, including when Windows immediately recycles a closed handle.
// Wait outside both locks so another Java worker can close the socket or cancel I/O.
template<class Operation>
bool transfer(InterpreterHost& host, SOCKET& socket, std::mutex& mutex, int timeout,
              const char* operation, Operation attempt, bool* cancelled = nullptr) {
    int error = 0;
    const auto wait = [&] {
        const auto end = Clock::now() + std::chrono::milliseconds(timeout);
        for (;;) {
            HANDLE stop = worker_transport_stop_event;
            if (stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) { error = WSAEINTR; break; }
            {
                std::lock_guard<std::mutex> guard(mutex);
                if (socket == INVALID_SOCKET) { error = WSAENOTSOCK; break; }
                error = attempt(socket);
            }
            if (error == 0) break;
            if (error == WSAEINPROGRESS) continue; // partial send
            if (error != WSAEWOULDBLOCK) break;
            DWORD wait = 10;
            if (timeout) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
                if (left <= 0) { error = WSAETIMEDOUT; break; }
                wait = static_cast<DWORD>(std::min<int64_t>(wait, left));
            }
            if (stop) WaitForSingleObject(stop, wait);
            else Sleep(wait);
        }
    };
    if (cancelled) host.runListenerAccept(wait);
    else host.runBlockingIo(wait);
    if (!error) return true;
    if (cancelled) *cancelled = error == WSAEINTR;
    const char* type = error == WSAETIMEDOUT ? "Ljava/net/SocketTimeoutException;" :
                       error == WSAEINTR ? "Ljava/io/InterruptedIOException;" : kSocketError;
    fail(host, type, std::string(operation) + ": WSA " + std::to_string(error));
    return false;
}

Value streamCall(InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
    auto* stream = static_cast<JavaObject*>(args.front().asObject());
    auto* conn = dynamic_cast<Connection*>(static_cast<JavaObject*>(stream->getField("socket").asObject()));
    if (!conn) return fail(host, kSocketError, "Missing stream socket");
    if (name == "close") return host.callMethod(kSocket, "close", "()V", {Value::makeObject(conn)});
    if (name == "flush") return {}; // writes go directly to WinSock
    const bool read = name == "read";
    const bool scalar = read ? args.size() == 1 : args.size() == 2 && args[1].isNumeric();
    JavaArray* array = nullptr;
    int offset = 0, length = 1;
    if (!scalar) {
        array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(args[1].asObject()));
        if (!array || array->element_type != ValueType::BYTE) return fail(host, "Ljava/lang/NullPointerException;", "byte array");
        offset = args.size() == 4 ? args[2].asInt() : 0;
        length = args.size() == 4 ? args[3].asInt() : static_cast<int>(array->length());
        if (offset < 0 || length < 0 || size_t(offset) + size_t(length) > array->length())
            return fail(host, "Ljava/lang/IndexOutOfBoundsException;", "byte array range");
    }
    if (!length) return read ? Value::makeInt(0) : Value();
    // Own the native bytes while the interpreter lock is released.
    std::vector<char> data(read ? std::min(length, 65536) : length);
    if (!read) {
        if (scalar) data[0] = static_cast<char>(args[1].asInt());
        else std::copy_n(array->bytes.begin() + offset, length, data.begin());
    }
    int count = 0;
    int timeout = 0;
    if (read) {
        std::lock_guard<std::mutex> lock(conn->mutex);
        timeout = conn->timeout;
    }
    if (!transfer(host, conn->socket, conn->mutex, timeout, name.c_str(), [&](SOCKET fd) -> int {
        if (read) {
            count = recv(fd, data.data(), static_cast<int>(data.size()), 0);
            return count < 0 ? WSAGetLastError() : 0;
        }
        const int sent = send(fd, data.data() + count, length - count, 0);
        if (sent <= 0) return sent == 0 ? WSAECONNRESET : WSAGetLastError();
        count += sent;
        return count == length ? 0 : WSAEINPROGRESS;
    })) return {};
    if (!read) return {};
    if (!count) return Value::makeInt(-1);
    if (scalar) return Value::makeInt(static_cast<unsigned char>(data[0]));
    std::copy_n(data.begin(), count, array->bytes.begin() + offset);
    return Value::makeInt(count);
}
} // namespace

Value acceptJavaSocket(InterpreterHost& host, SOCKET& listener, std::mutex& mutex, bool& closed, int timeout) {
    sockaddr_storage peer{};
    int length = sizeof(peer);
    SOCKET fd = INVALID_SOCKET;
    bool cancelled = false;
    if (!transfer(host, listener, mutex, timeout, "accept", [&](SOCKET server) {
        fd = ::accept(server, reinterpret_cast<sockaddr*>(&peer), &length);
        return fd == INVALID_SOCKET ? WSAGetLastError() : 0;
    }, &cancelled)) {
        // The server loops catch IOException and retry until isClosed(). Once
        // the worker is stopped, close the listener so they can unwind.
        if (cancelled) {
            std::lock_guard<std::mutex> lock(mutex);
            if (listener != INVALID_SOCKET) closesocket(listener);
            listener = INVALID_SOCKET;
            closed = true;
        }
        return {};
    }
    auto* conn = host.heap().create<Connection>();
    conn->socket = fd;
    WSADATA wsa{};
    conn->winsock = WSAStartup(MAKEWORD(2,2), &wsa) == 0;
    u_long nonblocking = 1;
    if (!conn->winsock || ioctlsocket(fd, FIONBIO, &nonblocking)) {
        closesocket(fd);
        conn->socket = INVALID_SOCKET;
        return fail(host, kSocketError, "Could not initialize accepted socket");
    }
    const bool ipv4 = peer.ss_family == AF_INET;
    auto* bytes = host.newArray(ValueType::BYTE, ipv4 ? 4 : 16);
    const void* ip = ipv4 ? static_cast<void*>(&reinterpret_cast<sockaddr_in*>(&peer)->sin_addr) :
                            static_cast<void*>(&reinterpret_cast<sockaddr_in6*>(&peer)->sin6_addr);
    std::memcpy(bytes->bytes.data(), ip, bytes->length());
    conn->setField("peer", host.callMethod("Ljava/net/InetAddress;", "getByAddress", "([B)Ljava/net/InetAddress;", {Value::makeArray(bytes)}));
    return Value::makeObject(conn);
}

void registerAcceptedSocketIo(BuiltinRegistry& reg) {
    for (const auto* sig : {"getInetAddress()Ljava/net/InetAddress;", "getInputStream()Ljava/io/InputStream;",
                            "getOutputStream()Ljava/io/OutputStream;", "setSoTimeout(I)V", "getSoTimeout()I", "close()V", "isClosed()Z"}) {
        reg.registerMethod(std::string(kSocket) + "->" + sig, [](InterpreterHost& host, const std::vector<Value>& args,
                                                                const std::string&, const std::string& name) -> Value {
            auto* conn = dynamic_cast<Connection*>(static_cast<JavaObject*>(args.front().asObject()));
            if (!conn) return fail(host, kSocketError, "Unconnected socket");
            std::lock_guard<std::mutex> guard(conn->mutex);
            if (name == "getInetAddress") return conn->getField("peer");
            if (name == "isClosed") return Value::makeBool(conn->socket == INVALID_SOCKET);
            if (name == "close") {
                if (conn->socket != INVALID_SOCKET && closesocket(conn->socket)) return fail(host, kSocketError, "closesocket failed");
                conn->socket = INVALID_SOCKET;
                return {};
            }
            if (conn->socket == INVALID_SOCKET) return fail(host, kSocketError, "Socket closed");
            if (name == "getSoTimeout") return Value::makeInt(conn->timeout);
            if (name == "setSoTimeout") {
                if (args[1].asInt() < 0) return fail(host, "Ljava/lang/IllegalArgumentException;", "Negative timeout");
                conn->timeout = args[1].asInt();
                return {};
            }
            auto value = conn->getField(name);
            if (!value.asObject()) {
                auto* stream = host.newObject(name == "getInputStream" ? kInput : kOutput);
                stream->setField("socket", args[0]);
                value = Value::makeObject(stream);
                conn->setField(name, value);
            }
            return value;
        });
    }
    for (const auto* sig : {"read()I", "read([B)I", "read([BII)I", "close()V"}) reg.registerMethod(std::string(kInput) + "->" + sig, streamCall);
    for (const auto* sig : {"write(I)V", "write([B)V", "write([BII)V", "flush()V", "close()V"}) reg.registerMethod(std::string(kOutput) + "->" + sig, streamCall);
}
} // namespace tvbox
#endif
