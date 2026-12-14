#pragma once

#include <winsock2.h>
#undef VOID
#include "interpreter/bytecode_interpreter.h"

namespace tvbox {
inline bool serverSocketContract(DexBundle& bundle, ObjectHeap& heap) {
    struct Host final : BytecodeInterpreter {
        using BytecodeInterpreter::BytecodeInterpreter;
        std::string exception, detail;
        void throwException(const std::string& type, const std::string& message) override {
            exception = type;
            detail = message;
            BytecodeInterpreter::throwException(type, message);
        }
    } host(bundle, heap), conflict(bundle, heap), closed(bundle, heap);
    const std::string server = "Ljava/net/ServerSocket;";
    const std::string endpoint = "Ljava/net/InetSocketAddress;";
    const std::string bindSig = "(Ljava/net/SocketAddress;)V";
    auto make = [&](const std::string& type) { return Value::makeObject(host.newObject(type)); };
    auto address = [&](int port) {
        auto ep = make(endpoint);
        host.callMethod(endpoint, "<init>", "(Ljava/lang/String;I)V",
                        {ep, Value::makeString("127.0.0.1"), Value::makeInt(port)});
        return ep;
    };
    auto fresh = [&] {
        auto sock = make(server);
        host.callMethod(server, "<init>", "()V", {sock});
        host.callMethod(server, "setReuseAddress", "(Z)V", {sock, Value::makeBool(true)});
        return sock;
    };
    auto portOf = [&](Value sock) { return host.callMethod(server, "getLocalPort", "()I", {sock}).asInt(); };
    auto first = fresh();
    if (portOf(first) != -1) return false;
    host.callMethod(server, "bind", bindSig, {first, address(0)});
    const int port = portOf(first);
    if (port < 1 || port > 65535 || host.callFailed()) return false;
    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    peer.sin_port = htons(static_cast<u_short>(port));
    SOCKET client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET) return false;
    const int connected = ::connect(client, reinterpret_cast<sockaddr*>(&peer), sizeof(peer));
    struct ClientGuard { SOCKET fd; ~ClientGuard() { closesocket(fd); } } guard{client};
    if (connected != 0) return false;
    DWORD client_timeout = 2000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&client_timeout), sizeof(client_timeout));
    const auto sock = host.callMethod(server, "accept", "()Ljava/net/Socket;", {first});
    const std::string socketClass = "Ljava/net/Socket;";
    const std::string inet = "Ljava/net/InetAddress;";
    const auto ip = host.callMethod(socketClass, "getInetAddress", "()" + inet, {sock});
    if (host.callMethod(inet, "getHostAddress", "()Ljava/lang/String;", {ip}).asString() != "127.0.0.1" ||
        !host.callMethod(inet, "isLoopbackAddress", "()Z", {ip}).asBool()) return false;
    const auto input = host.callMethod(socketClass, "getInputStream", "()Ljava/io/InputStream;", {sock});
    const auto output = host.callMethod(socketClass, "getOutputStream", "()Ljava/io/OutputStream;", {sock});
    const auto inClass = static_cast<JavaObject*>(input.asObject())->class_name;
    const auto outClass = static_cast<JavaObject*>(output.asObject())->class_name;
    host.callMethod(socketClass, "setSoTimeout", "(I)V", {sock, Value::makeInt(50)});
    Host timed(bundle, heap);
    timed.callMethod(inClass, "read", "()I", {input});
    if (timed.exception != "Ljava/net/SocketTimeoutException;") return false;
    if (send(client, "\xff" "abc", 4, 0) != 4 || host.callMethod(inClass, "read", "()I", {input}).asInt() != 255) return false;
    auto* buf = host.newArray(ValueType::BYTE, 5);
    const auto bytes = Value::makeArray(buf);
    int received = 0;
    while (received < 3) {
        const int n = host.callMethod(inClass, "read", "([BII)I", {input, bytes, Value::makeInt(1 + received), Value::makeInt(3 - received)}).asInt();
        if (n <= 0) return false;
        received += n;
    }
    host.callMethod(outClass, "write", "([BII)V", {output, bytes, Value::makeInt(1), Value::makeInt(3)});
    host.callMethod(outClass, "write", "(I)V", {output, Value::makeInt(255)});
    host.callMethod(outClass, "flush", "()V", {output});
    char echoed[4];
    if (recv(client, echoed, 4, MSG_WAITALL) != 4 || std::memcmp(echoed, "abc\xff", 4) != 0) return false;
    if (shutdown(client, SD_SEND) || host.callMethod(inClass, "read", "([B)I", {input, bytes}).asInt() != -1) return false;
    host.callMethod(outClass, "close", "()V", {output});
    if (!host.callMethod(socketClass, "isClosed", "()Z", {sock}).asBool()) return false;
    host.callMethod(server, "setSoTimeout", "(I)V", {first, Value::makeInt(20)});
    Host accept_timeout(bundle, heap);
    accept_timeout.callMethod(server, "accept", "()Ljava/net/Socket;", {first});
    if (accept_timeout.exception != "Ljava/net/SocketTimeoutException;") return false;
    std::puts("accepted socket: peer, read timeout/recovery, binary echo, EOF, stream close and accept timeout passed");
    auto next = fresh();
    auto same = address(port);
    conflict.callMethod(server, "bind", bindSig, {next, same});
    if (!conflict.callFailed() || conflict.exception != "Ljava/net/BindException;" ||
        !bundle.isAssignable(conflict.exception, "Ljava/io/IOException;") ||
        (conflict.detail != "bind: WSA 10048" && conflict.detail != "bind: WSA 10013") || portOf(next) != -1) return false;
    host.callMethod(server, "close", "()V", {first});
    host.callMethod(server, "close", "()V", {first});
    if (!host.callMethod(server, "isClosed", "()Z", {first}).asBool() ||
        !host.callMethod(server, "isBound", "()Z", {first}).asBool() || portOf(first) != port) return false;
    closed.callMethod(server, "bind", bindSig, {first, same});
    if (!closed.callFailed() || closed.exception != "Ljava/net/SocketException;" || closed.detail != "ServerSocket closed") return false;
    host.callMethod(server, "bind", "(Ljava/net/SocketAddress;I)V", {next, same, Value::makeInt(1)});
    if (portOf(next) != port || host.callFailed()) return false;
    host.callMethod(server, "close", "()V", {next});
    auto direct = make(server);
    host.callMethod(server, "<init>", "(I)V", {direct, Value::makeInt(port)});
    if (portOf(direct) != port || host.callFailed()) return false;
    host.callMethod(server, "close", "()V", {direct});
    std::printf("ServerSocket loopback port=%d connect=ok conflict=%s close/rebind=ok\n", port, conflict.detail.c_str());
    return !host.callFailed();
}
} // namespace tvbox
