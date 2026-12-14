#include "runtime/java_net_crypto.h"
#include "runtime/java_socket_io.h"

#include <algorithm>
#include <atomic>
#include <unordered_set>
#include <charconv>
#include <cctype>
#include <chrono>
#include <thread>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <future>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#undef VOID
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#endif

#include "http/proxy_content_range.h"
#include "http/http_client.h"
#include "http/cloud_cookies.h"
#include "http/transfer_audit.h"
#include "core/transport_trace.h"
#include "http/dns_message.h"
#include "http/pow_challenge.h"
#include "http/pow_rsw.h"
#include "http/maccms_search.h"
#include "http/http_request.h"
#include "json/json_parser.h"
#include "json/json_builder.h"
#include "platform/windows/win_utils.h"
#include "runtime/java_charset.h"
#include "runtime/java_json.h"
#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

JavaObject* makeHttpResponseBody(InterpreterHost& host, std::string bytes, const std::string& content_type) {
    auto* body = host.newObject("Lokhttp3/ResponseBody;");
    body->setField("contentLength", Value::makeLong(static_cast<int64_t>(bytes.size())));
    body->setField("string", Value::makeString(std::move(bytes)));
    body->setField("contentType", Value::makeString(content_type));
    return body;
}

namespace {
const char* kTag = "net_crypto";

// Catch clauses depend on the exception class, not the localized error string.
const char* httpException(const HttpResponse& response) {
    switch (response.failure()) {
        case HttpResponse::Failure::NameResolution: return "Ljava/net/UnknownHostException;";
        case HttpResponse::Failure::Connect: return "Ljava/net/ConnectException;";
        case HttpResponse::Failure::Timeout: return "Ljava/net/SocketTimeoutException;";
        default: return "Ljava/io/IOException;";
    }
}

const Value& arg(const std::vector<Value>& args, size_t i) {
    static const Value empty;
    return i < args.size() ? args[i] : empty;
}

std::string sval(const Value& v) { return javaStringOf(v); }

// Encode complete UTF-8 characters, never unescape percent sequences produced earlier.
std::string androidUriEncode(const std::string& input, const std::string& allow = {}) {
    static constexpr char hex[] = "0123456789ABCDEF";
    const auto units = str::utf8ToUtf16(allow);
    std::unordered_set<char16_t> extra(units.begin(), units.end());
    std::string output;
    output.reserve(input.size());
    for (size_t i = 0; i < input.size();) {
        const unsigned char c = input[i];
        size_t end = i + 1;
        while (end < input.size() && (input[end] & 0xc0) == 0x80) ++end;
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    std::string_view("_-!.~'()*").find(c) != std::string_view::npos;
        if (!keep && !extra.empty()) {
            if (c < 128) keep = extra.count(c) != 0;
            else {
                const auto chars = str::utf8ToUtf16(input.substr(i, end - i));
                keep = !chars.empty() && std::all_of(chars.begin(), chars.end(), [&](char16_t ch) { return extra.count(ch); });
            }
        }
        if (keep) output.append(input, i, end - i);
        else for (size_t j = i; j < end; ++j) {
            const unsigned char byte = input[j];
            output += '%';
            output += hex[byte >> 4];
            output += hex[byte & 15];
        }
        i = end;
    }
    return output;
}

constexpr char kRsaFactory[] = "Ljava/security/KeyFactory;";
constexpr char kRsaPublicSpec[] = "Ljava/security/spec/X509EncodedKeySpec;";
constexpr char kRsaPrivateSpec[] = "Ljava/security/spec/PKCS8EncodedKeySpec;";

#ifdef _WIN32
struct RsaKeyHandle {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    ~RsaKeyHandle() {
        if (key) BCryptDestroyKey(key);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    bool import(const std::string& der, bool private_key) {
        if (der.empty() || der.size() > 64 * 1024) return false;
        auto bytes = reinterpret_cast<const BYTE*>(der.data());
        DWORD length = static_cast<DWORD>(der.size());
        if (!private_key) {
            CERT_PUBLIC_KEY_INFO* info = nullptr;
            if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, bytes, length,
                                     CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &length)) return false;
            bool ok = std::strcmp(info->Algorithm.pszObjId, szOID_RSA_RSA) == 0 &&
                      CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, nullptr, &key);
            LocalFree(info);
            return ok;
        }
        CRYPT_PRIVATE_KEY_INFO* info = nullptr;
        if (!CryptDecodeObjectEx(X509_ASN_ENCODING, PKCS_PRIVATE_KEY_INFO, bytes, length,
                                 CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &length)) return false;
        BYTE* blob = nullptr;
        DWORD blob_size = 0;
        bool ok = std::strcmp(info->Algorithm.pszObjId, szOID_RSA_RSA) == 0 &&
                  CryptDecodeObjectEx(X509_ASN_ENCODING, PKCS_RSA_PRIVATE_KEY, info->PrivateKey.pbData,
                                      info->PrivateKey.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr,
                                      &blob, &blob_size) &&
                  BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0) == 0 &&
                  BCryptImportKeyPair(algorithm, nullptr, LEGACY_RSAPRIVATE_BLOB, &key, blob, blob_size, 0) == 0;
        if (blob) { SecureZeroMemory(blob, blob_size); LocalFree(blob); }
        SecureZeroMemory(info->PrivateKey.pbData, info->PrivateKey.cbData);
        LocalFree(info);
        return ok;
    }
};
#endif

Value makeByteArray(InterpreterHost& host, const std::string& bytes);
JavaObject* object(const Value& value);
HttpResponse performWithDns(InterpreterHost& host, const HttpRequest& request, const Value& resolver);

Value invokeOkHttpInterceptor(InterpreterHost& host, JavaObject* call, const Value& request,
                              JavaList* interceptors, size_t index) {
    if (interceptors == nullptr || index >= interceptors->items.size()) {
        if (call == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "OkHttp Call is null");
            return Value();
        }
        const Value previous_request = call->getField("request");
        call->setField("request", request);
        const auto result = host.callMethod("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;",
                                            {Value::makeObject(call)});
        call->setField("request", previous_request);
        return result;
    }

    const auto& interceptor_value = interceptors->items[index];
    auto* interceptor = object(interceptor_value);
    if (interceptor == nullptr) {
        host.throwException("Ljava/lang/NullPointerException;", "OkHttp interceptor is null");
        return Value();
    }
    auto* chain = host.newObject("Lokhttp3/Interceptor$Chain;");
    chain->setField("request", request);
    chain->setField("call", Value::makeObject(call));
    chain->setField("interceptors", Value::makeObject(interceptors));
    chain->setField("nextIndex", Value::makeInt(static_cast<int32_t>(index + 1)));
    const bool network = index >= static_cast<size_t>(call->getField("applicationInterceptorCount").asInt());
    chain->setField("networkInterceptor", Value::makeBool(network));
    chain->setField("proceeded", Value::makeBool(false));
    const auto response = host.callMethod(interceptor->class_name, "intercept",
                                          "(Lokhttp3/Interceptor$Chain;)Lokhttp3/Response;",
                                          {interceptor_value, Value::makeObject(chain)});
    if (network && !host.callFailed() && !chain->getField("proceeded").asBool()) {
        host.throwException("Ljava/lang/IllegalStateException;", "Network interceptor must call proceed exactly once");
        return Value();
    }
    return response;
}

JavaObject* copyHeaders(InterpreterHost& host, const JavaObject* source) {
    if (source == nullptr) return nullptr;
    const auto* fields = dynamic_cast<const JavaMap*>(object(source->getField("toMultimap")));
    const auto* names = dynamic_cast<const JavaList*>(object(source->getField("names")));
    const auto* values = dynamic_cast<const JavaList*>(object(source->getField("values")));
    auto* copied_fields = host.newMap();
    auto* copied_names = host.newList();
    auto* copied_values = host.newList();
    if (fields != nullptr) {
        for (const auto& [name, value] : fields->entries) {
            const auto* entries = dynamic_cast<const JavaList*>(object(value));
            auto* copied_entries = host.newList();
            if (entries != nullptr) copied_entries->items = entries->items;
            copied_fields->put(name, Value::makeObject(copied_entries));
        }
    }
    if (names != nullptr) copied_names->items = names->items;
    if (values != nullptr) copied_values->items = values->items;
    auto* result = host.newObject("Lokhttp3/Headers;");
    result->setField("toMultimap", Value::makeObject(copied_fields));
    result->setField("names", Value::makeObject(copied_names));
    result->setField("values", Value::makeObject(copied_values));
    return result;
}

struct ResolvedAddress {
    std::string text;
    std::string bytes;
};

constexpr char kDnsInterface[] = "Lokhttp3/Dns;";
constexpr char kDnsLookup[] = "(Ljava/lang/String;)Ljava/util/List;";
constexpr char kDohBuilder[] = "Lokhttp3/dnsoverhttps/DnsOverHttps$Builder;";

std::string ipText(const std::string& bytes) {
    const auto family = bytes.size() == 4 ? AF_INET : bytes.size() == 16 ? AF_INET6 : 0;
    char text[INET6_ADDRSTRLEN]{};
    return family && inet_ntop(family, bytes.data(), text, sizeof(text)) ? text : std::string();
}

Value inetAddress(InterpreterHost& host, const std::string& name, const std::string& bytes) {
    const auto text = ipText(bytes);
    if (text.empty()) return Value::makeObject(nullptr);
    auto* value = host.newObject("Ljava/net/InetAddress;");
    value->setField("hostAddress", Value::makeString(text));
    value->setField("hostName", Value::makeString(name.empty() ? text : name));
    value->setField("address", Value::makeString(bytes));
    return Value::makeObject(value);
}

bool validDohEndpoint(const std::string& url) {
    if (!str::startsWith(str::toLower(url), "https://") || url.size() <= 8 ||
        url.find_first_of("# \t\r\n") != url.npos || url.find('\0') != url.npos) return false;
    const auto authority = url.substr(8, url.find_first_of("/?", 8) - 8);
    return !authority.empty() && authority.find('@') == authority.npos;
}

std::vector<ResolvedAddress> dohLookup(InterpreterHost& host, const DohOptions& options,
                                       const std::string& hostname) {
    if (!validDohEndpoint(options.endpoint)) return {};
    std::vector<ResolvedAddress> result;
    for (const auto type : {dns::kA, dns::kAaaa}) {
        if (type == dns::kAaaa && !options.include_ipv6) break;
        const auto query = dns::query(hostname, type);
        if (query.empty()) break;
        HttpRequest request(options.endpoint);
        request.setFollowRedirects(false).setTimeoutMs(5000);
        request.addHeader("Accept", "application/dns-message");
        if (options.post) {
            request.setMethod(HttpMethod::POST).setBody(query, "application/dns-message");
        } else {
            auto encoded = str::base64Encode(query);
            while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
            std::replace(encoded.begin(), encoded.end(), '+', '-');
            std::replace(encoded.begin(), encoded.end(), '/', '_');
            request.addParam("dns", encoded);
        }
        HttpResponse response;
        if (options.bootstrap.empty()) {
            response = performWithDns(host, request, options.system_dns);
        } else {
            HttpClient client;
            response = client.performResolved(request, [&](const std::string&) { return options.bootstrap; },
                [&](const auto& operation) { host.runBlockingIo(operation, true); });
        }
        if (host.callFailed()) break;
        auto content_type = str::toLower(response.header("Content-Type"));
        content_type = str::trim(content_type.substr(0, content_type.find(';')));
        if (response.hasError() || response.statusCode() != 200 || content_type != "application/dns-message") continue;
        for (const auto& bytes : dns::addresses(response.body(), hostname, type)) {
            auto text = ipText(bytes);
            if (!text.empty()) result.push_back({std::move(text), bytes});
        }
    }
    TVBOX_LOGD(kTag, "DoH result count=%zu", result.size());
    return result;
}

Value dnsList(InterpreterHost& host, const std::string& hostname, const std::vector<ResolvedAddress>& addresses) {
    if (host.callFailed()) return {};
    if (addresses.empty()) {
        host.throwException("Ljava/net/UnknownHostException;", "DNS lookup returned no addresses");
        return {};
    }
    auto* list = host.newList();
    for (const auto& address : addresses) list->items.push_back(inetAddress(host, hostname, address.bytes));
    return Value::makeObject(list);
}

std::vector<std::string> dnsResultAddresses(const JavaList* list) {
    std::vector<std::string> result;
    if (!list) return result;
    for (const auto& entry : list->items) {
        const auto* address = object(entry);
        if (!address || address->class_name != "Ljava/net/InetAddress;") continue;
        const auto text = ipText(sval(address->getField("address")));
        if (!text.empty() && std::find(result.begin(), result.end(), text) == result.end()) result.push_back(text);
    }
    return result;
}

#ifdef _WIN32
struct Winsock {
        bool ready = false;
        Winsock() {
            WSADATA data{};
            ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }
        ~Winsock() { if (ready) WSACleanup(); }
};
#endif

std::vector<ResolvedAddress> resolveAddresses(const std::string& name) {
    if (name.find('\0') != std::string::npos) return {};
#ifdef _WIN32
    const Winsock winsock;
    if (!winsock.ready) return {};
    const auto wide_name = platform::wideFromUtf8(name);
    if (wide_name.empty()) return {};
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    ADDRINFOW* output = nullptr;
    if (GetAddrInfoW(wide_name.c_str(), nullptr, &hints, &output) != 0) return {};
    const std::unique_ptr<ADDRINFOW, decltype(&FreeAddrInfoW)> addresses(output, FreeAddrInfoW);
#else
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* output = nullptr;
    if (getaddrinfo(name.c_str(), nullptr, &hints, &output) != 0) return {};
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(output, freeaddrinfo);
#endif
    std::vector<ResolvedAddress> result;
    for (const auto* entry = addresses.get(); entry != nullptr; entry = entry->ai_next) {
        const void* bytes = nullptr;
        size_t count = 0;
        if (entry->ai_family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in)) {
            bytes = &reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr;
            count = 4;
        } else if (entry->ai_family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6)) {
            bytes = &reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr;
            count = 16;
        }
        char text[INET6_ADDRSTRLEN]{};
        if (!bytes || !inet_ntop(entry->ai_family, bytes, text, sizeof(text))) continue;
        if (std::none_of(result.begin(), result.end(), [&](const auto& item) { return item.text == text; })) {
            result.push_back({text, std::string(static_cast<const char*>(bytes), count)});
        }
    }
    return result;
}

#ifdef _WIN32
struct Listener final : JavaObject {
    Listener() : JavaObject("Ljava/net/ServerSocket;") {}
    ~Listener() override { if (socket != INVALID_SOCKET) closesocket(socket); }
    bool traceReferences(HeapTracer& tracer) const override { traceObjectFields(tracer); return true; }
    Winsock winsock;
    SOCKET socket = INVALID_SOCKET;
    int port = -1;
    bool closed = false;
    bool reuse = false;
    int timeout = 0;
    std::mutex mutex;
};

Value socketFailure(InterpreterHost& host, const std::string& message,
                    const char* type = "Ljava/net/SocketException;") {
    host.throwException(type, message);
    return {};
}

bool validPort(InterpreterHost& host, int port) {
    if (port >= 0 && port <= 65535) return true;
    host.throwException("Ljava/lang/IllegalArgumentException;", "Port out of range: " + std::to_string(port));
    return false;
}

Value listenOn(InterpreterHost& host, Listener& state, int port, int backlog, const std::string& bytes) {
    if (!validPort(host, port)) return {};
    if (!state.winsock.ready) return socketFailure(host, "WSAStartup failed");
    sockaddr_storage endpoint{};
    int length;
    if (bytes.size() == 16) {
        auto& address = reinterpret_cast<sockaddr_in6&>(endpoint);
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(static_cast<u_short>(port));
        std::memcpy(&address.sin6_addr, bytes.data(), 16);
        length = sizeof(address);
    } else {
        if (!bytes.empty() && bytes.size() != 4) return socketFailure(host, "Invalid IPv4 address");
        auto& address = reinterpret_cast<sockaddr_in&>(endpoint);
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<u_short>(port));
        if (!bytes.empty()) std::memcpy(&address.sin_addr, bytes.data(), 4);
        length = sizeof(address);
    }
    auto* address = reinterpret_cast<sockaddr*>(&endpoint);
    SOCKET candidate = ::socket(address->sa_family, SOCK_STREAM, IPPROTO_TCP);
    if (candidate == INVALID_SOCKET) return socketFailure(host, "socket: WSA " + std::to_string(WSAGetLastError()));
    // Windows SO_REUSEADDR permits a second active listener to steal the port.
    // Use exclusive binding and emulate the Java reuse flag as in exclusive-bind mode.
    const BOOL exclusive = TRUE;
    const char* failed = nullptr;
    u_long nonblocking = 1;
    if (ioctlsocket(candidate, FIONBIO, &nonblocking)) failed = "ioctlsocket";
    else if (setsockopt(candidate, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive))) failed = "setsockopt";
    else if (::bind(candidate, address, length)) failed = "bind";
    else if (::listen(candidate, backlog > 0 ? backlog : 50)) failed = "listen";
    else if (getsockname(candidate, address, &length)) failed = "getsockname";
    if (failed) {
        const int error = WSAGetLastError();
        closesocket(candidate);
        return socketFailure(host, std::string(failed) + ": WSA " + std::to_string(error),
                             std::strcmp(failed, "bind") == 0 ? "Ljava/net/BindException;" : "Ljava/net/SocketException;");
    }
    state.socket = candidate;
    state.port = ntohs(address->sa_family == AF_INET ? reinterpret_cast<sockaddr_in*>(address)->sin_port
                                                     : reinterpret_cast<sockaddr_in6*>(address)->sin6_port);
    return {};
}

void registerServerSockets(BuiltinRegistry& reg) {
    const std::string endpoint = "Ljava/net/InetSocketAddress;->";
    for (const std::string sig : {"(I)V", "(Ljava/lang/String;I)V", "(Ljava/net/InetAddress;I)V"}) {
        reg.registerMethod(endpoint + "<init>" + sig, [sig](InterpreterHost& host, const std::vector<Value>& args,
                                                            const std::string&, const std::string&) -> Value {
            auto* receiver = object(args[0]);
            const int port = args.back().asInt();
            if (!validPort(host, port)) return {};
            Value address;
            if (sig == "(Ljava/lang/String;I)V") {
                const auto name = sval(args[1]);
                if (args[1].type != ValueType::STRING && !object(args[1])) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Null hostname");
                    return {};
                }
                receiver->setField("hostname", args[1]);
                std::vector<ResolvedAddress> found;
                host.runBlockingIo([&] { found = resolveAddresses(name.empty() ? "localhost" : name); });
                if (!found.empty()) address = inetAddress(host, name, found.front().bytes);
                else receiver->setField("unresolved", Value::makeBool(true));
            } else if (args.size() == 3) address = args[1];
            if (!object(address)) address = inetAddress(host, "", std::string(4, '\0'));
            if (!receiver->getField("unresolved").asBool()) receiver->setField("inetAddress", address);
            if (!receiver->hasField("hostname") && object(address))
                receiver->setField("hostname", object(address)->getField("hostName"));
            receiver->setField("port", Value::makeInt(port));
            return {};
        });
    }
    reg.registerMethod("Ljava/net/InetSocketAddress;->createUnresolved(Ljava/lang/String;I)Ljava/net/InetSocketAddress;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* sa = host.newObject("Ljava/net/InetSocketAddress;");
            sa->setField("hostname", arg(args, 0));
            sa->setField("port", arg(args, 1));
            sa->setField("unresolved", Value::makeBool(true));
            return Value::makeObject(sa);
        });
    reg.registerMethod("Ljava/net/InetSocketAddress;->getHostString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* sa = object(arg(args, 0));
            const auto h = sa->getField("hostname");
            return h.isNull() ? Value::makeString(std::string()) : h;
        });
    reg.registerMethod("Ljava/net/InetSocketAddress;->getHostName()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* sa = object(arg(args, 0));
            const auto h = sa->getField("hostname");
            return h.isNull() ? Value::makeObject(nullptr) : h;
        });
    for (const auto* sig : {"getPort()I", "getAddress()Ljava/net/InetAddress;"}) {
        reg.registerMethod(endpoint + sig, [](InterpreterHost&, const std::vector<Value>& args,
                                              const std::string&, const std::string& name) {
            return object(args[0])->getField(name == "getPort" ? "port" : "inetAddress");
        });
    }
    const std::string server = "Ljava/net/ServerSocket;->";
    for (const auto* sig : {"<init>()V", "<init>(I)V", "<init>(II)V", "<init>(IILjava/net/InetAddress;)V",
                            "bind(Ljava/net/SocketAddress;)V", "bind(Ljava/net/SocketAddress;I)V", "close()V",
                            "getLocalPort()I", "isClosed()Z", "isBound()Z", "setReuseAddress(Z)V", "getReuseAddress()Z",
                            "setSoTimeout(I)V", "getSoTimeout()I", "accept()Ljava/net/Socket;"}) {
        reg.registerMethod(server + sig, [](InterpreterHost& host, const std::vector<Value>& args,
                                            const std::string&, const std::string& name) -> Value {
            auto* receiver = object(args[0]);
            auto* state = dynamic_cast<Listener*>(object(receiver->getField("nativeListener")));
            if (name == "<init>" && !state) {
                state = host.heap().create<Listener>();
                receiver->setField("nativeListener", Value::makeObject(state));
            }
            if (!state) return socketFailure(host, "Uninitialized ServerSocket");
            std::unique_lock<std::mutex> lock(state->mutex);
            if (name == "getLocalPort") return Value::makeInt(state->port);
            if (name == "isClosed") return Value::makeBool(state->closed);
            if (name == "isBound") return Value::makeBool(state->port >= 0);
            if (name == "close") {
                if (state->socket != INVALID_SOCKET && closesocket(state->socket))
                    return socketFailure(host, "closesocket: WSA " + std::to_string(WSAGetLastError()));
                state->socket = INVALID_SOCKET;
                state->closed = true;
                return {};
            }
            if (state->closed) return socketFailure(host, "ServerSocket closed");
            if (name == "setReuseAddress") { state->reuse = args[1].asBool(); return {}; }
            if (name == "getReuseAddress") return Value::makeBool(state->reuse);
            if (name == "accept") {
                if (state->port < 0) return socketFailure(host, "ServerSocket unbound");
                const int timeout = state->timeout;
                lock.unlock();
                return acceptJavaSocket(host, state->socket, state->mutex, state->closed, timeout);
            }
            if (name == "getSoTimeout") return Value::makeInt(state->timeout);
            if (name == "setSoTimeout") {
                if (args[1].asInt() < 0) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Negative timeout");
                    return {};
                }
                state->timeout = args[1].asInt();
                return {};
            }
            if (state->port >= 0) return socketFailure(host, "ServerSocket already bound");
            if (name == "<init>" && args.size() == 1) return {};
            int port = 0;
            JavaObject* address = nullptr;
            if (name == "bind") {
                if (auto* ep = object(args[1])) {
                    if (ep->class_name != "Ljava/net/InetSocketAddress;" || !ep->hasField("port")) {
                        host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid SocketAddress");
                        return {};
                    }
                    if (ep->getField("unresolved").asBool()) return socketFailure(host, "Unresolved bind address");
                    port = ep->getField("port").asInt();
                    address = object(ep->getField("inetAddress"));
                }
            } else {
                port = args[1].asInt();
                address = object(arg(args, 3));
            }
            return listenOn(host, *state, port, args.size() > 2 ? args[2].asInt() : 50,
                            address ? address->getField("address").asString() : std::string());
        });
    }
}
#endif

void registerDnsBuiltins(BuiltinRegistry& registry) {
    const auto dns = [](InterpreterHost& host, const std::vector<Value>&,
                        const std::string&, const std::string&) { return host.safeDns(); };
    registry.registerMethod(std::string(kCatVodSpiderClass) + "->safeDns()Lokhttp3/Dns;", dns);
    registry.registerMethod("Lcom/github/catvod/net/OkHttp;->dns()Lokhttp3/Dns;", dns);
    const std::string ok_dns = kCatVodDnsClass;
    registry.registerMethod(ok_dns + "-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod(ok_dns + "->clear()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (auto* dns = dynamic_cast<JavaOkDns*>(object(arg(args, 0)))) dns->overrides.clear();
            return Value();
        });
    registry.registerMethod(ok_dns + "->addAll(Ljava/util/List;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* dns = dynamic_cast<JavaOkDns*>(object(arg(args, 0)));
            const auto* rules = dynamic_cast<const JavaList*>(object(arg(args, 1)));
            if (dns && rules) {
                for (const auto& rule : rules->items) dns->overrides.add(sval(rule));
            }
            return Value();
        });
    const auto lookup = [](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string&) {
        const auto& input = arg(args, 1);
        const std::string name = input.type == ValueType::INT && input.asInt() == 0
            ? std::string() : sval(input);
        const auto* dns = dynamic_cast<const JavaOkDns*>(object(arg(args, 0)));
        const auto* doh = dynamic_cast<const JavaDoh*>(object(arg(args, 0)));
        if (doh) return dnsList(host, name, dohLookup(host, doh->options, name));
        const std::string target = dns ? dns->overrides.target(name) : std::string();
        const auto fallback = dns ? dns->fallback : DohOptions{};
        std::vector<ResolvedAddress> addresses;
        if (!name.empty()) host.runBlockingIo([&] { addresses = resolveAddresses(target.empty() ? name : target); });
        if (addresses.empty() && target.empty() && !name.empty() && !fallback.endpoint.empty()) {
            addresses = dohLookup(host, fallback, name);
        }
        return dnsList(host, name, addresses);
    };
    registry.registerMethod("Lokhttp3/Dns;->lookup(Ljava/lang/String;)Ljava/util/List;", lookup);
    registry.registerMethod(ok_dns + "->lookup(Ljava/lang/String;)Ljava/util/List;", lookup);
    registry.registerMethod(std::string(kDohClass) + "->lookup" + kDnsLookup, lookup);
    registry.registerMethod("Ljava/net/InetAddress;->getLocalHost()Ljava/net/InetAddress;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            std::string name;
            std::vector<ResolvedAddress> addresses;
            host.runBlockingIo([&] {
#ifdef _WIN32
                wchar_t buffer[256]{};
                DWORD length = 256;
                if (GetComputerNameExW(ComputerNameDnsHostname, buffer, &length))
                    name = platform::utf8FromWide(std::wstring(buffer, length));
#else
                char buffer[256]{};
                if (gethostname(buffer, sizeof(buffer) - 1) == 0) name = buffer;
#endif
                if (!name.empty()) addresses = resolveAddresses(name);
            });
            if (!addresses.empty()) return inetAddress(host, name, addresses.front().bytes);
            host.throwException("Ljava/net/UnknownHostException;", "Local host resolution failed");
            return Value();
        });
    registry.registerMethod("Ljava/net/InetAddress;->getByName(Ljava/lang/String;)Ljava/net/InetAddress;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto name = sval(arg(args, 0));
            if (name.empty() || (arg(args, 0).type == ValueType::INT && arg(args, 0).asInt() == 0)) name = "localhost";
            std::vector<ResolvedAddress> addresses;
            host.runBlockingIo([&] { addresses = resolveAddresses(name); });
            if (!addresses.empty()) return inetAddress(host, name, addresses.front().bytes);
            host.throwException("Ljava/net/UnknownHostException;", "DNS lookup returned no addresses");
            return Value();
        });
    registry.registerMethod("Ljava/net/InetAddress;->getAllByName(Ljava/lang/String;)[Ljava/net/InetAddress;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto name = sval(arg(args, 0));
            if (name.empty() || (arg(args, 0).type == ValueType::INT && arg(args, 0).asInt() == 0)) name = "localhost";
            std::vector<ResolvedAddress> addresses;
            host.runBlockingIo([&] { addresses = resolveAddresses(name); });
            if (addresses.empty()) {
                host.throwException("Ljava/net/UnknownHostException;", "DNS lookup returned no addresses");
                return Value();
            }
            auto* array = host.newArray(ValueType::OBJECT, addresses.size());
            array->class_name = "[Ljava/net/InetAddress;";
            for (size_t i = 0; i < addresses.size(); ++i) array->set(i, inetAddress(host, name, addresses[i].bytes));
            return Value::makeArray(array);
        });
    for (const std::string descriptor : {"([B)Ljava/net/InetAddress;", "(Ljava/lang/String;[B)Ljava/net/InetAddress;"}) {
        registry.registerMethod("Ljava/net/InetAddress;->getByAddress" + descriptor,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* array = dynamic_cast<const JavaArray*>(object(args.back()));
                if (array && (array->length() == 4 || array->length() == 16)) {
                    std::string bytes;
                    for (size_t i = 0; i < array->length(); ++i) bytes.push_back(static_cast<char>(array->get(i).asInt()));
                    return inetAddress(host, args.size() == 2 ? sval(args.front()) : "", bytes);
                }
                host.throwException("Ljava/net/UnknownHostException;", "Invalid IP address byte array");
                return Value();
            });
    }
    for (const char* method : {"isLoopbackAddress", "isAnyLocalAddress"}) {
        registry.registerMethod("Ljava/net/InetAddress;", method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto bytes = object(args.front())->getField("address").asString();
                if (name == "isLoopbackAddress") {
                    return Value::makeBool((bytes.size() == 4 && bytes[0] == 127) ||
                        (bytes.size() == 16 && bytes.back() == 1 && bytes.find_first_not_of('\0') == 15));
                }
                return Value::makeBool(!bytes.empty() && bytes.find_first_not_of('\0') == std::string::npos);
            });
    }
    for (const char* method : {"getHostAddress", "getHostName"}) {
        registry.registerMethod("Ljava/net/InetAddress;", method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto* address = static_cast<JavaObject*>(arg(args, 0).asObject());
                return address->getField(name == "getHostAddress" ? "hostAddress" : "hostName");
            });
    }
    registry.registerMethod("Ljava/net/InetAddress;->getAddress()[B",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* address = static_cast<JavaObject*>(arg(args, 0).asObject());
            return makeByteArray(host, sval(address->getField("address")));
        });
}

void registerDohBuiltins(BuiltinRegistry& registry) {
    const std::string builder = std::string(kDohBuilder) + "->";
    registry.registerMethod(builder + "<init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod(builder + "client(Lokhttp3/OkHttpClient;)" + kDohBuilder,
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(arg(args, 0))->setField("client", arg(args, 1));
            return arg(args, 0);
        });
    registry.registerMethod(builder + "url(Lokhttp3/HttpUrl;)" + kDohBuilder,
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* url = object(arg(args, 1));
            if (url) static_cast<JavaDoh*>(object(arg(args, 0)))->options.endpoint = sval(url->getField("url"));
            return arg(args, 0);
        });
    registry.registerMethod(builder + "systemDns(Lokhttp3/Dns;)" + kDohBuilder,
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            static_cast<JavaDoh*>(object(arg(args, 0)))->options.system_dns = arg(args, 1);
            return arg(args, 0);
        });
    for (const std::string method : {"includeIPv6", "post"}) {
        registry.registerMethod(builder + method + "(Z)" + kDohBuilder,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto& options = static_cast<JavaDoh*>(object(arg(args, 0)))->options;
                (name == "post" ? options.post : options.include_ipv6) = arg(args, 1).asBool();
                return arg(args, 0);
            });
    }
    for (const std::string descriptor : {"([Ljava/net/InetAddress;)", "(Ljava/util/List;)"}) {
        registry.registerMethod(builder + "bootstrapDnsHosts" + descriptor + kDohBuilder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* values = object(arg(args, 1));
                auto& options = static_cast<JavaDoh*>(object(arg(args, 0)))->options;
                if (const auto* list = dynamic_cast<const JavaList*>(values)) {
                    options.bootstrap = dnsResultAddresses(list);
                } else if (const auto* array = dynamic_cast<const JavaArray*>(values)) {
                    JavaList list;
                    list.items = array->elements;
                    options.bootstrap = dnsResultAddresses(&list);
                } else {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid DoH bootstrap addresses");
                    return Value();
                }
                return arg(args, 0);
            });
    }
    registry.registerMethod(builder + "build()" + kDohClass,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* builder = static_cast<const JavaDoh*>(object(arg(args, 0)));
            if (!object(builder->getField("client")) || !validDohEndpoint(builder->options.endpoint)) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "DoH requires a client and an HTTPS URL");
                return Value();
            }
            return Value::makeObject(host.heap().create<JavaDoh>(kDohClass, builder->options));
        });
}

std::string httpEndpointForLog(const std::string& url) {
    const auto scheme = url.find("://");
    const size_t authority_begin = scheme == std::string::npos ? 0 : scheme + 3;
    const auto authority_end = url.find_first_of("/?#", authority_begin);
    const auto end = authority_end == std::string::npos ? url.size() : authority_end;
    std::string authority = url.substr(authority_begin, end - authority_begin);
    const auto user_info = authority.rfind('@');
    if (user_info != std::string::npos) authority.erase(0, user_info + 1);

    const auto path_begin = url.find('/', authority_begin);
    const auto path_end = url.find_first_of("?#", path_begin);
    const std::string path = path_begin == std::string::npos
                                 ? std::string("/")
                                 : url.substr(path_begin, (path_end == std::string::npos
                                                               ? url.size()
                                                               : path_end) - path_begin);
    return authority + " path_sha256=" + crypto::sha256Hex(path);
}

std::string httpQueryNamesForLog(const std::string& url) {
    const auto query_begin = url.find('?');
    if (query_begin == std::string::npos) return "-";
    const auto query_end = url.find('#', query_begin + 1);
    const auto query = url.substr(query_begin + 1,
        (query_end == std::string::npos ? url.size() : query_end) - query_begin - 1);
    std::string names;
    size_t begin = 0;
    while (begin <= query.size()) {
        const auto end = query.find('&', begin);
        const auto pair_end = end == std::string::npos ? query.size() : end;
        const auto equals = query.find('=', begin);
        const auto name_end = equals == std::string::npos || equals > pair_end ? pair_end : equals;
        if (name_end > begin) {
            std::string name = query.substr(begin, name_end - begin);
            for (auto& c : name) {
                const auto byte = static_cast<unsigned char>(c);
                if (!std::isalnum(byte) && c != '_' && c != '-' && c != '.') c = '?';
            }
            if (!names.empty()) names.push_back(',');
            names += name;
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return names.empty() ? "-" : names;
}

std::string httpHeaderNamesForLog(const HttpRequest& request) {
    std::string names;
    for (const auto& header : request.headers()) {
        if (!names.empty()) names.push_back(',');
        for (const auto c : header.first) {
            const auto byte = static_cast<unsigned char>(c);
            names.push_back(std::isalnum(byte) || c == '-' || c == '_' ? c : '?');
        }
    }
    return names.empty() ? "-" : names;
}

// Diagnostic-only: identify request header differences without ever logging credential values.
std::string httpHeaderFingerprintsForLog(const HttpRequest& request) {
    std::vector<std::string> fields;
    fields.reserve(request.headers().size());
    for (const auto& header : request.headers()) {
        const auto name = str::toLower(header.first);
        fields.push_back(name + "[" + std::to_string(header.second.size()) + "]=sha256:" +
                         crypto::sha256Hex(header.second));
    }
    std::sort(fields.begin(), fields.end());
    std::string result;
    for (const auto& field : fields) {
        if (!result.empty()) result += ",";
        result += field;
    }
    return result.empty() ? "-" : result;
}

std::string jsonShapeForLog(const std::string& text) {
    JsonValue value;
    if (!JsonParser::parse(text, value) || !value.isObject()) return "non_object";

    std::string shape;
    for (const auto& key : value.keys()) {
        if (!shape.empty()) shape.push_back(',');
        shape += key;
        shape.push_back(':');
        const auto& member = value.get(key);
        if (member.isObject()) shape += "object";
        else if (member.isArray()) shape += "array";
        else if (member.isString()) shape += "string";
        else if (member.isNumber()) shape += "number";
        else if (member.isBool()) shape += "bool";
        else shape += "null";
        if (shape.size() >= 240) {
            shape.resize(240);
            break;
        }
    }
    const auto loggable_key = [](const std::string& key) {
        return !key.empty() && key.size() <= 40 && std::all_of(key.begin(), key.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_';
        });
    };
    if (value.get("data").isArray()) shape += ",data[" + std::to_string(value.get("data").size()) + "]";
    for (const auto& member : value.get("data").members()) {
        if (!member.second.isArray() || !loggable_key(member.first)) continue;
        shape += ",data." + member.first + "[" + std::to_string(member.second.size()) + "]";
        for (const auto& field : member.second.at(0).members()) {
            if (loggable_key(field.first)) shape += "." + field.first;
            if (shape.size() >= 480) break;
        }
        if (shape.size() >= 480) {
            shape.resize(480);
            break;
        }
    }
    return shape;
}

std::string jsonStatusForLog(const std::string& text) {
    JsonValue value;
    if (!JsonParser::parse(text, value) || !value.isObject()) return "unavailable";

    std::string summary;
    const auto& status = value.get("status");
    if (status.isBool()) summary = status.asBool() ? "status=true" : "status=false";
    const auto& success = value.get("success");
    if (success.isBool()) {
        if (!summary.empty()) summary.push_back(',');
        summary += success.asBool() ? "success=true" : "success=false";
    }
    const auto& code = value.get("code");
    if (code.isNumber()) {
        if (!summary.empty()) summary.push_back(',');
        summary += "code=" + std::to_string(code.asInt());
    }
    const auto& errno_value = value.get("errno");
    if (errno_value.isIntegral()) {
        if (!summary.empty()) summary.push_back(',');
        summary += "errno=" + std::to_string(errno_value.asInt());
    }
    const auto& message = value.get("msg");
    if (message.isString()) {
        if (!summary.empty()) summary.push_back(',');
        std::string text_value = message.asString();
        summary += "msg_bytes=" + std::to_string(text_value.size());
        summary += ",msg_sha256=" + crypto::sha256Hex(text_value);
        if (status.isBool() && !status.asBool() && text_value.size() <= 96) {
            std::string lower = text_value;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            const bool sensitive = text_value.find("://") != std::string::npos ||
                lower.find("token") != std::string::npos ||
                lower.find("cookie") != std::string::npos ||
                lower.find("password") != std::string::npos ||
                lower.find("secret") != std::string::npos ||
                lower.find("sign") != std::string::npos ||
                text_value.find("令牌") != std::string::npos ||
                text_value.find("密码") != std::string::npos ||
                text_value.find("签名") != std::string::npos;
            if (!sensitive) {
                for (auto& c : text_value) {
                    if (c == '\r' || c == '\n' || c == '\t' || c == '"' || c == '\\') c = ' ';
                }
                summary += ",msg=" + text_value;
            } else {
                summary += ",msg=<redacted>";
            }
        }
    }
    const auto& type = value.get("msgType");
    if (type.isNumber()) {
        if (!summary.empty()) summary.push_back(',');
        summary += "msgType=" + std::to_string(type.asInt());
    }
    return summary.empty() ? "unavailable" : summary;
}

JavaObject* object(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

std::string byteString(const Value& value) {
    const auto* array = dynamic_cast<const JavaArray*>(object(value));
    if (!array || array->element_type != ValueType::BYTE) return sval(value);
    std::string bytes;
    bytes.reserve(array->length());
    for (size_t i = 0; i < array->length(); ++i) bytes.push_back(static_cast<char>(array->get(i).asInt()));
    return bytes;
}

bool copyByteSlice(InterpreterHost& host, const std::vector<Value>& args, std::string& out) {
    const auto* array = dynamic_cast<const JavaArray*>(object(arg(args, 1)));
    const auto offset = arg(args, 2).asInt();
    const auto length = arg(args, 3).asInt();
    if (!array || array->element_type != ValueType::BYTE || offset < 0 || length < 0 ||
        static_cast<size_t>(offset) > array->length() ||
        static_cast<size_t>(length) > array->length() - offset) {
        host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid byte array slice");
        return false;
    }
    out.resize(length);
    for (size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(array->get(offset + i).asInt());
    return true;
}

bool secureRandomBytes(std::string& bytes) {
    if (bytes.empty()) return true;
#ifdef _WIN32
    return BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(bytes.data()),
                           static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#else
    std::ifstream source("/dev/urandom", std::ios::binary);
    return static_cast<bool>(source.read(bytes.data(), bytes.size()));
#endif
}

Value makeByteArray(InterpreterHost& host, const std::string& bytes) {
    auto* array = host.newArray(ValueType::BYTE, bytes.size());
    if (!array) {
        host.throwException("Ljava/lang/OutOfMemoryError;", "Byte array allocation failed");
        return Value();
    }
    array->class_name = "[B";
    for (size_t i = 0; i < bytes.size(); ++i) {
        array->set(i, Value::makeInt(static_cast<int8_t>(bytes[i])));
    }
    return Value::makeArray(array);
}

// Text consumers never need a Java Value per response byte. Preserve the byte-array
// identity for binary consumers and keep embedded NUL / non-UTF-8 octets intact.
Value responseBodyBytes(InterpreterHost& host, JavaObject& body) {
    const Value cached = body.getField("bytes");
    if (cached.type == ValueType::ARRAY) return cached;
    const Value raw = body.getField("string");
    const Value bytes = makeByteArray(host, raw.stringValue());
    if (!host.callFailed()) body.setField("bytes", bytes);
    return bytes;
}

std::string responseCharset(const std::string& content_type) {
    for (auto pos = content_type.find(';'); pos != std::string::npos;) {
        const auto next = content_type.find(';', pos + 1);
        const auto parameter = content_type.substr(pos + 1, next - pos - 1);
        const auto eq = parameter.find('=');
        if (eq != std::string::npos && str::toLower(str::trim(parameter.substr(0, eq))) == "charset") {
            auto name = str::toLower(str::trim(parameter.substr(eq + 1)));
            if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.back() == name.front())
                name = name.substr(1, name.size() - 2);
            return name;
        }
        pos = next;
    }
    return {};
}

std::string encodeFormField(const std::string& value, bool already_encoded, const std::string& charset = {}) {
    constexpr char hex[] = "0123456789ABCDEF";
    constexpr char reserved[] = " \"':;<=>@[]^\x60{}|/\\?#&!$(),~";
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c >= 0x80 && !charset.empty() && charset != "UTF-8") {
            // Escape every byte of each encoded character, including ASCII-range GBK trail bytes.
            size_t end = i + 1;
            while (end < value.size() && static_cast<unsigned char>(value[end]) >= 0x80) ++end;
            auto bytes = encodeJavaText(value.substr(i, end - i), charset);
            if (bytes) {
                for (const unsigned char byte : *bytes) {
                    result.push_back('%');
                    result.push_back(hex[byte >> 4]);
                    result.push_back(hex[byte & 0xf]);
                }
                i = end - 1;
                continue;
            }
        }
        if (already_encoded && (c == '\t' || c == '\n' || c == '\r' || c == '\f')) continue;
        if (c < 0x20 || c >= 0x7f || std::strchr(reserved, c) != nullptr ||
            (!already_encoded && (c == '%' || c == '+'))) {
            result.push_back('%');
            result.push_back(hex[c >> 4]);
            result.push_back(hex[c & 0xf]);
        } else {
            result.push_back(static_cast<char>(c));
        }
    }
    return result;
}

std::string okhttpRequestUrl(const std::string& value) {
    const std::string url = str::trim(value);
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return url;
    const size_t target = url.find_first_of("/?#", scheme + 3);
    if (target == std::string::npos) return url;
    const size_t end = url.find('#', target);
    std::string result = url.substr(0, target);
    constexpr char hex[] = "0123456789ABCDEF";
    for (const unsigned char c : url.substr(target, end - target)) {
        if (c == '\t' || c == '\n' || c == '\r' || c == '\f') continue;
        if (c <= 0x20 || c >= 0x7f) {
            result.push_back('%');
            result.push_back(hex[c >> 4]);
            result.push_back(hex[c & 0xf]);
        } else {
            result.push_back(static_cast<char>(c));
        }
    }
    if (end != std::string::npos) result.append(url, end, std::string::npos);
    return result;
}

Value idnToAscii(InterpreterHost& host, const std::vector<Value>& args,
                 const std::string&, const std::string&) {
    const auto& input = arg(args, 0);
    if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
        host.throwException("Ljava/lang/NullPointerException;", "IDN input");
        return {};
    }
    const auto invalid = [&]() -> Value {
        host.throwException("Ljava/lang/IllegalArgumentException;", "invalid internationalized domain name");
        return {};
    };
    const int flags = arg(args, 1).asInt();
    auto name = str::utf8ToUtf16(sval(input));
    for (auto& character : name) {
        if (character == u'\u3002' || character == u'\uff0e' || character == u'\uff61') character = u'.';
    }
    if (name.empty() || name == u".") return Value::makeString(str::utf16ToUtf8(name));
    std::string result;
    for (size_t begin = 0; begin < name.size();) {
        const auto dot = name.find(u'.', begin);
        const auto end = dot == name.npos ? name.size() : dot;
        const auto label = name.substr(begin, end - begin);
        if (label.empty()) return invalid();
        const bool ascii = std::all_of(label.begin(), label.end(), [](char16_t ch) { return ch <= 0x7f; });
        if (ascii) {
            if (label.size() > 63) return invalid();
            if ((flags & 2) != 0 && (label.front() == u'-' || label.back() == u'-' ||
                !std::all_of(label.begin(), label.end(), [](char16_t ch) {
                    return (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z') ||
                           (ch >= u'0' && ch <= u'9') || ch == u'-';
                }))) return invalid();
            result.append(label.begin(), label.end());
        } else {
#ifdef _WIN32
            if (label.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) return invalid();
            const std::wstring wide(label.begin(), label.end());
            wchar_t converted[63];
            const DWORD options = ((flags & 1) != 0 ? IDN_ALLOW_UNASSIGNED : 0) |
                                  ((flags & 2) != 0 ? IDN_USE_STD3_ASCII_RULES : 0);
            const int size = IdnToAscii(options, wide.data(), static_cast<int>(wide.size()), converted, 63);
            if (size <= 0) return invalid();
            result.append(converted, converted + size);
#else
            return invalid();
#endif
        }
        if (dot == name.npos) break;
        result.push_back('.');
        begin = dot + 1;
    }
    return Value::makeString(std::move(result));
}

constexpr char kHttpUrlClass[] = "Lokhttp3/HttpUrl;";

class JavaHttpUrl final : public JavaObject {
public:
    explicit JavaHttpUrl(const std::string& url) : JavaObject(kHttpUrlClass) {
        setField("url", Value::makeString(url));
        const auto separator = url.find("://");
        if (separator == std::string::npos) return;
        setField("scheme", Value::makeString(str::toLower(url.substr(0, separator))));
        const auto start = separator + 3;
        auto authority = url.substr(start, url.find_first_of("/?#", start) - start);
        const auto userinfo = authority.rfind('@');
        if (userinfo != std::string::npos) authority.erase(0, userinfo + 1);
        size_t port_separator = std::string::npos;
        if (!authority.empty() && authority.front() == '[') {
            const auto bracket = authority.find(']');
            if (bracket != std::string::npos && bracket + 1 < authority.size() && authority[bracket + 1] == ':') {
                port_separator = bracket + 1;
            }
        } else {
            port_separator = authority.find(':');
        }
        int port = sval(getField("scheme")) == "https" ? 443 : 80;
        if (port_separator != std::string::npos) {
            const char* begin = authority.data() + port_separator + 1;
            const char* end = authority.data() + authority.size();
            int explicit_port = 0;
            const auto parsed = std::from_chars(begin, end, explicit_port);
            if (parsed.ec == std::errc() && parsed.ptr == end && explicit_port > 0 && explicit_port <= 65535) {
                port = explicit_port;
            }
            authority.resize(port_separator);
        }
        if (!authority.empty() && authority.front() == '[') {
            const auto bracket = authority.find(']');
            authority = bracket == std::string::npos ? std::string() : authority.substr(1, bracket - 1);
        }
        setField("port", Value::makeInt(port));
        setField("host", Value::makeString(str::toLower(authority)));
    }

    std::string toString() const override { return sval(getField("url")); }
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return true;
    }
};

Value makeHttpUrl(InterpreterHost& host, const std::string& url) {
    return Value::makeObject(host.heap().create<JavaHttpUrl>(url));
}

// Split before decoding: escaped delimiters are data, and '+' is special only in the query.
struct HttpUrlParts {
    std::string base, path, fragment;
    std::vector<std::string> fields;

    explicit HttpUrlParts(std::string url) {
        const auto hash = url.find('#');
        if (hash != url.npos) {
            fragment = url.substr(hash);
            url.resize(hash);
        }
        const auto question = url.find('?');
        if (question != url.npos) {
            fields = str::split(url.substr(question + 1), "&");
            url.resize(question);
        }
        const auto scheme = url.find("://");
        const auto slash = scheme == url.npos ? url.npos : url.find('/', scheme + 3);
        base = url.substr(0, slash);
        path = slash == url.npos ? "/" : url.substr(slash);
    }
    std::string render() const {
        return base + path + (fields.empty() ? "" : "?" + str::join(fields, "&")) + fragment;
    }
    static std::string key(const std::string& field) {
        return str::urlDecode(field.substr(0, field.find('=')));
    }
    static Value value(const std::string& field) {
        const auto pos = field.find('=');
        return pos == field.npos ? Value::makeObject(nullptr) : Value::makeString(str::urlDecode(field.substr(pos + 1)));
    }
};

void registerHttpUrlParts(BuiltinRegistry& registry) {
    const std::string url = kHttpUrlClass, builder = "Lokhttp3/HttpUrl$Builder;", string = "Ljava/lang/String;";
    const auto missing = [](const Value& v) { return v.isNull() || (v.type == ValueType::INT && !v.asInt()); };
    const auto readOnly = [](InterpreterHost& host, JavaList* list) {
        return host.callMethod("Ljava/util/Collections;", "unmodifiableList", "(Ljava/util/List;)Ljava/util/List;",
                               {Value::makeObject(list)});
    };
    for (const std::string method : {"queryParameter", "queryParameterValues"}) {
        const bool single = method == "queryParameter";
        registry.registerMethod(url + "->" + method + "(" + string + ")" + (single ? string : "Ljava/util/List;"),
            [single, missing, readOnly](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (missing(args[1])) {
                    host.throwException("Ljava/lang/NullPointerException;", "Null query parameter name");
                    return Value();
                }
                const auto name = sval(args[1]);
                const HttpUrlParts parts(sval(object(args[0])->getField("url")));
                auto* list = single ? nullptr : host.newList();
                for (const auto& field : parts.fields) {
                    if (HttpUrlParts::key(field) != name) continue;
                    if (single) return HttpUrlParts::value(field);
                    list->add(HttpUrlParts::value(field));
                }
                return single ? Value::makeObject(nullptr) : readOnly(host, list);
            });
    }
    for (const std::string method : {"pathSegments", "encodedPathSegments"}) {
        registry.registerMethod(url + "->" + method + "()Ljava/util/List;",
            [readOnly](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const HttpUrlParts parts(sval(object(args[0])->getField("url")));
                auto* list = host.newList();
                for (const auto& segment : str::split(parts.path.substr(1), "/")) {
                    list->add(Value::makeString(name == "pathSegments" ?
                        str::urlDecode(str::replaceAll(segment, "+", "%2B")) : segment));
                }
                return readOnly(host, list);
            });
    }
    for (const std::string method : {"encodedPath", "encodedQuery", "query", "encodedFragment", "fragment"}) {
        registry.registerMethod(url + "->" + method + "()" + string,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const HttpUrlParts parts(sval(object(args[0])->getField("url")));
                if (name == "encodedPath") return Value::makeString(parts.path);
                if (name == "encodedFragment" || name == "fragment") {
                    if (parts.fragment.empty()) return Value::makeObject(nullptr);
                    const auto text = parts.fragment.substr(1);
                    return Value::makeString(name == "fragment" ? str::urlDecode(str::replaceAll(text, "+", "%2B")) : text);
                }
                if (parts.fields.empty()) return Value::makeObject(nullptr);
                const auto query = str::join(parts.fields, "&");
                return Value::makeString(name == "query" ? str::urlDecode(query) : query);
            });
    }
    registry.registerMethod(url + "->newBuilder()" + builder,
        [builder](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* copy = host.newObject(builder);
            copy->setField("url", object(args[0])->getField("url"));
            return Value::makeObject(copy);
        });
    for (const std::string method : {"addPathSegment", "addEncodedPathSegment"}) {
        registry.registerMethod(builder + "->" + method + "(" + string + ")" + builder,
            [missing](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                if (missing(args[1])) {
                    host.throwException("Ljava/lang/NullPointerException;", "Null path segment");
                    return Value();
                }
                const bool encoded = name == "addEncodedPathSegment";
                const auto input = sval(args[1]);
                std::string segment;
                constexpr char hex[] = "0123456789ABCDEF";
                for (const unsigned char ch : input) {
                    if (encoded && (ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f')) continue;
                    if (ch < 32 || ch >= 127 || (!encoded && ch == '%') ||
                        std::string_view(" \"<>^`{}|/\\?#").find(ch) != std::string_view::npos) {
                        segment += '%';
                        segment += hex[ch >> 4];
                        segment += hex[ch & 15];
                    } else segment += static_cast<char>(ch);
                }
                const auto dot = str::toLower(segment);
                if (dot == "." || dot == "%2e") return args[0];
                auto* self = object(args[0]);
                HttpUrlParts parts(sval(self->getField("url")));
                if (dot == ".." || dot == ".%2e" || dot == "%2e." || dot == "%2e%2e") {
                    if (parts.path.size() > 1 && parts.path.back() == '/') parts.path.pop_back();
                    parts.path.resize(parts.path.rfind('/') + 1);
                } else {
                    if (parts.path.back() != '/') parts.path += '/';
                    parts.path += segment;
                }
                self->setField("url", Value::makeString(parts.render()));
                return args[0];
            });
    }
    for (const std::string method : {"addQueryParameter", "setQueryParameter", "removeAllQueryParameters"}) {
        const bool remove = method == "removeAllQueryParameters";
        registry.registerMethod(builder + "->" + method + "(" + string + (remove ? "" : string) + ")" + builder,
            [missing, remove](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                if (missing(args[1])) {
                    host.throwException("Ljava/lang/NullPointerException;", "Null query parameter name");
                    return Value();
                }
                auto* self = object(args[0]);
                HttpUrlParts parts(sval(self->getField("url")));
                const auto key = sval(args[1]);
                if (name != "addQueryParameter") {
                    auto& fields = parts.fields;
                    fields.erase(std::remove_if(fields.begin(), fields.end(), [&](const std::string& field) {
                        return HttpUrlParts::key(field) == key;
                    }), fields.end());
                }
                if (!remove) {
                    auto field = str::urlEncode(key);
                    if (!missing(args[2])) field += "=" + str::urlEncode(sval(args[2]));
                    parts.fields.push_back(std::move(field));
                }
                self->setField("url", Value::makeString(parts.render()));
                return args[0];
            });
    }
    registry.registerMethod(builder + "->build()" + url,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto value = object(args[0])->getField("url");
            if (value.type != ValueType::STRING || value.asString().find("://") == std::string::npos) {
                host.throwException("Ljava/lang/IllegalStateException;", "Missing URL scheme or host");
                return Value();
            }
            return makeHttpUrl(host, value.asString());
        });
}

HttpResponse performOkHttpRequest(HttpClient& client, const HttpRequest& request) {
    const auto& url = request.url();
    // SpiderApi exposes this logical port. MisaTV rewrites the playback URL to its real listener.
    const int proxy_port = HttpClient::localProxyPort();
    const std::string proxy_host = HttpClient::localProxyHost();
    const auto health_check = [&](int port) {
        if (port <= 0) return false;
        const std::string suffix = ":" + std::to_string(port) + "/proxy?do=ck";
        return url == "http://" + proxy_host + suffix || url == "http://localhost" + suffix;
    };
    const auto probe = [&] {
        if (request.method() != HttpMethod::GET || proxy_port <= 0 || proxy_host.empty() ||
            !str::endsWith(url, "/proxy?do=ck")) return false;
        if (health_check(proxy_port)) return true;
        const auto ports = HttpClient::localProxyProbePorts();
        return std::any_of(ports.begin(), ports.end(), health_check);
    };
    if (probe()) {
        TVBOX_LOGD(kTag, "Answered Spider proxy health check");
        HttpResponse response;
        response.setStatusCode(200);
        response.addHeader("Content-Type", "text/plain");
        response.setBody("ok");
        return response;
    }
    return client.perform(request);
}

HttpResponse performOkHttpRequest(const HttpRequest& request) {
    HttpClient http;
    return performOkHttpRequest(http, request);
}

namespace {

// CDN 边缘节点在 403 后下发一个自解挑战页，浏览器靠页面内联 JS 算 nonce。
// 解释器逐条执行同样的循环要几十秒，而且字节码执行是全局单锁，Java 线程拿不到并行度。
// 这里用原生求解器一次算完，再把结果作为 cookie 交回给重放请求。
//
// 关键点：挑战是按「请求特征」签发的。JAR 的首包常常只有 UA/Referer，
// 服务端给的挑战与浏览器那份不同，提交时头一改就永远 302 空转。
// 所以这里用独立的干净会话、按浏览器形态（Accept / Accept-Language / Referer）
// 重新拿一次挑战，再提交、再重放原请求，行为与其它壳的 OkHttp 一致。
std::string solvePowCookie(InterpreterHost& host, const HttpRequest& request,
                           const HttpResponse& response, HttpResponse& replayed) {
    (void)host;
    (void)request;
    replayed = HttpResponse();
    if (!http::looksLikePowChallenge(response)) return std::string();
    http::PowChallenge challenge;
    if (!http::parsePowChallenge(response.body(), challenge)) {
        TVBOX_LOGD(kTag, "PoW challenge page could not be parsed");
        return std::string();
    }
    unsigned long long nonce = 0;
    const auto started = std::chrono::steady_clock::now();
    if (!http::solvePowChallenge(challenge, 0, nonce)) {
        TVBOX_LOGD(kTag, "PoW challenge ended without a solution");
        return std::string();
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    TVBOX_LOGD(kTag, "Solved PoW challenge diff=%s in %lld ms", challenge.diff.c_str(),
               static_cast<long long>(elapsed.count()));
    return challenge.cookie_name + "=" + http::buildPowCookieValue(challenge, nonce);
}

// 把 "a=b; c=d" 形式的 cookie 串写进 HttpClient 的会话池。
// 不能改请求头：旧版 applyDefaults 只要请求带了 Cookie 就整段跳过会话池，
// 于是 CDN 挑战通过后 302 链上 capture 到的 __cdn_verified 等新 cookie 永远发不出去，
// 重定向会一路空转到 20 跳上限，最终拿到的是没有登录态的空壳页面。
void mergeCookieIntoClient(const std::string& cookie, HttpClient& client) {
    std::size_t pos = 0;
    while (pos < cookie.size()) {
        std::size_t end = cookie.find(';', pos);
        if (end == std::string::npos) end = cookie.size();
        std::string pair = cookie.substr(pos, end - pos);
        const std::size_t first = pair.find_first_not_of(" \t");
        const std::size_t last = pair.find_last_not_of(" \t");
        if (first != std::string::npos) {
            pair = pair.substr(first, last - first + 1);
            const std::size_t equals = pair.find('=');
            if (equals != std::string::npos && equals > 0) {
                client.setCookie(pair.substr(0, equals), pair.substr(equals + 1));
            }
        }
        pos = end + 1;
    }
}

bool useOriginalHttpResponse() {
    const char* value = std::getenv("TVBOX_HTTP_ORIGINAL_RESPONSE");
    return value && std::string_view(value) == "1";
}

// 站点级 RSW 校验：挑战页（含 window.powChallengeId）或业务 JSON（code=419 + worker/overlay/core）
// 只是「要求验证」，N/x/t 要从站内 /res/pow 取。Y = x^(2^t) mod N 在原生侧一次算完，
// 再把 browser_verified 等会话 cookie 交回给重放请求；否则解释器要跑几十万次大数平方。
// 不适用或解不出时返回空串，调用方保留首次响应。
std::string solveRswSiteCookie(InterpreterHost& host, const HttpRequest& request,
                               const HttpResponse& challenge_response, HttpResponse& replayed) {
    replayed = HttpResponse();
    if (!http::looksLikeRswChallenge(challenge_response)) return std::string();
    const std::string origin = http::originOf(request.fullUrl());
    if (origin.empty()) return std::string();
    const std::string agent = request.userAgent();

    HttpClient client;
    if (!agent.empty()) client.setUserAgent(agent);
    if (request.timeoutMs() > 0) client.setTimeoutMs(request.timeoutMs());
    client.setVerifySsl(request.verifySsl());

    // JAR 常常把 Cookie 写进请求头而不用 setCookie，单看 request.cookie() 会漏掉
    // 已登录态（app_auth 之类），验证就白做。
    std::string request_cookie = request.cookie();
    for (const auto& item : request.headers()) {
        if (str::toLower(item.first) == "cookie") {
            request_cookie = http::mergeCookieStrings(request_cookie, item.second);
        }
    }
    std::string cookie = http::mergeCookieStrings(request_cookie, http::responseCookies(challenge_response));
    {
        // 只记录 cookie 名，便于确认登录凭据（app_auth 之类）是否真的带进来了。
        std::string names;
        std::size_t pos = 0;
        while (pos < cookie.size()) {
            std::size_t end = cookie.find(';', pos);
            if (end == std::string::npos) end = cookie.size();
            const std::string item = cookie.substr(pos, end - pos);
            const std::size_t equals = item.find('=');
            if (equals != std::string::npos) names += item.substr(0, equals) + ",";
            pos = end + 1;
        }
        TVBOX_LOGD(kTag, "RSW cookie names=%s", names.c_str());
    }

    const auto send = [&](const std::string& url, HttpMethod method, const std::string& body,
                          const std::string& content_type, const std::string& extra_name,
                          const std::string& extra_value) {
        HttpRequest out(url);
        out.setMethod(method);
        // 把业务请求的头（除 Cookie 相关）原样带进验证链：站点疑似按请求特征
        // （UA / Referer / Accept 组合）绑定验证状态，头不一致时即使 cookie 正确
        // 也会被判未验证，于是每个请求都重来一遍。
        for (const auto& item : request.headers()) {
            const auto key = str::toLower(item.first);
            if (key == "cookie" || key == "content-length" || key == "host" || key == "connection") continue;
            out.addHeader(item.first, item.second);
        }
        if (!agent.empty()) out.setUserAgent(agent);
        if (request.timeoutMs() > 0) out.setTimeoutMs(request.timeoutMs());
        out.setVerifySsl(request.verifySsl());
        out.setFollowRedirects(true);
        out.setFollowSslRedirects(true);
        out.setDnsOverrides(request.dnsOverrides());
        // 这条链路自己维护 cookie：让 WinHTTP 的会话级 cookie 库也参与，
        // 它会把上一次（可能已经失效的）验证值一起发出去。
        out.disableTransportCookies();
        if (!cookie.empty()) out.setCookie(cookie);
        if (!content_type.empty()) out.setBody(body, content_type);
        else if (!body.empty()) out.setBody(body);
        if (!extra_name.empty()) out.addHeader(extra_name, extra_value);
        HttpResponse result;
        host.runBlockingIo([&] { result = client.perform(out); }, true);
        if (!result.hasError()) {
            const std::string extra = http::responseCookies(result);
            if (!extra.empty()) cookie = http::mergeCookieStrings(cookie, extra);
        }
        return result;
    };

    std::string page_body;
    if (http::looksLikeRswChallengePage(challenge_response.body())) {
        page_body = challenge_response.body();
    } else {        // 业务 419 JSON 不带挑战 id：先访问站内页面拿 powChallengeId 与 browser_pow。
        const auto page = send(origin + "/", HttpMethod::GET, {}, {}, {}, {});
        if (page.hasError() || page.statusCode() != 200) {
            TVBOX_LOGD(kTag, "RSW challenge page status=%ld", page.statusCode());
            return std::string();
        }
        page_body = page.body();
    }
    const std::string challenge_id = http::extractRswChallengeId(page_body);
    if (challenge_id.empty()) {
        TVBOX_LOGD(kTag, "RSW challenge id missing");
        return std::string();
    }

    const auto issued = send(origin + "/res/pow", HttpMethod::GET, {}, {}, "X-Pow-Id", challenge_id);
    if (issued.hasError() || issued.statusCode() != 200) {
        TVBOX_LOGD(kTag, "RSW challenge request status=%ld", issued.statusCode());
        return std::string();
    }
    const auto challenge_issued_at = std::chrono::steady_clock::now();
    http::RswChallenge rsw;
    if (!http::parseRswChallenge(issued.body(), rsw)) return std::string();
    if (rsw.challenge_id.empty()) rsw.challenge_id = challenge_id;

    std::string y_hex;
    if (!http::solveRswChallenge(rsw, y_hex)) return std::string();
    // 站点前端会把计算时长补足到 1 秒再提交（powSolve.js: `if (elapsed < 1) 等待`），
    // 服务端按「挑战下发 → 提交」的间隔判定真实性：原生算太快反而被回 success=false。
    const auto minimum_interval = std::chrono::milliseconds(1100);
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - challenge_issued_at);
    if (spent < minimum_interval) {
        std::this_thread::sleep_for(minimum_interval - spent);
    }
    const std::string form = rsw.challenge_id.empty() ? ("y=" + y_hex) : ("y=" + y_hex + "&id=" + rsw.challenge_id);
    const auto submitted = send(origin + "/res/pow", HttpMethod::POST, form,
                               "application/x-www-form-urlencoded", {}, {});
    if (submitted.hasError() || submitted.statusCode() != 200) {
        TVBOX_LOGD(kTag, "RSW submit status=%ld", submitted.statusCode());
        return std::string();
    }
    const std::string& answer = submitted.body();
    if (answer.find("\"success\":true") == std::string::npos &&
        answer.find("\"success\": true") == std::string::npos) {
        TVBOX_LOGW(kTag, "RSW challenge rejected: %s", answer.substr(0, 120).c_str());
        return std::string();
    }
    // 验证通过后站点再走一次入口页才下发登录会话（PHPSESSID 之类）。
    // 原请求本身就是入口页时，这次访问与重放合并；其它路径才单独走。
    const std::string full = request.fullUrl();
    std::string path = full.size() > origin.size() ? full.substr(origin.size()) : std::string();
    if (path.empty()) path = "/";
    if (path != "/") {
        send(origin + "/user/login", HttpMethod::GET, {}, {}, {}, {});
        const auto self_check = send(origin + "/", HttpMethod::GET, {}, {}, {}, {});
        TVBOX_LOGD(kTag, "RSW self-check status=%ld bytes=%zu cookie_bytes=%zu",
                   self_check.statusCode(), self_check.body().size(), cookie.size());
    }
    {
        // 用同一条验证链重放原请求，交付给 JAR 的就是验证后的结果。
        const std::string body_text = request.body();
        replayed = send(origin + path, request.method(), body_text, request.contentType(), {}, {});
        TVBOX_LOGD(kTag, "RSW replay method=%d status=%ld bytes=%zu",
                   static_cast<int>(request.method()), replayed.statusCode(), replayed.body().size());
    }
    TVBOX_LOGD(kTag, "RSW validation complete endpoint_sha256=%.12s",
               crypto::sha256Hex(origin).c_str());
    return cookie;
}

}  // namespace

HttpResponse performWithDns(InterpreterHost& host, const HttpRequest& request, const Value& resolver) {
    // 解出的挑战 cookie 只留在当次 HttpClient 会话里，而 Java 侧每个请求都新建客户端。
    // 不在这里记住并按 host 注入，下一个请求（搜索、详情）会重新撞 403。
    // Audit mode observes the first response with the configured DNS and redirect policy.
    const bool original_only = useOriginalHttpResponse();
    // 请求自己带的 Cookie 串：判定「这次请求有没有登录凭据」，也用来给验证缓存做指纹。
    const std::string request_credentials = [&] {
        std::string cookie = request.cookie();
        for (const auto& item : request.headers()) {
            if (str::toLower(item.first) == "cookie") {
                cookie = http::mergeCookieStrings(cookie, item.second);
            }
        }
        return cookie;
    }();
    // 验证结果与请求当时的凭据绑定：站点把 browser_verified 签给「验证时那套 cookie」，
    // 复用别人（例如 JAR 先无登录态验证出来的）结果会一直被当成未验证。
    // 所以缓存键带上请求 cookie 的指纹，凭据变了就重新验证。
    const std::string pow_host = http::powCookieHost(request.fullUrl());
        const auto apply_cached_pow = [&](HttpClient& client, HttpRequest& out) {
        if (pow_host.empty()) return;
        const std::string cached = http::loadCachedPowCookie(pow_host);
        if (cached.empty()) {
            TVBOX_LOGD(kTag, "PoW cookie miss for host %s", pow_host.c_str());
            return;
        }
        // 直接接管 Cookie 头：验证时的 cookie 已经包含当时的完整登录凭据，
        // 请求头里的同名旧值（例如已作废的 browser_pow）会排在后面被服务端优先采用，
        // 于是每个请求都重新撞一次挑战。
        const std::string existing = out.cookie();
        if (!existing.empty() && existing.find(cached) != std::string::npos) {
            TVBOX_LOGD(kTag, "PoW cookie already applied for host %s", pow_host.c_str());
            return;
        }
        TVBOX_LOGD(kTag, "PoW cookie injected for host %s", pow_host.c_str());
        // 只有 RSW 站点（browser_verified）需要接管 Cookie 头：它那边验证值与请求头里的
        // 旧 browser_pow 同名，排在后面会被服务端优先采用。CDN 403 站点（__cdn_pow /
        // __cdn_verified）必须保持原样——它依赖会话池和 JAR 自带的 Cookie 一起发。
        if (cached.find("browser_verified") != std::string::npos) {
            out.removeHeader("Cookie");
            out.setCookie(cached);
        }
        mergeCookieIntoClient(cached, client);
    };
    const auto remember_pow = [&](const std::string& cookie) {
        if (cookie.empty() || pow_host.empty()) return;
        TVBOX_LOGD(kTag, "PoW cookie stored for host %s", pow_host.c_str());
        http::storeCachedPowCookie(pow_host, cookie);
    };
    // 同一 host 的并发请求会同时撞上同一个挑战（多源并发搜索时尤其明显）。
    // 先到的线程求解，后到的线程拿已解出的 cookie 直接重放，不重复扫哈希。
    const auto solve_once = [&](const HttpRequest& effective, const HttpResponse& response, std::string& cookie,
                                HttpResponse& replaced) {
        cookie.clear();
        replaced = HttpResponse();
        // 站点级 RSW 校验（200 自解页面 / 业务 419 JSON）与 CDN 403 挑战是两套协议，先处理这一种。
        if (http::looksLikeRswChallenge(response)) {
            // 站点把验证签发给「验证时那套登录凭据」：请求里没有任何 cookie 时，
            // 验证完也只会拿到「未登录」门页。这类请求（镜像测速探测）直接放过，
            // 否则每次初始化要为每个镜像白算一次 20 万次模平方。
            if (request_credentials.empty()) {
                TVBOX_LOGD(kTag, "RSW skipped: request carries no credentials");
                return;
            }
            std::lock_guard<std::mutex> guard(http::powSolveMutex(pow_host));
            // 验证链自带一个干净的 client：站点把 browser_verified 签给「验证时那条连接/那套头」，
            // 外层 client 上残留的会话 cookie 会让重放又被判未验证，所以重放也在这条链里完成。
            cookie = solveRswSiteCookie(host, effective, response, replaced);
            if (!cookie.empty()) remember_pow(cookie);
            return;
        }
        // 不是挑战页的 403 说明另有拦截（站点 WAF 规则等），记录路径便于定位问题域。
        if (response.hasError() || response.statusCode() != 403) return;
        if (!http::looksLikePowChallenge(response)) {
            const auto& blocked = response.effectiveUrl();
            const auto endpoint = blocked.substr(0, blocked.find_first_of("?#"));
            TVBOX_LOGW(kTag, "403 outside challenge: endpoint_sha256=%.12s body=%zu bytes",
                       crypto::sha256Hex(endpoint).c_str(), response.body().size());
            return;
        }
        if (request.method() != HttpMethod::GET && request.method() != HttpMethod::HEAD) return;
        if (pow_host.empty()) {
            cookie = solvePowCookie(host, effective, response, replaced);
            return;
        }
        std::lock_guard<std::mutex> guard(http::powSolveMutex(pow_host));
        const std::string shared = http::loadCachedPowCookie(pow_host);
        if (!shared.empty()) {
            TVBOX_LOGD(kTag, "PoW cookie reused for host %s", pow_host.c_str());
            cookie = shared;
            return;
        }
        cookie = solvePowCookie(host, effective, response, replaced);
        if (!cookie.empty()) remember_pow(cookie);
    };
    // 通过挑战后 CDN 还会下发会话 cookie（__cdn_verified 之类），
    // 只留挑战 cookie 的话后续请求仍被视为未验证。
    // 池里的比最终响应头更全：302 链上每一步 capture 的 Set-Cookie 都进了池，
    // 但只留最终响应的话，__cdn_verified 这类中间跳下发的 cookie 会随客户端销毁而丢。
    const auto absorb_session_cookies = [&](const HttpResponse& response, const HttpClient& client) {
        if (pow_host.empty()) return;
        std::string extra = client.cookieHeader();
        if (extra.empty()) extra = http::responseCookies(response);
        if (extra.empty()) return;
        TVBOX_LOGD(kTag, "PoW session cookies kept for host %s", pow_host.c_str());
        http::storeCachedPowCookie(pow_host, extra);
    };
    // 部分 maccms 站点的 ajax 搜索接口被 WAF 规则永久拦截（正文 "Blocked by WAF rule"），
    // 浏览器通过 PoW 验证后同样被拒，所以重放拿不到数据。站内 HTML 搜索结果页走的是普通页面
    // 通道（被 CDN 拦时是可解的 PoW 挑战页），这里改取该页面并合成 ajax/suggest 同构 JSON，
    // 让 JAR 的 searchContent 按原逻辑解析。站点不支持该页面或没有结果时保留原始响应。
    const auto search_fallback = [&](const HttpResponse& original, HttpClient& client) -> HttpResponse {
        if (!http::isWafBlockedResponse(original)) return original;
        std::string keyword;
        int page = 1;
        if (!http::extractSuggestQuery(request.fullUrl(), keyword, page)) return original;
        TVBOX_LOGD(kTag, "Ajax search blocked by WAF, trying HTML search pages for %s", keyword.c_str());
        const std::string agent = request.userAgent();
        for (const std::string& candidate : http::suggestFallbackUrls(request.fullUrl(), keyword, page)) {
            HttpRequest fallback(candidate);
            fallback.setMethod(HttpMethod::GET);
            // 完整浏览器头才能拿到可解的挑战页；只带 UA 时 CDN 只回一行短提示。
            fallback.addHeader("Accept",
                               "text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8");
            fallback.addHeader("Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8");
            fallback.addHeader("Upgrade-Insecure-Requests", "1");
            fallback.addHeader("Referer", request.fullUrl());
            if (!agent.empty()) fallback.setUserAgent(agent);
            fallback.setTimeoutMs(request.timeoutMs());
            fallback.setPhaseLimits(request.phaseLimits());
            fallback.setVerifySsl(request.verifySsl());
            fallback.setDnsOverrides(request.dnsOverrides());
            HttpResponse page_response;
            host.runBlockingIo([&] { page_response = performOkHttpRequest(client, fallback); });
            if (http::looksLikePowChallenge(page_response)) {
                HttpResponse solved;
                const std::string extra = solvePowCookie(host, fallback, page_response, solved);
                if (!extra.empty()) {
                    mergeCookieIntoClient(extra, client);
                    remember_pow(extra);
                    if (solved.statusCode() != 0) {
                        page_response = solved;
                    } else {
                        host.runBlockingIo([&] { page_response = performOkHttpRequest(client, fallback); });
                    }
                }
            }
            if (page_response.hasError() || page_response.statusCode() != 200) {
                TVBOX_LOGD(kTag, "Search fallback status=%ld %s", page_response.statusCode(), candidate.c_str());
                continue;
            }
            std::string json;
            if (!http::synthesizeSuggestJson(page_response.body(), json)) {
                TVBOX_LOGD(kTag, "Search fallback page had no items: %s", candidate.c_str());
                continue;
            }
            HttpResponse synthesized;
            synthesized.setStatusCode(200);
            synthesized.addHeader("Content-Type", "application/json; charset=utf-8");
            synthesized.setBody(json);
            synthesized.setEffectiveUrl(candidate);
            TVBOX_LOGD(kTag, "Search fallback served %zu bytes from %s", json.size(), candidate.c_str());
            return synthesized;
        }
        return original;
    };

    const auto* object_dns = object(resolver);
    const auto* catvod = dynamic_cast<const JavaOkDns*>(object_dns);
    const bool system = object_dns && object_dns->class_name == kDnsInterface &&
                        object_dns == object(host.systemDns());
    if (!object_dns || system || (catvod && catvod->fallback.endpoint.empty())) {
        auto input = request;
        if (catvod) input.setDnsOverrides(catvod->overrides);
        HttpClient client;
        if (!original_only) apply_cached_pow(client, input);
        HttpResponse response;
        host.runBlockingIo([&] { response = performOkHttpRequest(client, input); }, true);
        if (original_only) return response;
        TVBOX_LOGD(kTag, "PoW initial response status=%ld redirects=%d ssl_redirects=%d location=%d",
                   response.statusCode(), request.followRedirects() ? 1 : 0,
                   request.followSslRedirects() ? 1 : 0,
                   response.header("Location").empty() ? 0 : 1);
        std::string cookie;
        HttpResponse replaced;
        solve_once(input, response, cookie, replaced);
        if (cookie.empty()) return search_fallback(response, client);
        if (replaced.statusCode() != 0) return replaced;
        // CDN 403 挑战路径保持原有行为：会话池里 302 链上 capture 的 __cdn_verified
        // 必须保留，重放沿用原请求（不清池、不改 Cookie 头）。
        mergeCookieIntoClient(cookie, client);
        HttpResponse retried;
        host.runBlockingIo([&] { retried = performOkHttpRequest(client, input); }, true);
        TVBOX_LOGD(kTag, "PoW replay response status=%ld bytes=%zu redirects=%d ssl_redirects=%d location=%d",
                   retried.statusCode(), retried.body().size(), request.followRedirects() ? 1 : 0,
                   request.followSslRedirects() ? 1 : 0,
                   retried.header("Location").empty() ? 0 : 1);
        if (retried.hasError()) return retried;
        absorb_session_cookies(retried, client);
        return search_fallback(retried, client);
    }

    HttpClient client;
    const auto lookup = [&](const std::string& name) {
        // Keep interpreter calls on the current execution thread and outside transport callbacks.
        static thread_local std::vector<std::pair<const JavaObject*, std::string>> active;
        const auto key = std::make_pair(object_dns, name);
        if (std::find(active.begin(), active.end(), key) != active.end()) {
            host.throwException("Ljava/net/UnknownHostException;", "Recursive DNS lookup");
            return std::vector<std::string>();
        }
        active.push_back(key);
        struct PopLookup {
            std::vector<std::pair<const JavaObject*, std::string>>& active;
            ~PopLookup() { active.pop_back(); }
        } pop{active};
        const auto result = host.callInterfaceMethod(kDnsInterface, "lookup", kDnsLookup,
                                                     {resolver, Value::makeString(name)});
        if (host.callFailed()) return std::vector<std::string>();
        auto addresses = dnsResultAddresses(dynamic_cast<const JavaList*>(object(result)));
        if (addresses.empty()) host.throwException("Ljava/net/UnknownHostException;", "DNS lookup returned no addresses");
        return addresses;
    };
    const auto run_blocking = [&](const auto& operation) { host.runBlockingIo(operation, true); };
    HttpRequest outbound = request;
    if (!original_only) apply_cached_pow(client, outbound);
    HttpResponse response = client.performResolved(outbound, lookup, run_blocking);
    if (original_only) return response;
    TVBOX_LOGD(kTag, "PoW initial response status=%ld redirects=%d ssl_redirects=%d location=%d",
               response.statusCode(), request.followRedirects() ? 1 : 0,
               request.followSslRedirects() ? 1 : 0,
               response.header("Location").empty() ? 0 : 1);
    std::string cookie;
    HttpResponse replaced;
    solve_once(outbound, response, cookie, replaced);
    if (cookie.empty()) return response;
    if (replaced.statusCode() != 0) return replaced;
    // 同上：CDN 403 路径保持原有行为。
    mergeCookieIntoClient(cookie, client);
    HttpResponse retried = client.performResolved(outbound, lookup, run_blocking);
    TVBOX_LOGD(kTag, "PoW replay response status=%ld redirects=%d ssl_redirects=%d location=%d",
               retried.statusCode(), request.followRedirects() ? 1 : 0,
               request.followSslRedirects() ? 1 : 0,
               retried.header("Location").empty() ? 0 : 1);
    if (retried.hasError()) return retried;
    absorb_session_cookies(retried, client);
    return search_fallback(retried, client);
}

bool gsonString(const JsonValue& value, std::string& out) {
    const JsonValue* element = &value;
    while (element->isArray() && element->size() == 1) element = &element->at(0);
    if (element->isArray() || element->isObject() || element->isNull()) return false;
    out = element->toStringValue();
    return true;
}

void addBatchHeaders(HttpRequest& request, const JsonValue& headers) {
    std::vector<std::pair<std::string, std::string>> parsed;
    for (const auto& [name, value] : headers.members()) {
        std::string text;
        if (name.empty() || !gsonString(value, text) ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c <= 0x20 || c >= 0x7f; }) ||
            std::any_of(text.begin(), text.end(), [](unsigned char c) { return (c < 0x20 && c != '\t') || c >= 0x7f; })) {
            return;
        }
        parsed.emplace_back(name, str::trim(text));
    }
    for (const auto& [name, value] : parsed) request.addHeader(name, value);
}

bool setBatchBody(HttpRequest& request, const JsonValue& spec) {
    const JsonValue& data = spec.get("data");
    std::string body;
    std::string content_type;
    std::string post_type;
    if (gsonString(spec.get("postType"), post_type) &&
        str::toLower(post_type) == "form" && data.isObject()) {
        content_type = "application/x-www-form-urlencoded";
        for (const auto& [key, value] : data.members()) {
            std::string field;
            if (!gsonString(value, field)) return false;
            if (!body.empty()) body.push_back('&');
            body += encodeFormField(key, false) + '=' + encodeFormField(field, false);
        }
    } else if (!data.isNull()) {
        body = data.isString() ? data.asString() : toJson(data);
    }
    request.setMethod(HttpMethod::POST).setBody(body, "");
    if (!content_type.empty()) request.addHeader("Content-Type", content_type);
    return true;
}

JsonValue sendBatchRequest(const JsonValue& spec, size_t index) {
    std::string url;
    gsonString(spec.get("url"), url);
    url = str::trim(url);
    const std::string scheme = str::toLower(url.substr(0, url.find(':')));
    if ((scheme != "http" && scheme != "https") || url.find('\0') != std::string::npos) {
        TVBOX_LOGD(kTag, "SpiderApi.multiReq item=%zu invalid URL", index);
        return JsonValue::makeString("");
    }

    HttpRequest request(str::replaceAll(url, " ", "%20"));
    addBatchHeaders(request, spec.get("headers"));
    std::string method;
    if (gsonString(spec.get("method"), method) && str::toLower(method) == "post" &&
        !setBatchBody(request, spec)) {
        TVBOX_LOGD(kTag, "SpiderApi.multiReq item=%zu invalid form", index);
        return JsonValue::makeString("");
    }
    HttpClient client;
    const auto started = std::chrono::steady_clock::now();
    const HttpResponse response = client.perform(request);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    TVBOX_LOGD(kTag, "SpiderApi.multiReq item=%zu status=%ld transport_error=%d bytes=%zu elapsed_ms=%lld",
               index, response.statusCode(), response.hasError() ? 1 : 0, response.body().size(),
               static_cast<long long>(elapsed.count()));
    if (response.hasError()) return JsonValue::makeString("");

    const std::string trimmed = str::trim(response.body());
    JsonValue parsed;
    if (!trimmed.empty() && (trimmed.front() == '{' || trimmed.front() == '[') &&
        JsonParser::parse(trimmed, parsed)) {
        return parsed;
    }
    return JsonValue::makeString(response.body());
}

Value spiderMultiReq(InterpreterHost&, const std::vector<Value>& args,
                     const std::string&, const std::string&) {
    const auto* batch = dynamic_cast<const JavaGsonElement*>(object(arg(args, 1)));
    if (batch == nullptr || !batch->value.isArray() ||
        (batch->value.empty() && batch->added_items.empty())) {
        return Value::makeString("");
    }

    std::vector<const JsonValue*> requests;
    for (const JsonValue& item : batch->value.items()) {
        if (item.isObject()) requests.push_back(&item);
    }
    for (const auto* item : batch->added_items) {
        if (item != nullptr && item->value.isObject()) requests.push_back(&item->value);
    }
    std::vector<JsonValue> results(requests.size());
    if (requests.size() == 1) {
        results[0] = sendBatchRequest(*requests[0], 0);
    } else if (!requests.empty()) {
        std::atomic<size_t> next{0};
        const auto run = [&, cookies = CloudCookieScope::current()]() {
            CloudCookieScope scope(cookies);
            for (size_t index = next.fetch_add(1); index < requests.size(); index = next.fetch_add(1)) {
                results[index] = sendBatchRequest(*requests[index], index);
            }
        };
        const size_t workers = std::min<size_t>(6, requests.size());
        std::vector<std::future<void>> tasks;
        for (size_t worker = 0; worker < workers; ++worker) {
            tasks.push_back(std::async(std::launch::async, run));
        }
        for (auto& task : tasks) task.get();
    }

    JsonBuilder output;
    output.beginArray();
    for (const auto& result : results) output.raw(toJson(result));
    output.endArray();
    return Value::makeString(output.str());
}

void registerOkHttp(BuiltinRegistry& registry) {
    const std::string proxy_cls = "Ljava/net/Proxy;";
    registry.registerMethod(proxy_cls + "-><init>(Ljava/net/Proxy$Type;Ljava/net/SocketAddress;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* proxy = object(arg(args, 0));
            proxy->setField("type", arg(args, 1));
            proxy->setField("address", arg(args, 2));
            return Value();
        });
    for (const char* m : {"type()Ljava/net/Proxy$Type;", "address()Ljava/net/SocketAddress;"}) {
        const bool is_type = std::string(m).rfind("type", 0) == 0;
        registry.registerMethod(proxy_cls + "->" + m,
            [is_type](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return object(arg(args, 0))->getField(is_type ? "type" : "address");
            });
    }
    const std::string client_builder = "Lokhttp3/OkHttpClient$Builder;";
    const std::string client = "Lokhttp3/OkHttpClient;";
    const std::string request_builder = "Lokhttp3/Request$Builder;";
    const std::string form_builder = "Lokhttp3/FormBody$Builder;";
    const std::string multipart_builder = "Lokhttp3/MultipartBody$Builder;";
    const std::string dispatcher = "Lokhttp3/Dispatcher;";
    const std::string connection_pool = "Lokhttp3/ConnectionPool;";

    registry.registerMethod("Lokhttp3/MediaType;", "parse", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string& type, const std::string&) {
        const auto media_type = sval(arg(args, 0));
        const auto slash = media_type.find('/');
        if (slash == std::string::npos || slash == 0 || slash + 1 == media_type.size()) {
            return Value::makeObject(nullptr);
        }
        auto* media = host.newObject(type);
        media->setField("text", Value::makeString(media_type));
        return Value::makeObject(media);
    });
    registry.registerMethod("Lokhttp3/MediaType;->get(Ljava/lang/String;)Lokhttp3/MediaType;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto media_type = sval(arg(args, 0));
            static const std::regex type_and_subtype(R"(^[a-zA-Z0-9!#$%&'*+.^_`{|}~-]+/[a-zA-Z0-9!#$%&'*+.^_`{|}~-]+)");
            static const std::regex parameter(R"mt(;[ 	]*(?:[a-zA-Z0-9!#$%&'*+.^_`{|}~-]+=(?:[a-zA-Z0-9!#$%&'*+.^_`{|}~-]+|"[^"]*"))?)mt");
            std::smatch match;
            bool valid = std::regex_search(media_type, match, type_and_subtype);
            auto tail = valid ? match[0].second : media_type.cend();
            while (valid && tail != media_type.cend()) {
                valid = std::regex_search(tail, media_type.cend(), match, parameter, std::regex_constants::match_continuous);
                if (valid) tail = match[0].second;
            }
            if (!valid) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid media type");
                return Value();
            }
            auto* media = host.newObject("Lokhttp3/MediaType;");
            media->setField("text", Value::makeString(media_type));
            return Value::makeObject(media);
        });
    registry.registerMethod("Lokhttp3/RequestBody;->create(Lokhttp3/MediaType;Ljava/lang/String;)Lokhttp3/RequestBody;",
                            [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* media = object(arg(args, 0));
        std::string content_type = media == nullptr ? std::string() : sval(media->getField("text"));
        if (!content_type.empty() && str::toLower(content_type).find("charset=") == std::string::npos) {
            content_type += "; charset=utf-8";
        }
        auto* body = host.newObject("Lokhttp3/RequestBody;");
        body->setField("contentType", Value::makeString(content_type));
        body->setField("bytes", arg(args, 1));
        return Value::makeObject(body);
    });
    registry.registerMethod("Lokhttp3/RequestBody;->create(Lokhttp3/MediaType;[B)Lokhttp3/RequestBody;",
                            [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        const auto* array = dynamic_cast<const JavaArray*>(object(arg(args, 1)));
        if (!array) {
            host.throwException("Ljava/lang/NullPointerException;", "Request body bytes are null");
            return Value();
        }
        std::string bytes;
        bytes.reserve(array->length());
        for (size_t i = 0; i < array->length(); ++i) bytes.push_back(static_cast<char>(array->get(i).asInt()));
        auto* media = object(arg(args, 0));
        auto* body = host.newObject("Lokhttp3/RequestBody;");
        if (media) body->setField("contentType", media->getField("text"));
        body->setField("bytes", Value::makeString(bytes));
        return Value::makeObject(body);
    });
    for (const char* method : {"add", "addEncoded"}) {
        registry.registerMethod(form_builder, method, [](InterpreterHost&,
                                 const std::vector<Value>& args, const std::string&, const std::string& name) {
            auto* builder = object(arg(args, 0));
            std::string bytes = sval(builder->getField("bytes"));
            if (!bytes.empty()) bytes.push_back('&');
            const auto charset = builder->getField("charset").asString();
            bytes += encodeFormField(sval(arg(args, 1)), name == "addEncoded", charset);
            bytes.push_back('=');
            bytes += encodeFormField(sval(arg(args, 2)), name == "addEncoded", charset);
            builder->setField("bytes", Value::makeString(bytes));
            return arg(args, 0);
        });
    }
    registry.registerMethod(form_builder, "<init>", [](InterpreterHost&, const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
        auto* builder = object(arg(args, 0));
        auto* charset = object(arg(args, 1));
        builder->setField("charset", charset ? charset->getField("name") : Value::makeString("UTF-8"));
        builder->setField("bytes", Value::makeString(""));
        return Value();
    });
    registry.registerMethod(form_builder, "build", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* body = host.newObject("Lokhttp3/FormBody;");
        body->setField("bytes", object(arg(args, 0))->getField("bytes"));
        body->setField("contentType", Value::makeString("application/x-www-form-urlencoded"));
        return Value::makeObject(body);
    });

    registry.registerMethod(multipart_builder + "-><init>()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* builder = object(arg(args, 0));
            const auto uuid = host.callMethod("Ljava/util/UUID;", "randomUUID", "()Ljava/util/UUID;", {});
            builder->setField("boundary", object(uuid)->getField("uuid"));
            builder->setField("contentType", Value::makeString("multipart/mixed"));
            builder->setField("parts", Value::makeObject(host.newList()));
            return Value();
        });
    registry.registerMethod(multipart_builder + "->setType(Lokhttp3/MediaType;)" + multipart_builder,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* media = object(arg(args, 1));
            if (!media) {
                host.throwException("Ljava/lang/NullPointerException;", "MultipartBody type is null");
                return Value();
            }
            const auto type = media->getField("text");
            if (!str::startsWith(str::toLower(sval(type)), "multipart/")) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Expected a multipart media type");
                return Value();
            }
            object(arg(args, 0))->setField("contentType", type);
            return arg(args, 0);
        });
    registry.registerMethod(multipart_builder + "->addFormDataPart(Ljava/lang/String;Ljava/lang/String;)" + multipart_builder,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (arg(args, 1).isNull() || arg(args, 2).isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "MultipartBody form field is null");
                return Value();
            }
            auto name = str::replaceAll(sval(arg(args, 1)), "\r", "%0D");
            name = str::replaceAll(name, "\n", "%0A");
            name = str::replaceAll(name, "\"", "%22");
            const auto value = sval(arg(args, 2));
            auto* parts = static_cast<JavaList*>(object(object(arg(args, 0))->getField("parts")));
            parts->add(Value::makeString("Content-Disposition: form-data; name=\"" + name +
                "\"\r\nContent-Length: " + std::to_string(value.size()) + "\r\n\r\n" + value + "\r\n"));
            return arg(args, 0);
        });
    registry.registerMethod(multipart_builder + "->build()Lokhttp3/MultipartBody;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* builder = object(arg(args, 0));
            const auto* parts = static_cast<const JavaList*>(object(builder->getField("parts")));
            if (parts->items.empty()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Multipart body must have at least one part");
                return Value();
            }
            const auto boundary = sval(builder->getField("boundary"));
            std::string bytes;
            for (const auto& part : parts->items) bytes += "--" + boundary + "\r\n" + sval(part);
            bytes += "--" + boundary + "--\r\n";
            auto* body = host.newObject("Lokhttp3/MultipartBody;");
            body->setField("bytes", Value::makeString(bytes));
            body->setField("contentType", Value::makeString(sval(builder->getField("contentType")) + "; boundary=" + boundary));
            return Value::makeObject(body);
        });

    // The native HTTP backend owns connection policy and TLS configuration.
    const auto fluent = [](InterpreterHost&, const std::vector<Value>& args,
                           const std::string&, const std::string&) { return arg(args, 0); };
    const auto initialize = [](InterpreterHost&, const std::vector<Value>&,
                               const std::string&, const std::string&) { return Value(); };
    registry.registerMethod(client_builder, "<init>", initialize);
    // A fresh client has the same lazy defaults as a new Builder().build().
    registry.registerMethod(client + "-><init>()V", initialize);
    registry.registerMethod(dispatcher, "<init>", initialize);
    registry.registerMethod(connection_pool, "<init>", initialize);
    for (const char* phase : {"connectTimeout", "writeTimeout", "readTimeout"}) {
        registry.registerMethod(client_builder + "->" + phase + "(JLjava/util/concurrent/TimeUnit;)" + client_builder,
            [phase](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* unit = object(arg(args, 2));
                if (!unit) {
                    host.throwException("Ljava/lang/NullPointerException;", "timeout unit");
                    return Value();
                }
                const int64_t scale = unit->getField("nanosecondsPerUnit").asLong();
                const int64_t duration = arg(args, 1).asLong();
                constexpr int64_t max_ns = (int64_t(std::numeric_limits<int>::max()) + 1) * 1000000 - 1;
                if (duration < 0 || scale <= 0 || duration > max_ns / scale ||
                    (duration > 0 && duration * scale < 1000000)) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid timeout duration");
                    return Value();
                }
                object(arg(args, 0))->setField(phase, Value::makeInt(static_cast<int>(duration * scale / 1000000)));
                return arg(args, 0);
            });
    }
    for (const char* method : {"callTimeout", "retryOnConnectionFailure", "sslSocketFactory"}) {
        registry.registerMethod(client_builder, method, fluent);
    }
    for (const char* method : {"addInterceptor", "addNetworkInterceptor"}) {
        registry.registerMethod(client_builder, method, [](InterpreterHost& host,
                                 const std::vector<Value>& args, const std::string&, const std::string& name) {
            auto* builder = object(arg(args, 0));
            auto interceptors = builder->getField(name);
            auto* list = dynamic_cast<JavaList*>(object(interceptors));
            if (list == nullptr) {
                list = host.newList();
                builder->setField(name, Value::makeObject(list));
            }
            list->add(arg(args, 1));
            return arg(args, 0);
        });
    }
    for (const char* name : {"cookieJar", "dispatcher", "connectionPool", "dns", "followRedirects", "followSslRedirects",
                             "protocols", "hostnameVerifier"}) {
        registry.registerMethod(client_builder, name, [](InterpreterHost&,
                                 const std::vector<Value>& args, const std::string&, const std::string& name) {
            object(arg(args, 0))->setField(name, arg(args, 1));
            return arg(args, 0);
        });
    }
    for (const char* name : {"setMaxRequests", "setMaxRequestsPerHost"}) {
        registry.registerMethod(dispatcher, name, [](InterpreterHost& host,
                                 const std::vector<Value>& args, const std::string&, const std::string& name) {
            if (arg(args, 1).asInt() < 1) {
                host.throwException("Ljava/lang/IllegalArgumentException;", name);
                return Value();
            }
            object(arg(args, 0))->setField(name, arg(args, 1));
            return Value();
        });
    }
    registry.registerMethod(client_builder, "build", [client](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* result = host.newObject(client);
        result->fields = object(arg(args, 0))->fields;
        return Value::makeObject(result);
    });
    registry.registerMethod(client_builder + "->proxy(Ljava/net/Proxy;)Lokhttp3/OkHttpClient$Builder;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* builder = object(arg(args, 0));
            builder->setField("proxy", arg(args, 1));
            return Value::makeObject(builder);
        });
    registry.registerMethod(client_builder + "->proxySelector(Ljava/net/ProxySelector;)Lokhttp3/OkHttpClient$Builder;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeObject(object(arg(args, 0)));
        });
    registry.registerMethod(client + "->newBuilder()Lokhttp3/OkHttpClient$Builder;",
        [client_builder](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string&) {
            auto* builder = host.newObject(client_builder);
            builder->fields = object(arg(args, 0))->fields;
            return Value::makeObject(builder);
        });
    registry.registerMethod(client, "dispatcher", [dispatcher](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* instance = object(arg(args, 0));
        auto value = instance->getField("dispatcher");
        if (object(value) == nullptr) {
            value = Value::makeObject(host.newObject(dispatcher));
            instance->setField("dispatcher", value);
        }
        return value;
    });
    registry.registerMethod(request_builder, "<init>", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        object(arg(args, 0))->setField("headers", Value::makeObject(host.newMap()));
        return Value();
    });
    for (const char* method : {"url", "tag"}) {
        registry.registerMethod(request_builder, method, [](InterpreterHost&,
                                 const std::vector<Value>& args, const std::string&, const std::string& name) {
            object(arg(args, 0))->setField(name, arg(args, 1));
            return arg(args, 0);
        });
    }
    const auto setHeader = [](InterpreterHost&,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* headers = dynamic_cast<JavaMap*>(object(object(arg(args, 0))->getField("headers")));
        if (headers != nullptr) headers->put(str::toLower(sval(arg(args, 1))), arg(args, 2));
        return arg(args, 0);
    };
    registry.registerMethod(request_builder, "addHeader", setHeader);
    registry.registerMethod(request_builder, "header", setHeader);
    registry.registerMethod("Lokhttp3/Request;", "url",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto value = object(arg(args, 0))->getField("url");
            if (dynamic_cast<JavaHttpUrl*>(object(value)) != nullptr) return value;
            return makeHttpUrl(host, okhttpRequestUrl(sval(value)));
        });
    // Request.header(name) / headers()：加固壳用它们读回自己设过的请求头
    // （例如判断某个签名头是否已存在）。缺失会走异常分支，逐次调用都触发。
    registry.registerMethod("Lokhttp3/Request;->header(Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* request = object(arg(args, 0));
            if (request == nullptr) return Value::makeObject(nullptr);
            auto* headers = dynamic_cast<JavaMap*>(object(request->getField("headers")));
            if (headers == nullptr) return Value::makeObject(nullptr);
            const auto value = headers->get(str::toLower(sval(arg(args, 1))));
            if (value.type == ValueType::VOID || value.isNull()) return Value::makeObject(nullptr);
            return value;
        });
    registry.registerMethod("Lokhttp3/Request;->headers()Lokhttp3/Headers;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* request = object(arg(args, 0));
            const auto existing = request == nullptr ? Value()
                                                     : request->getField("headersObject");
            if (object(existing) != nullptr) return existing;
            auto* headers_map = request == nullptr ? nullptr
                : dynamic_cast<JavaMap*>(object(request->getField("headers")));
            auto* headers = host.newObject("Lokhttp3/Headers;");
            if (headers == nullptr) return Value::makeObject(nullptr);
            auto* copied = host.newMap();
            if (headers_map != nullptr) copied->entries = headers_map->entries;
            headers->setField("headers", Value::makeObject(copied));
            if (request != nullptr) request->setField("headersObject", Value::makeObject(headers));
            return Value::makeObject(headers);
        });
    for (const char* method : {"get", "values"}) {
        registry.registerMethod("Lokhttp3/Headers;", method,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& method) {
                auto* headers = object(arg(args, 0));
                auto* map = headers == nullptr ? nullptr
                    : dynamic_cast<JavaMap*>(object(headers->getField("headers")));
                if (map == nullptr) {
                    return method == std::string("get") ? Value::makeObject(nullptr)
                                                        : Value::makeObject(host.newList());
                }
                if (method == std::string("get")) {
                    const auto value = map->get(str::toLower(sval(arg(args, 1))));
                    if (value.type == ValueType::VOID || value.isNull()) return Value::makeObject(nullptr);
                    return value;
                }
                auto* list = host.newList();
                for (const auto& [name, value] : map->entries) list->add(value);
                return Value::makeObject(list);
            });
    }
    registry.registerMethod("Lokhttp3/Headers;->size()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* headers = object(arg(args, 0));
            auto* map = headers == nullptr ? nullptr
                : dynamic_cast<JavaMap*>(object(headers->getField("headers")));
            return Value::makeInt(map == nullptr ? 0 : static_cast<int32_t>(map->entries.size()));
        });
    registry.registerMethod("Lokhttp3/Headers;->names()Ljava/util/Set;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* headers = object(arg(args, 0));
            auto* map = headers == nullptr ? nullptr
                : dynamic_cast<JavaMap*>(object(headers->getField("headers")));
            auto* set = host.newObject("Ljava/util/LinkedHashSet;");
            if (set == nullptr) return Value::makeObject(nullptr);
            auto* values = host.newMap();
            if (map != nullptr) {
                for (const auto& [name, value] : map->entries) values->put(name, Value::makeBool(true));
            }
            set->setField("values", Value::makeObject(values));
            return Value::makeObject(set);
        });
    registry.registerMethod("Lokhttp3/Request;->newBuilder()Lokhttp3/Request$Builder;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* request = object(arg(args, 0));
            auto* builder = host.newObject("Lokhttp3/Request$Builder;");
            builder->fields = request->fields;
            const auto* headers = dynamic_cast<JavaMap*>(object(request->getField("headers")));
            if (headers != nullptr) {
                auto* copied = host.newMap();
                copied->entries = headers->entries;
                builder->setField("headers", Value::makeObject(copied));
            }
            return Value::makeObject(builder);
        });
    registry.registerMethod(request_builder, "addHeader",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* headers = dynamic_cast<JavaMap*>(object(object(arg(args, 0))->getField("headers")));
            if (headers != nullptr) {
                const auto key = str::toLower(sval(arg(args, 1)));
                const auto existing = headers->get(key);
                const auto value = sval(arg(args, 2));
                const bool has_existing = existing.type != ValueType::VOID && !existing.isNull();
                headers->put(key, Value::makeString(has_existing ? sval(existing) + ", " + value : value));
            }
            return arg(args, 0);
        });
    registry.registerMethod("Lokhttp3/Headers;->of(Ljava/util/Map;)Lokhttp3/Headers;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* input = dynamic_cast<JavaMap*>(object(arg(args, 0)));
            if (!input) {
                host.throwException("Ljava/lang/NullPointerException;", "Headers.of map");
                return Value();
            }
            auto* fields = host.newMap();
            auto* names = host.newList();
            auto* ordered_values = host.newList();
            for (const auto& [name, value] : input->entries) {
                if (value.isNull()) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "null header value");
                    return Value();
                }
                const auto normalized_name = str::toLower(name);
                const auto normalized_value = str::trim(sval(value));
                auto* values = host.newList();
                values->add(Value::makeString(normalized_value));
                fields->put(normalized_name, Value::makeObject(values));
                names->add(Value::makeString(name));
                ordered_values->add(Value::makeString(normalized_value));
            }
            auto* result = host.newObject("Lokhttp3/Headers;");
            result->setField("toMultimap", Value::makeObject(fields));
            result->setField("names", Value::makeObject(names));
            result->setField("values", Value::makeObject(ordered_values));
            return Value::makeObject(result);
        });
    registry.registerMethod(request_builder + "->headers(Lokhttp3/Headers;)Lokhttp3/Request$Builder;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* source = object(arg(args, 1));
            if (!source) {
                host.throwException("Ljava/lang/NullPointerException;", "Request.Builder.headers");
                return Value();
            }
            auto* copied = host.newMap();
            const auto* fields = dynamic_cast<JavaMap*>(object(source->getField("toMultimap")));
            if (fields) {
                for (const auto& [name, value] : fields->entries) {
                    const auto* values = dynamic_cast<JavaList*>(object(value));
                    if (values && !values->items.empty()) copied->put(name, values->items.back());
                }
            }
            object(arg(args, 0))->setField("headers", Value::makeObject(copied));
            return arg(args, 0);
        });
    const auto set_request_method = [](InterpreterHost& host, const Value& receiver,
                                       const std::string& method, const Value& body) {
        if (method != "GET" && method != "HEAD" && method != "POST") {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Unsupported HTTP request method");
            return Value();
        }
        if ((method == "POST") != (object(body) != nullptr)) {
            host.throwException("Ljava/lang/IllegalArgumentException;",
                                method == "POST" ? "POST requires a request body" : "Method does not permit a request body");
            return Value();
        }
        auto* builder = object(receiver);
        builder->setField("method", Value::makeString(method));
        builder->setField("body", body);
        return receiver;
    };
    registry.registerMethod(request_builder + "->method(Ljava/lang/String;Lokhttp3/RequestBody;)" + request_builder,
        [set_request_method](InterpreterHost& host, const std::vector<Value>& args,
                             const std::string&, const std::string&) {
            return set_request_method(host, arg(args, 0), sval(arg(args, 1)), arg(args, 2));
        });
    for (const std::string method : {"get", "post", "head"}) {
        registry.registerMethod(request_builder, method,
            [set_request_method](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string& name) {
                return set_request_method(host, arg(args, 0), name == "post" ? "POST" : name == "head" ? "HEAD" : "GET",
                                          arg(args, 1));
            });
    }
    registry.registerMethod(request_builder, "build", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        JavaObject* request = host.newObject("Lokhttp3/Request;");
        request->fields = object(arg(args, 0))->fields;
        return Value::makeObject(request);
    });
    registry.registerMethod(client, "newCall", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        JavaObject* call = host.newObject("Lokhttp3/Call;");
        auto* interceptors = host.newList();
        const auto append_interceptors = [interceptors](JavaObject* client, const char* field) {
            const auto* list = dynamic_cast<JavaList*>(object(client->getField(field)));
            if (list != nullptr) interceptors->items.insert(interceptors->items.end(),
                                                            list->items.begin(), list->items.end());
        };
        append_interceptors(object(arg(args, 0)), "addInterceptor");
        call->setField("applicationInterceptorCount", Value::makeInt(static_cast<int32_t>(interceptors->items.size())));
        append_interceptors(object(arg(args, 0)), "addNetworkInterceptor");
        for (const char* phase : {"connectTimeout", "writeTimeout", "readTimeout"}) {
            call->setField(phase, object(arg(args, 0))->getField(phase));
        }
        call->setField("request", arg(args, 1));
        call->setField("interceptors", Value::makeObject(interceptors));
        call->setField("cookieJar", object(arg(args, 0))->getField("cookieJar"));
        call->setField("followRedirects", object(arg(args, 0))->getField("followRedirects"));
        call->setField("followSslRedirects", object(arg(args, 0))->getField("followSslRedirects"));
        call->setField("dns", object(arg(args, 0))->getField("dns"));
        return Value::makeObject(call);
    });
    registry.registerMethod("Lokhttp3/Interceptor$Chain;", "request",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("request");
        });
    registry.registerMethod("Lokhttp3/Interceptor$Chain;", "proceed",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* chain = object(arg(args, 0));
            if (chain->getField("networkInterceptor").asBool() && chain->getField("proceeded").asBool()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Network interceptor must call proceed exactly once");
                return Value();
            }
            chain->setField("proceeded", Value::makeBool(true));
            auto* call = object(chain->getField("call"));
            auto* interceptors = dynamic_cast<JavaList*>(object(chain->getField("interceptors")));
            const auto request = args.size() > 1 ? arg(args, 1) : chain->getField("request");
            const auto index = static_cast<size_t>(std::max(0, chain->getField("nextIndex").asInt()));
            return invokeOkHttpInterceptor(host, call, request, interceptors, index);
        });
    registry.registerMethod("Lokhttp3/Call;", "execute", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* call = object(arg(args, 0));
        auto* interceptors = dynamic_cast<JavaList*>(object(call->getField("interceptors")));
        if (!call->getField("interceptorsActive").asBool() && interceptors != nullptr &&
            !interceptors->items.empty()) {
            call->setField("interceptorsActive", Value::makeBool(true));
            const auto request = call->getField("request");
            const auto result = invokeOkHttpInterceptor(host, const_cast<JavaObject*>(call), request,
                                                        interceptors, 0);
            call->setField("interceptorsActive", Value::makeBool(false));
            return result;
        }
        JavaObject* request = object(call->getField("request"));
        if (request == nullptr) {
            host.throwException("Ljava/io/IOException;", "Missing HTTP request");
            return Value();
        }
        std::string url = okhttpRequestUrl(sval(request->getField("url")));
        HttpRequest http_request(url.substr(0, url.find('#')));
        http_request.setPhaseLimits({call->getField("connectTimeout").asInt(), call->getField("writeTimeout").asInt(),
                                     call->getField("readTimeout").asInt()});
        const auto redirects = call->getField("followRedirects");
        if (redirects.type != ValueType::VOID) http_request.setFollowRedirects(redirects.asBool());
        const auto ssl_redirects = call->getField("followSslRedirects");
        if (ssl_redirects.type != ValueType::VOID) http_request.setFollowSslRedirects(ssl_redirects.asBool());
        bool has_user_agent = false, has_accept_encoding = false, has_range = false;
        if (const auto* headers = dynamic_cast<JavaMap*>(object(request->getField("headers")))) {
            for (const auto& header : headers->entries) {
                const auto name = str::toLower(header.first);
                has_user_agent = has_user_agent || name == "user-agent";
                has_accept_encoding = has_accept_encoding || name == "accept-encoding";
                has_range = has_range || name == "range";
                http_request.addHeader(header.first, sval(header.second));
            }
        }
        if (!has_accept_encoding) {
            if (has_range) http_request.disableDefaultAcceptEncoding();
            else http_request.addHeader("Accept-Encoding", "gzip");
        }
        // Match the reference OkHttp bridge's default instead of inheriting the desktop
        // HTTP client's browser User-Agent. Explicit Spider/interceptor headers win.
        if (!has_user_agent) http_request.addHeader("User-Agent", "okhttp/3.12.1");
        if (sval(request->getField("method")) == "HEAD") http_request.setMethod(HttpMethod::HEAD);
        if (const auto* body = object(request->getField("body"))) {
            const std::string content_type = sval(body->getField("contentType"));
            // Keep explicit headers as the single source of Content-Type for both backends.
            http_request.setMethod(HttpMethod::POST).setBody(sval(body->getField("bytes")), "");
            if (!content_type.empty()) http_request.addHeader("Content-Type", content_type);
        }
        const Value cookie_jar = call->getField("cookieJar");
        auto* jar = object(cookie_jar);
        if (!jar) http_request.disableTransportCookies();
        Value http_url;
        if (jar != nullptr) {
            http_url = makeHttpUrl(host, url);
            const Value stored = host.callMethod(jar->class_name, "loadForRequest",
                                                 "(Lokhttp3/HttpUrl;)Ljava/util/List;",
                                                 {cookie_jar, http_url});
            if (const auto* cookies = dynamic_cast<JavaList*>(object(stored))) {
                std::vector<std::string> pairs;
                for (const auto& value : cookies->items) {
                    if (const auto* cookie = object(value); cookie != nullptr && cookie->hasField("pair")) {
                        pairs.push_back(sval(cookie->getField("pair")));
                    }
                }
                if (!pairs.empty()) http_request.addHeader("Cookie", str::join(pairs, "; "));
            }
        }
        const auto started = std::chrono::steady_clock::now();
        const auto dns = call->getField("dns");
        if (!useOriginalHttpResponse() && (!object(dns) || object(dns) == object(host.systemDns())) &&
            normalizeCloudDirectory(http_request, CloudCookieScope::current())) {
            url = http_request.url();
            TVBOX_LOGD(kTag, "Cloud directory: normalized read-only endpoint");
        }
        const auto* baseline = TransferAudit::baseline();
        const auto trace = baseline ? TransportTrace::current() : nullptr;
        auto* audit = trace ? trace->transfer_audit.get() : nullptr;
        const auto step = baseline ? TransferAudit::prepare(http_request, audit) : TransferAudit::Step::Ignore;
        if (step == TransferAudit::Step::Block) {
            TVBOX_LOGW(kTag, "copy-audit blocked");
            host.throwException("Ljava/io/IOException;", "Unverified cloud transfer during playback test");
            return Value();
        }
        HttpResponse response;
        if (step == TransferAudit::Step::Ignore) {
            response = performWithDns(host, http_request, dns);
        } else {
            // One direct transport attempt. Do not replay a state-changing POST.
            host.runBlockingIo([&] { response = performOkHttpRequest(http_request); }, true);
            audit->observe(step, response);
        }
        const bool allow_get_retry = step == TransferAudit::Step::Ignore &&
            http_request.method() == HttpMethod::GET && !useOriginalHttpResponse();
        if (allow_get_retry && response.statusCode() == 403 &&
            !response.hasError() && !host.callFailed() && object(dns) &&
            object(dns) != object(host.systemDns()) &&
            str::toLower(str::trim(response.body())) == "error code: 1034") {
            TVBOX_LOGD(kTag, "Retrying GET with system DNS after HTTP 403/1034");
            response = performWithDns(host, http_request, host.systemDns());
        }
        if (allow_get_retry && response.statusCode() == 502 &&
            !response.hasError() && !host.callFailed()) {
            TVBOX_LOGD(kTag, "Retrying GET once after HTTP 502");
            response = performWithDns(host, http_request, dns);
        }
        host.recordHttpStatus(response.statusCode());
        if (host.callFailed()) return Value();
        if (!response.hasError() && response.statusCode() == 200 && response.body().empty()) {
            host.recordEmptyHttpResponse();
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        const char* wire_diagnostic = std::getenv("TVBOX_DIAG_HTTP_WIRE");
        if (wire_diagnostic != nullptr && std::strcmp(wire_diagnostic, "1") == 0) {
            TVBOX_LOGD(kTag, "HTTP wire class=OkHttp endpoint=%s method=%s header_fingerprints=%s",
                       httpEndpointForLog(url).c_str(),
                       http_request.method() == HttpMethod::POST ? "POST" : http_request.method() == HttpMethod::HEAD ? "HEAD" : "GET",
                       httpHeaderFingerprintsForLog(http_request).c_str());
        }
        TVBOX_LOGD(kTag,
                   "OkHttp %s endpoint=%s query_names=%s headers=%s request_bytes=%zu request_sha256=%s status=%ld "
                   "response_bytes=%zu response_sha256=%s response_shape=%s response_meta=%s "
                   "elapsed_ms=%lld",
                   http_request.method() == HttpMethod::POST ? "POST" : "GET",
                   httpEndpointForLog(url).c_str(),
                   httpQueryNamesForLog(url).c_str(), httpHeaderNamesForLog(http_request).c_str(),
                   http_request.body().size(),
                   crypto::sha256Hex(http_request.body()).c_str(), response.statusCode(),
                   response.body().size(), crypto::sha256Hex(response.body()).c_str(),
                   jsonShapeForLog(response.body()).c_str(), jsonStatusForLog(response.body()).c_str(),
                   static_cast<long long>(elapsed.count()));
        if (std::getenv("TVBOX_DIAG_HTTP_CACHE") != nullptr) {
            const auto control = str::toLower(response.header("Cache-Control"));
            const auto life = control.find("max-age=");
            const auto lifetime = life == std::string::npos ? std::string() : control.substr(life + 8);
            const auto digits = lifetime.substr(0, lifetime.find_first_not_of("0123456789"));
            const auto age = response.header("Age");
            // Only report recognized Vary dimensions and a validated HTTP date.
            unsigned vary_mask = 0;
            for (const auto& field : response.headers()) {
                if (str::toLower(field.first) != "vary") continue;
                for (const auto& name : str::split(str::toLower(field.second), ",")) {
                    const auto key = str::trim(name);
                    vary_mask |= key == "accept-encoding" ? 1u : key == "origin" ? 2u :
                                 key == "authorization" ? 4u : key == "cookie" ? 8u :
                                 key == "*" ? 16u : 32u;
                }
            }
            const auto server_date = response.header("Date");
            const bool valid_date = server_date.size() == 29 && server_date.substr(25) == " GMT" &&
                server_date.find_first_not_of(" 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz,:") == std::string::npos;
            TVBOX_LOGD(kTag, "HTTP cache variant mask=%u date=[%s]", vary_mask,
                       valid_date ? server_date.c_str() : "");
            TVBOX_LOGD(kTag, "HTTP freshness control=%d public=%d max_age=%d revalidate=%d private=%d "
                       "no_store=%d expires=%d set_cookie=%d vary=%d max_age_seconds=%s age_seconds=%s",
                       !control.empty(), control.find("public") != std::string::npos,
                       control.find("max-age=") != std::string::npos,
                       control.find("no-cache") != std::string::npos,
                       control.find("private") != std::string::npos,
                       control.find("no-store") != std::string::npos, response.hasHeader("Expires"),
                       response.hasHeader("Set-Cookie"), response.hasHeader("Vary"),
                       digits.empty() || digits.size() > 10 ? "unknown" : digits.c_str(),
                       age.empty() || age.size() > 10 || age.find_first_not_of("0123456789") != std::string::npos
                           ? "unknown" : age.c_str());
        }
        const char* diagnose_registration = std::getenv("TVBOX_DIAG_DEVICE_REGISTER");
        if (diagnose_registration != nullptr && std::strcmp(diagnose_registration, "1") == 0 &&
            url.find("log5-applog-lf.fqnovel.com/service/2/device_register/") != std::string::npos) {
            static constexpr char kHex[] = "0123456789abcdef";
            static constexpr const char* kHeaderNames[] = {
                "content-type", "log-encode-type", "user-agent", "x-ss-dp",
                "x-ss-stub", "x-vc-bdturing-sdk-version"
            };
            const std::string& body = http_request.body();
            const size_t prefix_size = std::min<size_t>(body.size(), 64);
            std::string prefix_hex;
            prefix_hex.reserve(prefix_size * 2);
            for (size_t i = 0; i < prefix_size; ++i) {
                const auto byte = static_cast<unsigned char>(body[i]);
                prefix_hex.push_back(kHex[byte >> 4]);
                prefix_hex.push_back(kHex[byte & 0x0F]);
            }
            std::string header_values;
            for (const auto& header : http_request.headers()) {
                const std::string name = str::toLower(header.first);
                if (std::find(std::begin(kHeaderNames), std::end(kHeaderNames), name) == std::end(kHeaderNames)) {
                    continue;
                }
                if (!header_values.empty()) header_values += " | ";
                header_values += name + "=" + header.second;
            }
            TVBOX_LOGD(kTag, "device_register diagnostic headers=%s", header_values.c_str());
            TVBOX_LOGD(kTag, "device_register body prefix hex (%zu/%zu bytes)=%s",
                       prefix_size, body.size(), prefix_hex.c_str());
        }
        if (response.hasError()) {
            host.throwException(httpException(response), response.error());
            return Value();
        }
        const bool transparent_gzip = !has_accept_encoding && !has_range && response.gzipDecoded();
        if (transparent_gzip) response.removeHeader("Content-Length");
        JavaMap* fields = host.newMap();
        JavaList* cookies = host.newList();
        JavaList* ordered_names = host.newList();
        JavaList* ordered_values = host.newList();
        for (const auto& header : response.headers()) {
            const std::string name = str::toLower(header.first);
            if (name == "set-cookie") {
                const std::string cookie = header.second.substr(0, header.second.find(';'));
                if (cookie.find('=') != std::string::npos) {
                    auto* entry = host.newObject("Lokhttp3/Cookie;");
                    entry->setField("pair", Value::makeString(cookie));
                    entry->setField("toString", Value::makeString(header.second));
                    cookies->items.push_back(Value::makeObject(entry));
                }
            }
            auto* entries = dynamic_cast<JavaList*>(object(fields->get(name)));
            if (entries == nullptr) {
                entries = host.newList();
                fields->put(name, Value::makeObject(entries));
            }
            entries->items.push_back(Value::makeString(header.second));
            ordered_names->add(Value::makeString(header.first));
            ordered_values->add(Value::makeString(header.second));
        }
        if (jar != nullptr && !cookies->items.empty()) {
            host.callMethod(jar->class_name, "saveFromResponse", "(Lokhttp3/HttpUrl;Ljava/util/List;)V",
                            {cookie_jar, http_url, Value::makeObject(cookies)});
        }
        JavaObject* headers = host.newObject("Lokhttp3/Headers;");
        headers->setField("toMultimap", Value::makeObject(fields));
        headers->setField("names", Value::makeObject(ordered_names));
        headers->setField("values", Value::makeObject(ordered_values));
        ProxyContentRange::observe(response);
        auto* body = makeHttpResponseBody(host, std::move(response.body()), response.header("Content-Type"));
        if (transparent_gzip) body->setField("contentLength", Value::makeLong(-1));
        JavaObject* result = host.newObject("Lokhttp3/Response;");
        result->setField("body", Value::makeObject(body));
        result->setField("headers", Value::makeObject(headers));
        // GET and HEAD keep their method on redirects. Preserve the original call's request.
        auto* response_request = request;
        const auto& effective_url = response.effectiveUrl();
        if (http_request.method() != HttpMethod::POST && !effective_url.empty() && effective_url != http_request.url()) {
            response_request = host.newObject("Lokhttp3/Request;");
            response_request->fields = request->fields;
            response_request->setField("url", Value::makeString(effective_url));
            const JavaHttpUrl initial_url(url);
            const JavaHttpUrl final_url(effective_url);
            if (sval(initial_url.getField("scheme")) != sval(final_url.getField("scheme")) ||
                sval(initial_url.getField("host")) != sval(final_url.getField("host")) ||
                initial_url.getField("port").asInt() != final_url.getField("port").asInt()) {
                // The transport can strip sensitive headers on cross-origin redirects.
                auto* headers = host.newMap();
                if (const auto* initial_headers = dynamic_cast<JavaMap*>(object(request->getField("headers")))) {
                    for (const auto& [name, value] : initial_headers->entries) {
                        if (name != "host" && name != "authorization" && name != "proxy-authorization" && name != "cookie") {
                            headers->put(name, value);
                        }
                    }
                }
                response_request->setField("headers", Value::makeObject(headers));
            }
        }
        result->setField("request", Value::makeObject(response_request));
        result->setField("code", Value::makeInt(static_cast<int32_t>(response.statusCode())));
        return Value::makeObject(result);
    });

    const auto get_field = [](InterpreterHost&, const std::vector<Value>& args,
                              const std::string&, const std::string& method) {
        return object(arg(args, 0))->getField(method);
    };
    for (const char* method : {"body", "headers", "code"}) {
        registry.registerMethod("Lokhttp3/Response;", method, get_field);
    }
    registry.registerMethod("Lokhttp3/Response;->request()Lokhttp3/Request;", get_field);
    registry.registerMethod("Lokhttp3/Response;->headers(Ljava/lang/String;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto headers = object(arg(args, 0))->getField("headers");
            if (object(headers) == nullptr) return host.emptyList();
            return host.callMethod("Lokhttp3/Headers;", "values", "(Ljava/lang/String;)Ljava/util/List;",
                                   {headers, arg(args, 1)});
        });
    registry.registerMethod("Lokhttp3/Response;->isSuccessful()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int status = object(arg(args, 0))->getField("code").asInt();
            return Value::makeBool(status >= 200 && status < 300);
        });
    registry.registerMethod("Lokhttp3/Response;->isRedirect()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int status = object(arg(args, 0))->getField("code").asInt();
            return Value::makeBool(status == 300 || status == 301 || status == 302 ||
                                   status == 303 || status == 307 || status == 308);
        });
    registry.registerMethod("Lokhttp3/Response;", "close", initialize);
    // The native response body is buffered and owns no open transport handle.
    registry.registerMethod("Lokhttp3/ResponseBody;->close()V", initialize);
    registry.registerMethod("Lokhttp3/ResponseBody;", "string",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* body = object(arg(args, 0));
            const auto value = body->getField("string");
            const auto charset = responseCharset(body->getField("contentType").asString());
            if (Logger::instance().level() <= LogLevel::Debug) {
                const auto text = javaStringOf(value);
                TVBOX_LOG_DEBUG(kTag, "ResponseBody.string bytes=%zu sha256=%s",
                                text.size(), crypto::sha256Hex(text).c_str());
            }
            if (!charset.empty() && charset != "utf-8" && charset != "utf8") {
                auto decoded = decodeJavaText(value.asString(), charset);
                if (decoded) return Value::makeString(std::move(*decoded));
            }
            return value;
        });
    registry.registerMethod("Lokhttp3/ResponseBody;", "contentType", get_field);
    registry.registerMethod("Lokhttp3/ResponseBody;->contentLength()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("contentLength");
        });
    registry.registerMethod("Lokhttp3/ResponseBody;->bytes()[B",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* body = object(arg(args, 0));
            return responseBodyBytes(host, *body);
        });
    registry.registerMethod("Lokhttp3/ResponseBody;->byteStream()Ljava/io/InputStream;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* body = object(arg(args, 0));
            return makeSharedInputStream(host, body->getField("string"));
        });
    const auto response_header = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string&) {
        auto* response = object(arg(args, 0));
        auto* headers = object(response->getField("headers"));
        if (headers != nullptr) {
            auto value = host.callMethod(headers->class_name, "get", "(Ljava/lang/String;)Ljava/lang/String;",
                                         {Value::makeObject(headers), arg(args, 1)});
            if (value.type == ValueType::STRING) return value;
        }
        return args.size() > 2 ? args[2] : Value::makeObject(nullptr);
    };
    registry.registerMethod("Lokhttp3/Response;->header(Ljava/lang/String;)Ljava/lang/String;", response_header);
    registry.registerMethod("Lokhttp3/Response;->header(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                            response_header);
    registry.registerMethod("Lokhttp3/Response;->newBuilder()Lokhttp3/Response$Builder;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* response = object(arg(args, 0));
            auto* builder = host.newObject("Lokhttp3/Response$Builder;");
            builder->fields = response->fields;
            return Value::makeObject(builder);
        });
    registry.registerMethod("Lokhttp3/Response$Builder;", "headers",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(arg(args, 0))->setField("headers", arg(args, 1));
            return arg(args, 0);
        });
    for (const char* method : {"header", "addHeader"}) {
        registry.registerMethod("Lokhttp3/Response$Builder;", method,
            [method](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* builder = object(arg(args, 0));
                auto* source = object(builder->getField("headers"));
                auto* headers = copyHeaders(host, source);
                auto* fields = dynamic_cast<JavaMap*>(object(headers->getField("toMultimap")));
                const auto key = str::toLower(sval(arg(args, 1)));
                auto* values = dynamic_cast<JavaList*>(object(fields->get(key)));
                if (values == nullptr || std::string(method) == "header") {
                    values = host.newList();
                    fields->put(key, Value::makeObject(values));
                }
                values->add(arg(args, 2));
                auto* names = dynamic_cast<JavaList*>(object(headers->getField("names")));
                auto* ordered_values = dynamic_cast<JavaList*>(object(headers->getField("values")));
                if (std::string(method) == "header" && names != nullptr && ordered_values != nullptr) {
                    for (size_t i = names->items.size(); i > 0; --i) {
                        if (str::toLower(sval(names->items[i - 1])) == key) {
                            names->items.erase(names->items.begin() + static_cast<std::ptrdiff_t>(i - 1));
                            ordered_values->items.erase(ordered_values->items.begin() + static_cast<std::ptrdiff_t>(i - 1));
                        }
                    }
                }
                if (names != nullptr) names->add(arg(args, 1));
                if (ordered_values != nullptr) ordered_values->add(arg(args, 2));
                builder->setField("headers", Value::makeObject(headers));
                return arg(args, 0);
            });
    }
    registry.registerMethod("Lokhttp3/Response$Builder;", "body",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(arg(args, 0))->setField("body", arg(args, 1));
            return arg(args, 0);
        });
    registry.registerMethod("Lokhttp3/Response$Builder;->build()Lokhttp3/Response;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* response = host.newObject("Lokhttp3/Response;");
            response->fields = object(arg(args, 0))->fields;
            return Value::makeObject(response);
        });
    registry.registerMethod("Lokhttp3/Headers;", "toMultimap", get_field);
    const auto indexed_header = [](InterpreterHost& host,
                                   const std::vector<Value>& args,
                                   const std::string&, const std::string& field) {
        auto* headers = object(arg(args, 0));
        auto* values = headers == nullptr
            ? nullptr
            : dynamic_cast<JavaList*>(object(headers->getField(field)));
        const int index = arg(args, 1).asInt();
        if (values == nullptr || index < 0 || static_cast<size_t>(index) >= values->items.size()) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "header index out of range");
            return Value();
        }
        return values->items[static_cast<size_t>(index)];
    };
    registry.registerMethod("Lokhttp3/Headers;->names()Ljava/util/Set;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* headers = object(arg(args, 0));
            const auto* names = dynamic_cast<const JavaList*>(object(headers->getField("names")));
            std::map<std::string, Value> unique;
            if (names != nullptr) {
                for (const auto& name : names->items) unique.try_emplace(str::toLower(sval(name)), name);
            } else if (const auto* fields = dynamic_cast<const JavaMap*>(object(headers->getField("toMultimap")))) {
                for (const auto& name : fields->keySet()) {
                    unique.try_emplace(str::toLower(name), Value::makeString(name));
                }
            }
            auto* set = host.newList();
            set->class_name = "Ljava/util/TreeSet;";
            set->setField("ignoreAsciiCase", Value::makeBool(true));
            set->items.reserve(unique.size());
            for (const auto& entry : unique) set->items.push_back(entry.second);
            return host.callMethod("Ljava/util/Collections;", "unmodifiableSet",
                                   "(Ljava/util/Set;)Ljava/util/Set;", {Value::makeObject(set)});
        });
    registry.registerMethod("Lokhttp3/Headers;->name(I)Ljava/lang/String;",
        [indexed_header](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string&) {
            return indexed_header(host, args, "", "names");
        });
    registry.registerMethod("Lokhttp3/Headers;->value(I)Ljava/lang/String;",
        [indexed_header](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string&) {
            return indexed_header(host, args, "", "values");
        });
    registry.registerMethod("Lokhttp3/Headers;->get(Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* headers = object(arg(args, 0));
            auto* fields = headers == nullptr
                ? nullptr
                : dynamic_cast<JavaMap*>(object(headers->getField("toMultimap")));
            if (fields == nullptr) return Value();
            const std::string name = str::toLower(sval(arg(args, 1)));
            const auto* values = dynamic_cast<JavaList*>(object(fields->get(name)));
            return values != nullptr && !values->items.empty()
                ? values->items.back()
                : Value();
        });
    registry.registerMethod("Lokhttp3/Headers;->values(Ljava/lang/String;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* headers = object(arg(args, 0));
            const auto* fields = headers == nullptr ? nullptr :
                dynamic_cast<const JavaMap*>(object(headers->getField("toMultimap")));
            const auto* stored = fields == nullptr ? nullptr : dynamic_cast<const JavaList*>(
                object(fields->get(str::toLower(sval(arg(args, 1))))));
            auto* result = host.newList();
            if (stored != nullptr) result->items = stored->items;
            return host.callMethod("Ljava/util/Collections;", "unmodifiableList",
                                   "(Ljava/util/List;)Ljava/util/List;", {Value::makeObject(result)});
        });
    registry.registerMethod("Lokhttp3/Headers;->size()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* fields = dynamic_cast<JavaMap*>(object(object(arg(args, 0))->getField("toMultimap")));
            size_t count = 0;
            if (fields) {
                for (const auto& entry : fields->entries) {
                    const auto* values = dynamic_cast<JavaList*>(object(entry.second));
                    if (values) count += values->items.size();
                }
            }
            return Value::makeInt(static_cast<int32_t>(count));
        });
    registry.registerMethod("Ljava/net/IDN;->toASCII(Ljava/lang/String;)Ljava/lang/String;", idnToAscii);
    registry.registerMethod("Ljava/net/IDN;->toASCII(Ljava/lang/String;I)Ljava/lang/String;", idnToAscii);
    registerHttpUrlParts(registry);
    registry.registerMethod(kHttpUrlClass, "host", get_field);
    registry.registerMethod(kHttpUrlClass, "scheme", get_field);
    registry.registerMethod("Lokhttp3/HttpUrl;->port()I", get_field);
    registry.registerMethod("Lokhttp3/HttpUrl;->toString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("url");
        });
    registry.registerMethod("Lokhttp3/HttpUrl;->isHttps()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(sval(object(arg(args, 0))->getField("scheme")) == "https");
        });
    for (const std::string entry : {"get", "parse"}) {
        registry.registerMethod("Lokhttp3/HttpUrl;->" + entry + "(Ljava/lang/String;)Lokhttp3/HttpUrl;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto url = okhttpRequestUrl(sval(arg(args, 0)));
                const auto separator = url.find("://");
                if (separator == url.npos || url.find_first_of("/?#", separator + 3) == separator + 3 ||
                    separator + 3 == url.size() ||
                    (str::toLower(url.substr(0, separator)) != "https" && str::toLower(url.substr(0, separator)) != "http")) {
                    if (name == "get") host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid HTTP URL");
                    return Value::makeObject(nullptr);
                }
                return makeHttpUrl(host, url);
            });
    }
    registry.registerMethod("Lokhttp3/Cookie;", "toString", get_field);

    registry.registerMethod("Ljavax/net/ssl/SSLSocketFactory;", "getDefault", [](InterpreterHost& host,
                             const std::vector<Value>&, const std::string& type, const std::string&) {
        return Value::makeObject(host.newObject(type));
    });
    registry.registerMethod("Ljavax/net/ssl/SSLSocketFactory;-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    // The no-argument socket is used for protocol inspection. Requests use WinHTTP or curl.
    registry.registerMethod("Ljavax/net/ssl/SSLSocketFactory;->createSocket()Ljava/net/Socket;",
                            [](InterpreterHost& host, const std::vector<Value>&,
                               const std::string&, const std::string&) {
        return Value::makeObject(host.newObject("Ljavax/net/ssl/SSLSocket;"));
    });
    for (const char* name : {"getSupportedProtocols", "getSupportedCipherSuites", "getEnabledCipherSuites"}) {
        registry.registerMethod("Ljavax/net/ssl/SSLSocket;", name, [](InterpreterHost& host,
                                 const std::vector<Value>&, const std::string&, const std::string&) {
            // The compatibility socket exposes no configurable algorithms. The HTTP backend negotiates TLS.
            auto* result = host.newArray(ValueType::OBJECT, 0);
            result->class_name = "[Ljava/lang/String;";
            return Value::makeArray(result);
        });
    }

    registry.registerMethod("Ljavax/net/ssl/SSLContext;", "getInstance", [](InterpreterHost& host,
                             const std::vector<Value>&, const std::string& type, const std::string&) {
        return Value::makeObject(host.newObject(type));
    });
    registry.registerMethod("Ljavax/net/ssl/SSLContext;", "getSocketFactory", [](InterpreterHost& host,
                             const std::vector<Value>&, const std::string&, const std::string&) {
        return Value::makeObject(host.newObject("Ljavax/net/ssl/SSLSocketFactory;"));
    });
    registry.registerMethod("Ljavax/net/ssl/SSLContext;->init([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;Ljava/security/SecureRandom;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* context = object(arg(args, 0));
            context->setField("keyManagers", arg(args, 1));
            context->setField("trustManagers", arg(args, 2));
            context->setField("secureRandom", arg(args, 3));
            return Value();
        });
    registry.registerMethod("Ljavax/net/ssl/HttpsURLConnection;->setDefaultSSLSocketFactory(Ljavax/net/ssl/SSLSocketFactory;)V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
}

// AES キー長から CBC/ECB を実行するヘルパー
std::string runAes(const std::string& mode,  // "CBC" / "ECB"
                   bool encrypt,
                   const std::string& data,
                   const std::string& key,
                   const std::string& iv, bool padding) {
    const bool is_cbc = (mode == "CBC");
    if (encrypt) {
        return is_cbc ? crypto::aesCbcEncrypt(data, key, iv, padding)
                      : crypto::aesEcbEncrypt(data, key, padding);
    } else {
        return is_cbc ? crypto::aesCbcDecrypt(data, key, iv, padding)
                      : crypto::aesEcbDecrypt(data, key, padding);
    }
}

// com.github.catvod.net.OkHttp の静的 HTTP メソッドを実装する内部関数
std::string catvod_http(InterpreterHost& host, bool is_post, const std::vector<Value>& args) {
    // 静态方法: OkHttp.string(url) / OkHttp.string(url, map)
    // args[0] = this(null for static) or url, depending on call convention
    // TVBox spider 通常用: OkHttp.string(url) / OkHttp.string(url, headerMap)
    std::string url;
    std::string body;
    std::unordered_map<std::string, std::string> headers;

    // args layout (static call, no receiver):
    //   [0] = url string
    //   [1] = optional body (POST) or header map object
    //   [2] = optional header map object (POST)
    size_t idx = 0;
    // skip null/void receiver if interpreter prepended one
    if (!args.empty() && args[0].type != ValueType::STRING &&
        args[0].type != ValueType::VOID) {
        idx = 1;
    }
    if (idx < args.size()) url = sval(arg(args, idx++));

    if (is_post && idx < args.size()) {
        const Value& bv = arg(args, idx++);
        if (bv.type == ValueType::STRING) body = bv.stringValue();
    }
    // header map (JavaMap)
    if (idx < args.size()) {
        auto* jmap = dynamic_cast<JavaMap*>(
            static_cast<JavaObject*>(arg(args, idx).asObject()));
        if (jmap) {
            for (const auto& kv : jmap->entries) {
                headers[kv.first] = javaStringOf(kv.second);
            }
        }
    }

    if (url.empty()) return {};

    HttpRequest req(url);
    req.setTimeoutMs(15000).setVerifySsl(false);
    for (const auto& h : headers) req.addHeader(h.first, h.second);

    if (is_post) {
        req.setMethod(HttpMethod::POST);
        const std::string ct = headers.count("Content-Type")
            ? headers.at("Content-Type") : "application/x-www-form-urlencoded";
        req.setBody(body, ct);
    }
    return performWithDns(host, req, host.safeDns()).body();
}

} // namespace (anonymous)

// ============================================================================
// 宿主对象构造
// ============================================================================

JavaCipher::JavaCipher()
    : JavaObject("Ljavax/crypto/Cipher;") {}

JavaMessageDigest::JavaMessageDigest(const std::string& algo)
    : JavaObject("Ljava/security/MessageDigest;"), algorithm(algo) {}

JavaSecretKeySpec::JavaSecretKeySpec()
    : JavaObject("Ljavax/crypto/spec/SecretKeySpec;") {}

JavaIvParameterSpec::JavaIvParameterSpec()
    : JavaObject("Ljavax/crypto/spec/IvParameterSpec;") {}

// ============================================================================
// registerNetCryptoBuiltins
// ============================================================================

void registerNetCryptoBuiltins(BuiltinRegistry& reg) {
#ifdef _WIN32
    registerAcceptedSocketIo(reg);
    registerServerSockets(reg);
#else
    // This runtime exposes HTTP through the host, so Java socket listeners cannot be bound.
    // Report the documented I/O failure before callers publish a fictitious local endpoint.
    const auto unavailable_listener = [](InterpreterHost& host, const std::vector<Value>&,
                                         const std::string&, const std::string&) {
        host.throwException("Ljava/io/IOException;", "Java ServerSocket listening is unavailable in this runtime");
        return Value();
    };
    for (const std::string signature : {"<init>(I)V", "<init>(II)V", "<init>(IILjava/net/InetAddress;)V",
                                         "bind(Ljava/net/SocketAddress;)V", "bind(Ljava/net/SocketAddress;I)V"}) {
        reg.registerMethod("Ljava/net/ServerSocket;->" + signature, unavailable_listener);
    }

#endif
    registerDnsBuiltins(reg);
    registerDohBuiltins(reg);
    registerOkHttp(reg);
    reg.registerMethod(std::string(kSpiderApiClass) + "->multiReq(Lcom/google/gson/JsonArray;)Ljava/lang/String;",
                       spiderMultiReq);

    // ----------------------------------------------------------------
    // com.github.catvod.net.OkHttp  — TVBox spider HTTP 工具
    // ----------------------------------------------------------------
    const std::string kOkHttp = "Lcom/github/catvod/net/OkHttp;";

    reg.registerMethod(kOkHttp, "string", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        return Value::makeString(catvod_http(host, false, args));
    });
    reg.registerMethod(kOkHttp, "post", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        return Value::makeString(catvod_http(host, true, args));
    });
    reg.registerMethod(kOkHttp, "newCall", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        // 兼容 OkHttp.newCall(request).execute()：直接执行 GET
        return Value::makeString(catvod_http(host, false, args));
    });

    // ----------------------------------------------------------------
    // javax.crypto.spec.SecretKeySpec
    //   new SecretKeySpec(byte[] key, String algorithm)
    // ----------------------------------------------------------------
    const std::string kSecretKeySpec = "Ljavax/crypto/spec/SecretKeySpec;";

    reg.registerMethod(kSecretKeySpec + "-><init>([BIILjava/lang/String;)V", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaSecretKeySpec*>(object(arg(args, 0)));
        if (self && copyByteSlice(host, args, self->key_bytes)) self->algorithm = sval(arg(args, 4));
        return Value();
    });

    reg.registerMethod(kSecretKeySpec, "<init>", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaSecretKeySpec*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        // arg1: byte[] or String key
        const Value& kv = arg(args, 1);
        if (kv.type == ValueType::STRING) {
            self->key_bytes = kv.stringValue();
        } else if (auto* arr = dynamic_cast<JavaArray*>(
                       static_cast<JavaObject*>(kv.asObject()))) {
            self->key_bytes.clear();
            for (size_t i = 0; i < arr->length(); ++i)
                self->key_bytes.push_back(static_cast<char>(arr->get(i).asInt()));
        }
        self->algorithm = sval(arg(args, 2));
        return Value::makeVoid();
    });
    reg.registerMethod(kSecretKeySpec + "->getEncoded()[B", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaSecretKeySpec*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return self ? makeByteArray(host, self->key_bytes) : Value::makeObject(nullptr);
    });

    const std::string mac = "Ljavax/crypto/Mac;";
    reg.registerMethod(mac + "->getInstance(Ljava/lang/String;)Ljavax/crypto/Mac;",
        [mac](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto algorithm = str::toLower(sval(arg(args, 0)));
            if (algorithm != "hmacsha1" && algorithm != "hmacsha256") {
                host.throwException("Ljava/security/NoSuchAlgorithmException;", "Unsupported Mac algorithm");
                return Value();
            }
            auto* instance = host.newObject(mac);
            instance->setField("algorithm", Value::makeString(algorithm));
            return Value::makeObject(instance);
        });
    reg.registerMethod(mac + "->init(Ljava/security/Key;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* key = dynamic_cast<const JavaSecretKeySpec*>(object(arg(args, 1)));
            if (!key || key->key_bytes.empty()) {
                host.throwException("Ljava/security/InvalidKeyException;", "Mac needs a secret key");
                return Value();
            }
            object(arg(args, 0))->setField("key", Value::makeString(key->key_bytes));
            object(arg(args, 0))->setField("input", Value::makeString(""));
            return Value();
        });
    const auto macInput = [](InterpreterHost& host, const std::vector<Value>& args,
                             const std::string&, const std::string& method) {
        auto* instance = object(arg(args, 0));
        if (!instance->hasField("key")) {
            host.throwException("Ljava/lang/IllegalStateException;", "Mac is not initialized");
            return Value();
        }
        auto input = sval(instance->getField("input"));
        if (args.size() > 1) {
            const auto* bytes = dynamic_cast<const JavaArray*>(object(arg(args, 1)));
            if (bytes && bytes->element_type == ValueType::BYTE) {
                input.reserve(input.size() + bytes->length());
                input.assign(bytes->bytes.begin(), bytes->bytes.end());
            } else if (args[1].type == ValueType::STRING) {
                input += args[1].stringValue();
            } else {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Mac input must be a byte array");
                return Value();
            }
        }
        if (method == "update") {
            instance->setField("input", Value::makeString(input));
            return Value();
        }
        const auto key = sval(instance->getField("key"));
        const auto digest = sval(instance->getField("algorithm")) == "hmacsha1"
            ? crypto::hmacSha1Raw(input, key) : crypto::hmacSha256Raw(input, key);
        instance->setField("input", Value::makeString(""));
        return makeByteArray(host, digest);
    };
    reg.registerMethod(mac + "->update([B)V", macInput);
    reg.registerMethod(mac + "->doFinal([B)[B", macInput);
    reg.registerMethod(mac + "->doFinal()[B", macInput);

    // ----------------------------------------------------------------
    // javax.crypto.spec.IvParameterSpec
    //   new IvParameterSpec(byte[] iv)
    // ----------------------------------------------------------------
    const std::string kIvSpec = "Ljavax/crypto/spec/IvParameterSpec;";

    reg.registerMethod(kIvSpec + "-><init>([BII)V", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaIvParameterSpec*>(object(arg(args, 0)));
        if (self) copyByteSlice(host, args, self->iv_bytes);
        return Value();
    });

    reg.registerMethod(kIvSpec, "<init>", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaIvParameterSpec*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        const Value& iv = arg(args, 1);
        if (iv.type == ValueType::STRING) {
            self->iv_bytes = iv.stringValue();
        } else if (auto* arr = dynamic_cast<JavaArray*>(
                       static_cast<JavaObject*>(iv.asObject()))) {
            self->iv_bytes.clear();
            for (size_t i = 0; i < arr->length(); ++i)
                self->iv_bytes.push_back(static_cast<char>(arr->get(i).asInt()));
        }
        return Value::makeVoid();
    });
    reg.registerMethod(kIvSpec + "->getIV()[B", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaIvParameterSpec*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return self ? makeByteArray(host, self->iv_bytes) : Value::makeObject(nullptr);
    });

    // ----------------------------------------------------------------
    // javax.crypto.Cipher
    //   getInstance(transformation)  → static factory
    //   init(mode, key)
    //   init(mode, key, iv)
    //   doFinal(input)
    // ----------------------------------------------------------------
    const std::string kCipher = "Ljavax/crypto/Cipher;";

    for (const char* spec : {kRsaPublicSpec, kRsaPrivateSpec}) {
        reg.registerMethod(std::string(spec) + "-><init>([B)V", [](InterpreterHost& host,
            const std::vector<Value>& args, const std::string&, const std::string&) {
            if (arg(args, 1).isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "encoded RSA key");
            } else if (auto* self = object(arg(args, 0))) {
                self->setField("_rsa_der", Value::makeString(byteString(arg(args, 1))));
            }
            return Value();
        });
    }
    reg.registerMethod(std::string(kRsaFactory) + "->getInstance(Ljava/lang/String;)Ljava/security/KeyFactory;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (str::toLower(sval(arg(args, 0))) == "rsa") {
                return Value::makeObject(host.heap().create<JavaObject>(kRsaFactory));
            }
            host.throwException("Ljava/security/NoSuchAlgorithmException;", "Unsupported KeyFactory algorithm");
            return Value();
        });
    for (bool private_key : {false, true}) {
        const std::string type = private_key ? "Ljava/security/PrivateKey;" : "Ljava/security/PublicKey;";
        reg.registerMethod(std::string(kRsaFactory) + (private_key ? "->generatePrivate" : "->generatePublic") +
            "(Ljava/security/spec/KeySpec;)" + type,
            [private_key, type](InterpreterHost& host, const std::vector<Value>& args,
                                const std::string&, const std::string&) {
                const auto* spec = object(arg(args, 1));
                const auto der = spec ? spec->getField("_rsa_der") : Value();
#ifdef _WIN32
                RsaKeyHandle key;
                if (spec && spec->class_name == (private_key ? kRsaPrivateSpec : kRsaPublicSpec) &&
                    key.import(sval(der), private_key)) {
                    auto* result = host.heap().create<JavaObject>(type);
                    result->setField("_rsa_der", der);
                    return Value::makeObject(result);
                }
#endif
                host.throwException("Ljava/security/spec/InvalidKeySpecException;", "Invalid or unsupported RSA key encoding");
                return Value();
            });
    }


    reg.registerMethod(kCipher, "getInstance", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* obj = host.heap().create<JavaCipher>();
        if (!obj) return Value::makeVoid();
        // arg0 may be class (null) or transformation string depending on call type
        size_t ti = 0;
        if (args.size() > 1 && args[0].type != ValueType::STRING) ti = 1;
        obj->transformation = sval(arg(args, ti));
        return Value::makeObject(obj);
    });
    reg.registerMethod(kCipher + "->getIV()[B", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        const auto* self = dynamic_cast<JavaCipher*>(object(arg(args, 0)));
        if (!self || !self->mode || self->iv_bytes.empty()) return Value::makeObject(nullptr);
        return makeByteArray(host, self->iv_bytes);
    });
    reg.registerMethod(kCipher, "init", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaCipher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        self->mode = 0;
        self->key_bytes.clear();
        self->iv_bytes.clear();
        const int mode = arg(args, 1).asInt();
        const auto transformation = str::toLower(self->transformation);
        if (transformation == "rsa" || transformation.rfind("rsa/", 0) == 0) {
            const auto* key = object(arg(args, 2));
            const char* expected = mode == 1 ? "Ljava/security/PublicKey;" : "Ljava/security/PrivateKey;";
            if ((mode != 1 && mode != 2) || !key || key->class_name != expected ||
                key->getField("_rsa_der").isNull()) {
                host.throwException("Ljava/security/InvalidKeyException;", "RSA requires a public encryption or private decryption key");
                return Value();
            }
            self->key_bytes = sval(key->getField("_rsa_der"));
            self->mode = mode;
            return Value();
        }
        self->mode = mode;
        // arg2: SecretKeySpec or raw string
        auto* keySpec = dynamic_cast<JavaSecretKeySpec*>(
            static_cast<JavaObject*>(arg(args, 2).asObject()));
        self->key_bytes = keySpec ? keySpec->key_bytes : sval(arg(args, 2));
        // arg3: IvParameterSpec (optional)
        if (args.size() > 3) {
            auto* ivSpec = dynamic_cast<JavaIvParameterSpec*>(
                static_cast<JavaObject*>(arg(args, 3).asObject()));
            self->iv_bytes = ivSpec ? ivSpec->iv_bytes : sval(arg(args, 3));
        }
        if (transformation.rfind("aes/cbc/", 0) == 0) {
            if (mode == 1 && args.size() == 3) {
                self->iv_bytes.assign(16, '\0');
                if (!secureRandomBytes(self->iv_bytes)) {
                    self->mode = 0;
                    host.throwException("Ljava/security/ProviderException;", "IV generation failed");
                    return Value();
                }
            }
            if (self->iv_bytes.size() != 16) {
                self->mode = 0;
                host.throwException(args.size() == 3 ? "Ljava/security/InvalidKeyException;" :
                                    "Ljava/security/InvalidAlgorithmParameterException;", "AES CBC needs a 16-byte IV");
            }
        }
        return Value::makeVoid();
    });
    const auto cipherDoFinal = [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaCipher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeObject(nullptr);
        auto input = byteString(arg(args, 1));
        if (args.size() >= 4) {
            const int offset = arg(args, 2).asInt();
            const int length = arg(args, 3).asInt();
            if (offset < 0 || length < 0 ||
                static_cast<size_t>(offset) > input.size() ||
                static_cast<size_t>(length) > input.size() - static_cast<size_t>(offset)) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Cipher input range out of bounds");
                return Value();
            }
            input = input.substr(static_cast<size_t>(offset), static_cast<size_t>(length));
        }
        // Parse transformation e.g. "AES/CBC/PKCS5Padding"
        const auto transformation = str::toLower(self->transformation);
        if (transformation == "rsa" || transformation.rfind("rsa/", 0) == 0) {
            if (transformation != "rsa" && transformation != "rsa/ecb/pkcs1padding" &&
                transformation != "rsa/none/pkcs1padding") {
                host.throwException("Ljavax/crypto/NoSuchPaddingException;", "Unsupported RSA transformation");
                return Value();
            }
            if (self->mode != 1 && self->mode != 2) {
                host.throwException("Ljava/lang/IllegalStateException;", "RSA cipher is not initialized");
                return Value();
            }
#ifdef _WIN32
            const bool decrypt = self->mode == 2;
            RsaKeyHandle key;
            if (key.import(self->key_bytes, decrypt)) {
                DWORD bits = 0, written = 0;
                if (BCryptGetProperty(key.key, BCRYPT_KEY_LENGTH, reinterpret_cast<PUCHAR>(&bits),
                                      sizeof(bits), &written, 0) == 0 && bits >= 88) {
                    const size_t block = (bits + 7) / 8;
                    if (decrypt ? input.size() != block : input.size() > block - 11) {
                        host.throwException("Ljavax/crypto/IllegalBlockSizeException;", "Invalid RSA block length");
                        return Value();
                    }
                    std::string result(block, '\0');
                    auto operation = decrypt ? BCryptDecrypt : BCryptEncrypt;
                    if (operation(key.key, reinterpret_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()),
                                  nullptr, nullptr, 0, reinterpret_cast<PUCHAR>(result.data()),
                                  static_cast<ULONG>(result.size()), &written, BCRYPT_PAD_PKCS1) == 0) {
                        result.resize(written);
                        return makeByteArray(host, result);
                    }
                    if (decrypt) {
                        host.throwException("Ljavax/crypto/BadPaddingException;", "Invalid RSA ciphertext");
                        return Value();
                    }
                }
            }
#endif
            host.throwException("Ljava/security/ProviderException;", "RSA operation failed");
            return Value();
        }
        const bool is_cbc = transformation.find("/cbc/") != std::string::npos;
        const bool padding = transformation.find("/nopadding") == std::string::npos;
        if (!padding && input.size() % 16 != 0) {
            host.throwException("Ljavax/crypto/IllegalBlockSizeException;", "AES requires whole blocks");
            return Value();
        }
        const std::string aes_mode = is_cbc ? "CBC" : "ECB";
        const bool encrypt = (self->mode == 1);
        return makeByteArray(host, runAes(aes_mode, encrypt, input, self->key_bytes, self->iv_bytes, padding));
    };
    reg.registerMethod(kCipher + "->doFinal([B)[B", cipherDoFinal);
    reg.registerMethod(kCipher + "->doFinal([BII)[B", cipherDoFinal);

    reg.registerMethod("Ljava/security/SecureRandom;-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    const auto secureNextInt = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        const bool bounded = args.size() > 1;
        const int32_t bound = bounded ? args[1].asInt() : 0;
        if (bounded && bound <= 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Random.nextInt bound");
            return Value();
        }
        const uint64_t range = uint64_t{1} << 32;
        const uint64_t limit = bounded ? range - range % static_cast<uint32_t>(bound) : range;
        std::string bytes(sizeof(uint32_t), '\0');
        uint32_t bits;
        do {
            if (!secureRandomBytes(bytes)) {
                host.throwException("Ljava/security/ProviderException;", "System random source failed");
                return Value();
            }
            std::memcpy(&bits, bytes.data(), sizeof(bits));
        } while (bits >= limit);
        int32_t signed_bits;
        std::memcpy(&signed_bits, &bits, sizeof(bits));
        return Value::makeInt(bounded ? static_cast<int32_t>(bits % static_cast<uint32_t>(bound)) : signed_bits);
    };
    reg.registerMethod("Ljava/security/SecureRandom;->nextInt()I", secureNextInt);
    reg.registerMethod("Ljava/security/SecureRandom;->nextInt(I)I", secureNextInt);
    reg.registerMethod("Ljava/security/SecureRandom;->nextBytes([B)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = dynamic_cast<JavaArray*>(object(arg(args, 1)));
            if (!array || array->element_type != ValueType::BYTE) {
                host.throwException("Ljava/lang/NullPointerException;", "SecureRandom output array");
                return Value();
            }
            std::string bytes(array->length(), '\0');
            if (!secureRandomBytes(bytes)) {
                host.throwException("Ljava/security/ProviderException;", "System random source failed");
                return Value();
            }
            for (size_t i = 0; i < bytes.size(); ++i) array->set(i, Value::makeInt(static_cast<int8_t>(bytes[i])));
            return Value();
        });

    // ----------------------------------------------------------------
    // java.security.MessageDigest
    //   getInstance(algorithm) → static factory
    //   update(byte[] / String)
    //   digest()               → byte[]
    //   digest(input)          → update+digest in one call
    // ----------------------------------------------------------------
    const std::string kMsgDigest = "Ljava/security/MessageDigest;";
    reg.registerMethod(kMsgDigest + "->isEqual([B[B)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* left = dynamic_cast<JavaArray*>(object(arg(args, 0)));
            const auto* right = dynamic_cast<JavaArray*>(object(arg(args, 1)));
            if (left == right) return Value::makeBool(true);
            if (left == nullptr || right == nullptr) return Value::makeBool(false);
            const auto length = left->length();
            const auto right_length = right->length();
            if (right_length == 0) return Value::makeBool(length == 0);
            size_t difference = length ^ right_length;
            for (size_t index = 0; index < length; ++index) {
                const size_t right_index = index < right_length ? index : 0;
                difference |= static_cast<uint8_t>(left->get(index).asInt()) ^
                              static_cast<uint8_t>(right->get(right_index).asInt());
            }
            return Value::makeBool(difference == 0);
        });

    reg.registerMethod(kMsgDigest, "getInstance", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        size_t ai = 0;
        if (args.size() > 1 && args[0].type != ValueType::STRING) ai = 1;
        std::string algo = sval(arg(args, ai));
        auto* obj = host.heap().create<JavaMessageDigest>(algo);
        if (!obj) return Value::makeVoid();
        return Value::makeObject(obj);
    });
    reg.registerMethod(kMsgDigest + "->update([BII)V", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* digest = dynamic_cast<JavaMessageDigest*>(object(arg(args, 0)));
        std::string bytes;
        if (digest && copyByteSlice(host, args, bytes)) digest->pending.append(bytes);
        return Value::makeVoid();
    });
    reg.registerMethod(kMsgDigest, "update", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaMessageDigest*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        self->pending += byteString(arg(args, 1));
        return Value::makeVoid();
    });
    reg.registerMethod(kMsgDigest + "->reset()V", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        if (auto* digest = dynamic_cast<JavaMessageDigest*>(object(arg(args, 0)))) digest->pending.clear();
        return Value();
    });
    const auto digest = [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaMessageDigest*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeObject(nullptr);
        if (args.size() > 1) self->pending += byteString(arg(args, 1));
        std::string raw;
        const std::string& algo = self->algorithm;
        if (algo == "MD5")        raw = crypto::md5Raw(self->pending);
        else if (algo == "SHA-1") raw = crypto::sha1Raw(self->pending);
        else if (str::toLower(algo) == "sha-512" || str::toLower(algo) == "sha512") {
#ifdef _WIN32
            BCRYPT_ALG_HANDLE algorithm = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            raw.resize(64);
            NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA512_ALGORITHM, nullptr, 0);
            if (status == 0) status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
            if (status == 0 && self->pending.size() > std::numeric_limits<ULONG>::max()) status = -1;
            if (status == 0) {
                status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(self->pending.data()),
                                        static_cast<ULONG>(self->pending.size()), 0);
            }
            if (status == 0) status = BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(raw.data()),
                                                       static_cast<ULONG>(raw.size()), 0);
            if (hash != nullptr) BCryptDestroyHash(hash);
            if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
            if (status != 0) {
                host.throwException("Ljava/security/ProviderException;", "SHA-512 digest failed");
                return Value();
            }
#else
            host.throwException("Ljava/security/NoSuchAlgorithmException;", "SHA-512");
            return Value();
#endif
        }
        else                      raw = crypto::sha256Raw(self->pending);
        self->pending.clear();
        return makeByteArray(host, raw);
    };
    reg.registerMethod(kMsgDigest + "->digest()[B", digest);
    reg.registerMethod(kMsgDigest + "->digest([B)[B", digest);

    // ----------------------------------------------------------------
    // android.util.Base64  (static methods)
    //   decode(String src, int flags) → byte[]
    //   encode(byte[] input, int flags) → byte[]
    //   encodeToString(byte[] input, int flags) → String
    // ----------------------------------------------------------------
    const std::string kBase64 = "Landroid/util/Base64;";

    reg.registerMethod(kBase64, "decode", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto input = byteString(arg(args, 0));
        std::replace(input.begin(), input.end(), '-', '+');
        std::replace(input.begin(), input.end(), '_', '/');
        std::string raw;
        if (!str::base64Decode(input, raw)) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid Base64");
            return Value();
        }
        return makeByteArray(host, raw);
    });
    const auto encodeBase64 = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string& method) {
        std::string encoded = str::base64Encode(byteString(arg(args, 0)));
        const int flags = arg(args, 1).asInt();
        if (flags & 1) {
            while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
        }
        if (flags & 8) {
            std::replace(encoded.begin(), encoded.end(), '+', '-');
            std::replace(encoded.begin(), encoded.end(), '/', '_');
        } else if (!(flags & 2)) {
            const std::string newline = flags & 4 ? "\r\n" : "\n";
            for (size_t i = 76; i < encoded.size(); i += 76 + newline.size()) encoded.insert(i, newline);
            if (flags & 4) encoded += newline;
        }
        return method == "encode" ? makeByteArray(host, encoded) : Value::makeString(encoded);
    };
    reg.registerMethod(kBase64, "encode", encodeBase64);
    reg.registerMethod(kBase64, "encodeToString", encodeBase64);

    reg.registerMethod("Ljava/util/Base64;->getEncoder()Ljava/util/Base64$Encoder;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject("Ljava/util/Base64$Encoder;"));
        });
    reg.registerMethod("Ljava/util/Base64;->getDecoder()Ljava/util/Base64$Decoder;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject("Ljava/util/Base64$Decoder;"));
        });
    reg.registerMethod("Ljava/util/Base64$Encoder;->encodeToString([B)Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* bytes = dynamic_cast<JavaArray*>(object(arg(args, 1)));
            if (!bytes) {
                host.throwException("Ljava/lang/NullPointerException;", "Base64 input bytes");
                return Value();
            }
            std::string input;
            input.reserve(bytes->length());
            input.assign(bytes->bytes.begin(), bytes->bytes.end());
            return Value::makeString(str::base64Encode(input));
        });
    reg.registerMethod("Ljava/util/Base64$Decoder;->decode(Ljava/lang/String;)[B",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& input = arg(args, 1);
            if (input.isNull() || (input.type == ValueType::INT && !input.asInt())) {
                host.throwException("Ljava/lang/NullPointerException;", "Base64 input text");
                return Value();
            }
            const auto encoded = sval(input);
            const auto end = encoded.find('=');
            const auto size = end == std::string::npos ? encoded.size() : end;
            std::string bytes;
            if (size % 4 == 1 || encoded.find_first_not_of(
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != std::string::npos ||
                (end != std::string::npos && (encoded.size() % 4 != 0 || encoded.size() - end > 2 ||
                     encoded.find_first_not_of('=', end) != std::string::npos)) ||
                !str::base64Decode(encoded, bytes)) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid Base64 input");
                return Value();
            }
            auto* output = host.newArray(ValueType::BYTE, bytes.size());
            output->class_name = "[B";
            for (size_t i = 0; i < bytes.size(); ++i) output->bytes[i] = static_cast<int8_t>(bytes[i]);
            return Value::makeArray(output);
        });

    // ----------------------------------------------------------------
    // java.net.URLEncoder / URLDecoder  (static)
    // ----------------------------------------------------------------
    const std::string kURLEncoder = "Ljava/net/URLEncoder;";
    const std::string kURLDecoder = "Ljava/net/URLDecoder;";

    const auto formCodec = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string& method) {
        const auto& value = arg(args, 0);
        if (value.isNull() || value.type == ValueType::VOID ||
            (value.type == ValueType::INT && value.asInt() == 0)) {
            host.throwException("Ljava/lang/NullPointerException;", "Form codec input");
            return Value();
        }
        const auto input = sval(value);
        if (method == "encode") {
            auto encoded = str::replaceAll(str::urlEncode(input), "~", "%7E");
            encoded = str::replaceAll(encoded, "%20", "+");
            return Value::makeString(str::replaceAll(encoded, "%2A", "*"));
        }
        for (size_t pos = input.find('%'); pos != std::string::npos; pos = input.find('%', pos + 3)) {
            if (input.size() - pos < 3 || !std::isxdigit(static_cast<unsigned char>(input[pos + 1])) ||
                !std::isxdigit(static_cast<unsigned char>(input[pos + 2]))) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Incomplete or invalid form escape");
                return Value();
            }
        }
        return Value::makeString(str::urlDecode(input));
    };
    reg.registerMethod(kURLEncoder, "encode", formCodec);
    reg.registerMethod(kURLDecoder, "decode", formCodec);

    // ----------------------------------------------------------------
    // java.net.URL
    //   new URL(String)
    //   openStream() → buffered HTTP response stream
    //   toString() / toExternalForm()
    // ----------------------------------------------------------------
    const std::string kURL = "Ljava/net/URL;";
    const std::string uri = "Ljava/net/URI;";

    const auto urlComponent = [uri](InterpreterHost&, const std::vector<Value>& args,
                                    const std::string& owner, const std::string& method) {
        const auto url = javaStringOf(object(arg(args, 0))->getField("_url"));
        const auto colon = url.find(':');
        const auto separator = url.find_first_of("/?#");
        const bool absolute = colon != std::string::npos && (separator == std::string::npos || colon < separator);
        const auto missing = owner == uri ? Value::makeObject(nullptr) : Value::makeString("");
        const auto absent = method == "getPort" ? Value::makeInt(-1) : missing;
        if (method == "getProtocol" || method == "getScheme") {
            if (!absolute) return missing;
            const auto scheme = url.substr(0, colon);
            return Value::makeString(method == "getProtocol" ? str::toLower(scheme) : scheme);
        }
        const auto authority_start = absolute ? colon + 1 : 0;
        if (url.compare(authority_start, 2, "//") != 0) return absent;
        const auto start = authority_start + 2;
        const auto end = url.find_first_of("/?#", start);
        auto authority = url.substr(start, end == std::string::npos ? end : end - start);
        const auto user = authority.rfind('@');
        const auto host_start = user == std::string::npos ? 0 : user + 1;
        const auto bracket = authority.find(']', host_start);
        const auto port = authority.find(':', bracket == std::string::npos ? host_start : bracket + 1);
        const auto host = authority.substr(host_start, port == std::string::npos ? port : port - host_start);
        int port_number = -1;
        if ((owner == uri || method == "getPort") && port != std::string::npos && port + 1 < authority.size()) {
            const char* port_end = authority.data() + authority.size();
            const char* digits = authority.data() + port + 1;
            const auto result = std::from_chars(digits, port_end, port_number);
            if (*digits == '-' || result.ec != std::errc{} || result.ptr != port_end) return absent;
        }
        if (host.empty()) return absent;
        if (method == "getPort") return Value::makeInt(port_number);
        if (method == "getRawUserInfo" || method == "getUserInfo") {
            if (user == std::string::npos) return missing;
            const auto info = authority.substr(0, user);
            if (method == "getRawUserInfo") return Value::makeString(info);
            // URI decoding preserves literal plus signs, unlike form decoding.
            return Value::makeString(str::urlDecode(str::replaceAll(info, "+", "%2B")));
        }
        return host.empty() ? missing : Value::makeString(host);
    };
    reg.registerMethod(kURL, "getProtocol", urlComponent);
    reg.registerMethod(kURL, "getHost", urlComponent);
    reg.registerMethod(kURL + "->getPort()I", urlComponent);
    // URL accessors preserve percent escapes and '+' literally, including in the query.
    for (const std::string method : {"getPath", "getFile", "getQuery", "getRef"}) {
        reg.registerMethod(kURL + "->" + method + "()Ljava/lang/String;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto url = sval(object(arg(args, 0))->getField("_url"));
                const auto fragment = url.find('#');
                if (name == "getRef") return fragment == url.npos ? Value::makeObject(nullptr)
                                                                  : Value::makeString(url.substr(fragment + 1));
                const auto end = std::min(fragment, url.size());
                const auto query = std::min(url.find('?'), end);
                if (name == "getQuery") return query == end ? Value::makeObject(nullptr)
                                                            : Value::makeString(url.substr(query + 1, end - query - 1));
                const auto scheme = url.find_first_of(":/?#");
                size_t start = scheme != url.npos && url[scheme] == ':' ? scheme + 1 : 0;
                if (url.compare(start, 2, "//") == 0) start = std::min(url.find('/', start + 2), query);
                return Value::makeString(url.substr(start, (name == "getFile" ? end : query) - start));
            });
    }
    reg.registerMethod(uri + "->getScheme()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getHost()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getPort()I", urlComponent);
    reg.registerMethod(uri + "->getUserInfo()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getRawUserInfo()Ljava/lang/String;", urlComponent);
    // getAuthority()：userinfo@host:port（原样，含端口）；非层级 URI 返回 null。
    reg.registerMethod(uri + "->getAuthority()Ljava/lang/String;",
        [uri](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto url = sval(object(arg(args, 0))->getField("_url"));
            const auto colon = url.find(':');
            const auto separator = url.find_first_of("/?#");
            const bool absolute = colon != std::string::npos &&
                                  (separator == std::string::npos || colon < separator);
            const auto authority_start = absolute ? colon + 1 : 0;
            if (url.compare(authority_start, 2, "//") != 0) return Value::makeObject(nullptr);
            const auto start = authority_start + 2;
            const auto end = url.find_first_of("/?#", start);
            const auto authority = url.substr(start, end == std::string::npos ? end : end - start);
            return authority.empty() ? Value::makeObject(nullptr) : Value::makeString(authority);
        });
    reg.registerMethod(uri + "->getRawAuthority()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto url = sval(object(arg(args, 0))->getField("_url"));
            const auto colon = url.find(':');
            const auto separator = url.find_first_of("/?#");
            const bool absolute = colon != std::string::npos &&
                                  (separator == std::string::npos || colon < separator);
            const auto authority_start = absolute ? colon + 1 : 0;
            if (url.compare(authority_start, 2, "//") != 0) return Value::makeObject(nullptr);
            const auto start = authority_start + 2;
            const auto end = url.find_first_of("/?#", start);
            const auto authority = url.substr(start, end == std::string::npos ? end : end - start);
            return authority.empty() ? Value::makeObject(nullptr) : Value::makeString(authority);
        });
    // getPath() / getRawPath() / getQuery() / getFragment() / getRawFragment()。
    for (const std::string method : {"getPath", "getRawPath", "getQuery", "getFragment"}) {
        reg.registerMethod(uri + "->" + method + "()Ljava/lang/String;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto url = sval(object(arg(args, 0))->getField("_url"));
                const auto fragment = url.find('#');
                const auto query = url.find('?');
                const auto colon = url.find(':');
                const auto separator = url.find_first_of("/?#");
                const bool absolute = colon != std::string::npos &&
                                      (separator == std::string::npos || colon < separator);
                const auto authority_start = absolute ? colon + 1 : 0;
                const bool hierarchical = url.compare(authority_start, 2, "//") == 0;
                const auto path_begin = hierarchical ? url.find_first_of("/?#", authority_start + 2) : 0;
                const auto path_end = std::min(
                    std::min(query == std::string::npos ? url.size() : query,
                             fragment == std::string::npos ? url.size() : fragment),
                    url.size());
                if (name == "getQuery") {
                    if (query == std::string::npos || query > path_end) return Value::makeObject(nullptr);
                    const auto end = fragment == std::string::npos ? url.size() : fragment;
                    return Value::makeString(url.substr(query + 1, end - query - 1));
                }
                if (name == "getFragment") {
                    if (fragment == std::string::npos) return Value::makeObject(nullptr);
                    return Value::makeString(str::urlDecode(url.substr(fragment + 1)));
                }
                if (path_begin == std::string::npos || path_begin >= path_end) return Value::makeString("");
                if (url[path_begin] != '/' && !hierarchical) return Value::makeString("");
                const auto path = url.substr(path_begin, path_end - path_begin);
                if (name == "getRawPath") return Value::makeString(path);
                return Value::makeString(str::urlDecode(path));
            });
    }
    for (const std::string method : {"getRawQuery", "getRawFragment"}) {
        reg.registerMethod(uri + "->" + method + "()Ljava/lang/String;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto url = sval(object(arg(args, 0))->getField("_url"));
                const auto fragment = url.find('#');
                if (name == "getRawFragment") {
                    return fragment == std::string::npos ? Value::makeObject(nullptr) :
                        Value::makeString(url.substr(fragment + 1));
                }
                const auto query = url.find('?');
                if (query == std::string::npos || query > fragment) return Value::makeObject(nullptr);
                const auto colon = url.find(':');
                if (colon != std::string::npos && colon < url.find_first_of("/?#") &&
                    url[colon + 1] != '/') return Value::makeObject(nullptr);
                return Value::makeString(url.substr(query + 1,
                    fragment == std::string::npos ? fragment : fragment - query - 1));
            });
    }
    const auto parse_uri = [uri](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string& method) {
        const bool factory = method == "create";
        const auto& input = arg(args, factory ? 0 : 1);
        if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
            host.throwException("Ljava/lang/NullPointerException;", "URI input");
            return Value();
        }
        const auto url = sval(input);
        for (size_t index = 0; index < url.size(); ++index) {
            const auto ch = static_cast<unsigned char>(url[index]);
            if (ch <= ' ' || ch == 0x7f ||
                (ch == '%' && (index + 2 >= url.size() || !std::isxdigit(static_cast<unsigned char>(url[index + 1])) ||
                                !std::isxdigit(static_cast<unsigned char>(url[index + 2]))))) {
                host.throwException(factory ? "Ljava/lang/IllegalArgumentException;" :
                    "Ljava/net/URISyntaxException;", "Invalid URI");
                return Value();
            }
        }
        auto* target = factory ? host.newObject(uri) : object(arg(args, 0));
        target->setField("_url", input);
        return factory ? Value::makeObject(target) : Value();
    };
    reg.registerMethod(uri + "-><init>(Ljava/lang/String;)V", parse_uri);
    reg.registerMethod(uri + "->create(Ljava/lang/String;)" + uri, parse_uri);
    const auto resolve_uri = [uri, parse_uri](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        const Value reference = arg(args, 1).type == ValueType::STRING ||
            dynamic_cast<JavaString*>(object(arg(args, 1)))
            ? parse_uri(host, {arg(args, 1)}, uri, "create") : arg(args, 1);
        if (host.callFailed()) return Value();
        const auto* ref_object = object(reference);
        if (!ref_object) {
            host.throwException("Ljava/lang/NullPointerException;", "URI reference");
            return Value();
        }
        const auto base = sval(object(arg(args, 0))->getField("_url"));
        const auto ref = sval(ref_object->getField("_url"));
        const auto scheme_end = [](std::string_view value) {
            const auto colon = value.find(':');
            return colon < value.find_first_of("/?#") ? colon : std::string_view::npos;
        };
        const auto scheme = scheme_end(base);
        const auto offset = scheme == std::string::npos ? 0 : scheme + 1;
        if (scheme_end(ref) != std::string::npos ||
            (offset && (offset == base.size() || base[offset] != '/'))) return reference;
        const auto authority_end = base.compare(offset, 2, "//") == 0
            ? std::min(base.size(), base.find_first_of("/?#", offset + 2)) : offset;
        std::string resolved;
        if (ref.compare(0, 2, "//") == 0) resolved = base.substr(0, offset) + ref;
        else if (!ref.empty() && ref.front() == '#') resolved = base.substr(0, base.find('#')) + ref;
        else if (!ref.empty() && ref.front() == '/') resolved = base.substr(0, authority_end) + ref;
        else {
            const auto end = base.find_first_of("?#", authority_end);
            const auto path = base.substr(authority_end, end - authority_end);
            const auto last = path.rfind('/');
            std::string merged = base.compare(offset, 2, "//") == 0 && path.empty() ? "/" :
                path.substr(0, last == std::string::npos ? 0 : last + 1);
            const auto suffix = ref.find_first_of("?#");
            merged += ref.substr(0, suffix);
            const bool rooted = !merged.empty() && merged.front() == '/';
            bool trailing = !merged.empty() && merged.back() == '/';
            std::vector<std::string> segments;
            for (size_t start = 0; start < merged.size();) {
                const auto slash = merged.find('/', start);
                auto segment = merged.substr(start, slash - start);
                if (segment == ".." && !segments.empty() && segments.back() != "..") {
                    segments.pop_back();
                    trailing = trailing || slash == std::string::npos;
                } else if (segment == ".") trailing = trailing || slash == std::string::npos;
                else if (!segment.empty()) segments.push_back(std::move(segment));
                if (slash == std::string::npos) break;
                start = slash + 1;
            }
            std::string normalized = rooted ? "/" : "";
            for (size_t i = 0; i < segments.size(); ++i) {
                if (i) normalized += '/';
                normalized += segments[i];
            }
            if (trailing && !normalized.empty() && normalized.back() != '/') normalized += '/';
            if (!offset && !rooted && !segments.empty() && segments.front().find(':') != std::string::npos) {
                normalized.insert(0, "./");
            }
            resolved = base.substr(0, authority_end) + normalized;
            if (suffix != std::string::npos) resolved += ref.substr(suffix);
        }
        return parse_uri(host, {Value::makeString(resolved)}, uri, "create");
    };
    reg.registerMethod(uri + "->resolve(Ljava/lang/String;)" + uri, resolve_uri);
    reg.registerMethod(uri + "->resolve(" + uri + ")" + uri, resolve_uri);
    reg.registerMethod(uri + "->toString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("_url");
        });

    const std::string android_uri = "Landroid/net/Uri;";
    reg.registerMethod(android_uri + "->parse(Ljava/lang/String;)Landroid/net/Uri;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string& owner, const std::string&) {
            const auto& input = arg(args, 0);
            if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "Uri input");
                return Value();
            }
            auto* result = host.newObject(owner);
            result->setField("_url", input);
            return Value::makeObject(result);
        });
    reg.registerMethod(android_uri + "->toString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("_url");
        });

    // ---- android.net.Uri$Builder (generic; Builder accumulates, build() emits _url) ----
    const std::string uri_builder = "Landroid/net/Uri$Builder;";
    reg.registerMethod(uri_builder + "-><init>()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* o = object(arg(args, 0));
            for (const char* k : {"_scheme", "_authority", "_path", "_query", "_fragment"})
                o->setField(k, Value());
            return Value();
        });
    for (const auto& spec : std::vector<std::pair<std::string, std::string>>{
             {"scheme", "_scheme"}, {"authority", "_authority"}, {"encodedAuthority", "_authority"},
             {"path", "_path"}, {"encodedPath", "_path"}, {"query", "_query"},
             {"encodedQuery", "_query"}, {"fragment", "_fragment"}}) {
        const std::string field = spec.second;
        reg.registerMethod(uri_builder + "->" + spec.first +
                               "(Ljava/lang/String;)" + uri_builder,
            [field](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* o = object(arg(args, 0));
                o->setField(field.c_str(), arg(args, 1));
                return Value::makeObject(o);
            });
    }
    const auto builder_join_path = [](InterpreterHost&, const std::vector<Value>& args,
                                      const std::string&, const std::string&) {
        auto* o = object(arg(args, 0));
        const auto cur = o->getField("_path");
        std::string p = cur.isNull() ? std::string() : sval(cur);
        const auto add = sval(arg(args, 1));
        if (!p.empty() && p.back() != '/') p += '/';
        p += add;
        o->setField("_path", Value::makeString(p));
        return Value::makeObject(o);
    };
    reg.registerMethod(uri_builder + "->appendPath(Ljava/lang/String;)" + uri_builder, builder_join_path);
    reg.registerMethod(uri_builder + "->appendEncodedPath(Ljava/lang/String;)" + uri_builder, builder_join_path);
    reg.registerMethod(uri_builder + "->appendQueryParameter(Ljava/lang/String;Ljava/lang/String;)" + uri_builder,
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* o = object(arg(args, 0));
            const auto cur = o->getField("_query");
            std::string q = cur.isNull() ? std::string() : sval(cur);
            if (!q.empty()) q += '&';
            q += androidUriEncode(sval(arg(args, 1))) + "=" + androidUriEncode(sval(arg(args, 2)));
            o->setField("_query", Value::makeString(q));
            return Value::makeObject(o);
        });
    const auto builder_to_url = [](JavaObject* o) {
        const auto f = [&](const char* k) {
            const auto v = o->getField(k);
            return v.isNull() ? std::string() : sval(v);
        };
        const auto scheme = f("_scheme"), auth = f("_authority"), path = f("_path");
        const auto q = f("_query"), frag = f("_fragment");
        std::string url;
        if (!scheme.empty()) url += scheme + ":";
        if (!auth.empty()) url += "//" + auth;
        if (!path.empty()) {
            if (path.front() != '/') url += '/';
            url += path;
        }
        if (!q.empty()) url += "?" + q;
        if (!frag.empty()) url += "#" + frag;
        return url;
    };
    reg.registerMethod(uri_builder + "->build()" + android_uri,
        [builder_to_url](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* u = host.newObject("Landroid/net/Uri;");
            u->setField("_url", Value::makeString(builder_to_url(object(arg(args, 0)))));
            return Value::makeObject(u);
        });
    reg.registerMethod(uri_builder + "->toString()Ljava/lang/String;",
        [builder_to_url](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeString(builder_to_url(object(arg(args, 0))));
        });

    // ---- android.net.Uri accessors (from the _url representation) ----
    struct UriParts {
      std::string scheme, authority, path, query, fragment;
    };
    const auto uri_parts = [](const std::string& u) {
      UriParts r;
      const auto hash = u.find('#');
      const std::string main = hash == std::string::npos ? u : u.substr(0, hash);
      if (hash != std::string::npos) r.fragment = u.substr(hash + 1);
      const auto q = main.find('?');
      const std::string hier = q == std::string::npos ? main : main.substr(0, q);
      if (q != std::string::npos) r.query = main.substr(q + 1);
      const auto colon = hier.find(':');
      if (colon != std::string::npos) r.scheme = hier.substr(0, colon);
      const auto slash = hier.find("//");
      std::string rest = hier;
      if (slash != std::string::npos) {
        const auto a0 = slash + 2;
        const auto a1 = hier.find_first_of("/?#", a0);
        r.authority = hier.substr(a0, a1 == std::string::npos ? std::string::npos : a1 - a0);
        rest = a1 == std::string::npos ? std::string() : hier.substr(a1);
      } else if (colon != std::string::npos) {
        rest = hier.substr(colon + 1);
      }
      r.path = rest;
      return r;
    };
    const auto field_url = [](const std::vector<Value>& args) {
      return sval(object(arg(args, 0))->getField("_url"));
    };
    const auto str_of = [](const std::string& s) { return Value::makeString(s); };
    for (const auto& spec : std::vector<std::pair<std::string, std::string>>{
             {"getScheme", "scheme"}, {"getAuthority", "authority"},
             {"getEncodedAuthority", "authority"}, {"getPath", "path"},
             {"getEncodedPath", "path"}, {"getQuery", "query"},
             {"getEncodedQuery", "query"}, {"getFragment", "fragment"},
             {"getEncodedFragment", "fragment"}}) {
      const std::string which = spec.second;
      reg.registerMethod(android_uri + "->" + spec.first + "()Ljava/lang/String;",
          [uri_parts, field_url, str_of, which](InterpreterHost&, const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
            const auto parts = uri_parts(field_url(args));
            const std::string& v = which == "scheme"      ? parts.scheme
                                   : which == "authority" ? parts.authority
                                   : which == "path"      ? parts.path
                                   : which == "query"     ? parts.query
                                                          : parts.fragment;
            return v.empty() ? Value::makeObject(nullptr) : str_of(v);
          });
    }
    reg.registerMethod(android_uri + "->getUserInfo()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto u = sval(object(arg(args, 0))->getField("_url"));
            const auto scheme = u.find("://");
            if (scheme == std::string::npos) return Value::makeObject(nullptr);
            const auto a0 = scheme + 3;
            const auto a1 = u.find_first_of("/?#", a0);
            const auto authority = u.substr(a0, a1 == std::string::npos ? std::string::npos : a1 - a0);
            const auto at = authority.find('@');
            if (at == std::string::npos) return Value::makeObject(nullptr);
            return Value::makeString(authority.substr(0, at));
        });
    reg.registerMethod(android_uri + "->getPort()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto u = sval(object(arg(args, 0))->getField("_url"));
            const auto scheme = u.find("://");
            if (scheme == std::string::npos) return Value::makeInt(-1);
            const auto a0 = scheme + 3;
            const auto a1 = u.find_first_of("/?#", a0);
            const auto authority = u.substr(a0, a1 == std::string::npos ? std::string::npos : a1 - a0);
            const auto at = authority.rfind('@');
            const auto hostpart = at == std::string::npos ? authority : authority.substr(at + 1);
            const auto colon = hostpart.rfind(':');
            if (colon == std::string::npos) return Value::makeInt(-1);
            const auto port = hostpart.substr(colon + 1);
            if (port.empty() || port.find_first_not_of("0123456789") != std::string::npos)
                return Value::makeInt(-1);
            return Value::makeInt(std::stoi(port));
        });
    reg.registerMethod(android_uri + "->getLastPathSegment()Ljava/lang/String;",
        [uri_parts, field_url](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
            const auto parts = uri_parts(field_url(args));
            auto path = parts.path;
            while (!path.empty() && path.back() == '/') path.pop_back();
            const auto slash = path.rfind('/');
            const auto seg = slash == std::string::npos ? path : path.substr(slash + 1);
            return seg.empty() ? Value::makeObject(nullptr) : Value::makeString(seg);
        });
    reg.registerMethod(android_uri + "->getQueryParameter(Ljava/lang/String;)Ljava/lang/String;",
        [uri_parts, field_url](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
            const auto key = sval(arg(args, 1));
            const auto parts = uri_parts(field_url(args));
            size_t pos = 0;
            while (pos <= parts.query.size()) {
                const auto end = parts.query.find('&', pos);
                const auto item = parts.query.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                const auto eq = item.find('=');
                if ((eq == std::string::npos ? item : item.substr(0, eq)) == key)
                    return Value::makeString(eq == std::string::npos ? std::string() : item.substr(eq + 1));
                if (end == std::string::npos) break;
                pos = end + 1;
            }
            return Value::makeObject(nullptr);
        });
    for (const auto& spec : std::vector<std::pair<std::string, bool>>{
             {"isAbsolute", true}, {"isRelative", false}}) {
      const bool want_scheme = spec.second;
      reg.registerMethod(android_uri + "->" + spec.first + "()Z",
          [uri_parts, field_url, want_scheme](InterpreterHost&, const std::vector<Value>& args,
                                              const std::string&, const std::string&) {
            const bool has = !uri_parts(field_url(args)).scheme.empty();
            return Value::makeBool(has == want_scheme);
          });
    }
    reg.registerMethod(android_uri + "->getHost()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto input = sval(object(arg(args, 0))->getField("_url"));
            const auto colon = input.find(':');
            const auto start = colon < input.find_first_of("/?#") ? colon + 1 : size_t{0};
            if (input.compare(start, 2, "//") != 0) return Value::makeObject(nullptr);

            const auto authority_begin = start + 2;
            const auto authority_end = input.find_first_of("/\\?#", authority_begin);
            const std::string_view authority(input.data() + authority_begin,
                std::min(authority_end, input.size()) - authority_begin);
            const auto at = authority.rfind('@');
            auto host = authority.substr(at == std::string_view::npos ? 0 : at + 1);
            const auto port = host.rfind(':');
            if (port != std::string_view::npos && host.find_first_not_of("0123456789", port + 1) == std::string_view::npos) {
                host = host.substr(0, port);
            }
            return Value::makeString(str::urlDecode(str::replaceAll(std::string(host), "+", "%2B")));
        });
    reg.registerMethod(android_uri + "->getQueryParameter(Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto input = sval(object(arg(args, 0))->getField("_url"));
            const auto colon = input.find(':');
            if (colon != std::string::npos && colon < input.find_first_of("/?#") &&
                (colon + 1 == input.size() || input[colon + 1] != '/')) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "URI is not hierarchical");
                return Value();
            }
            const auto& key = arg(args, 1);
            if (key.isNull() || (key.type == ValueType::INT && key.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "key");
                return Value();
            }
            const auto question = input.find('?');
            const auto fragment = input.find('#');
            if (question == std::string::npos || question > fragment) return Value::makeObject(nullptr);

            const auto encoded_key = androidUriEncode(sval(key));
            const auto end = std::min(fragment, input.size());
            const std::string_view query(input.data() + question + 1, end - question - 1);
            size_t start = 0;
            for (;;) {
                const auto ampersand = query.find('&', start);
                const auto field = query.substr(start, ampersand == std::string_view::npos
                    ? ampersand : ampersand - start);
                const auto equals = field.find('=');
                if (field.substr(0, equals) == encoded_key) {
                    if (equals == std::string_view::npos) return Value::makeString({});
                    return Value::makeString(str::urlDecode(std::string(field.substr(equals + 1))));
                }
                if (ampersand == std::string_view::npos) break;
                start = ampersand + 1;
            }
            return Value::makeObject(nullptr);
        });
    const auto uriPath = [](InterpreterHost&, const std::vector<Value>& args,
                            const std::string&, const std::string& name) {
        const auto input = sval(object(arg(args, 0))->getField("_url"));
        const auto colon = input.find(':');
        const auto delimiter = input.find_first_of("/?#");
        const bool absolute = colon != std::string::npos && colon < delimiter;
        auto begin = absolute ? colon + 1 : size_t{0};
        if (absolute && (begin == input.size() || input[begin] != '/')) {
            return Value::makeObject(nullptr);
        }
        if (input.compare(begin, 2, "//") == 0) begin = input.find_first_of("/?#", begin + 2);
        std::string path;
        if (begin != std::string::npos) {
            const auto end = input.find_first_of("?#", begin);
            path = input.substr(begin, end == std::string::npos ? end : end - begin);
        }
        if (name == "getEncodedPath" || name == "getRawPath") return Value::makeString(path);
        if (name == "getLastPathSegment") {
            const auto end = path.find_last_not_of('/');
            if (end == std::string::npos) return Value::makeObject(nullptr);
            const auto start = path.rfind('/', end) + 1;
            path = path.substr(start, end - start + 1);
        }
        return Value::makeString(str::urlDecode(str::replaceAll(path, "+", "%2B")));
    };
    for (const std::string method : {"getPath", "getRawPath"}) {
        reg.registerMethod(uri + "->" + method + "()Ljava/lang/String;", uriPath);
    }
    for (const std::string method : {"getEncodedPath", "getPath", "getLastPathSegment"}) {
        reg.registerMethod(android_uri + "->" + method + "()Ljava/lang/String;", uriPath);
    }
    // All three Uri helpers are static. DEX const/4 0 is also a null reference.
    const auto uri_codec = [](InterpreterHost&, const std::vector<Value>& args,
                              const std::string&, const std::string& name) {
        const auto absent = [](const Value& v) { return v.isNull() || (v.type == ValueType::INT && v.asInt() == 0); };
        if (args.empty() || absent(args[0])) return Value::makeObject(nullptr);
        const auto input = sval(args[0]);
        if (name == "decode") return Value::makeString(str::urlDecode(str::replaceAll(input, "+", "%2B")));
        const auto allow = args.size() > 1 && !absent(args[1]) ? sval(args[1]) : std::string();
        return Value::makeString(androidUriEncode(input, allow));
    };
    reg.registerMethod(android_uri + "->encode(Ljava/lang/String;)Ljava/lang/String;", uri_codec);
    reg.registerMethod(android_uri + "->encode(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", uri_codec);
    reg.registerMethod(android_uri + "->decode(Ljava/lang/String;)Ljava/lang/String;", uri_codec);
    reg.registerMethod(kURL, "<init>", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaObject*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        self->setField("_url", arg(args, 1));
        return Value::makeVoid();
    });
    const std::string url_connection = "Ljava/net/URLConnection;";
    const std::string http_connection = "Ljava/net/HttpURLConnection;";
    const auto openConnection = [http_connection](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            std::string endpoint;
            if (args.size() > 1) {
                const auto* proxy = object(args[1]);
                if (!proxy) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Null proxy");
                    return Value();
                }
                const auto* type = object(proxy->getField("type"));
                const auto kind = type ? sval(type->getField("name")) : std::string();
                if (kind == "HTTP") {
                    const auto* address = object(proxy->getField("address"));
                    const auto hostname = address ? sval(address->getField("hostname")) : std::string();
                    const int port = address ? address->getField("port").asInt() : 0;
                    if (hostname.empty() || port <= 0 || port > 65535 ||
                        hostname.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_:") != hostname.npos) {
                        host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid HTTP proxy address");
                        return Value();
                    }
                    endpoint = (hostname.find(':') == hostname.npos ? hostname : "[" + hostname + "]") + ":" + std::to_string(port);
                } else if (kind != "DIRECT") {
                    host.throwException("Ljava/lang/UnsupportedOperationException;", kind == "SOCKS" ?
                                        "SOCKS proxy not supported by WinHTTP" : "Unknown proxy type");
                    return Value();
                }
            }
            const auto url = javaStringOf(object(arg(args, 0))->getField("_url"));
            const auto scheme = str::toLower(url.substr(0, url.find(':')));
            if ((scheme != "http" && scheme != "https") || url.find('\0') != std::string::npos) {
                host.throwException("Ljava/net/MalformedURLException;", "Expected an HTTP or HTTPS URL");
                return Value();
            }
            auto* connection = host.newObject(http_connection);
            connection->setField("url", Value::makeString(url));
            connection->setField("headers", Value::makeObject(host.newMap()));
            if (!endpoint.empty()) connection->setField("httpProxy", Value::makeString(endpoint));
            else if (args.size() > 1) connection->setField("direct", Value::makeBool(true));
            return Value::makeObject(connection);
        };
    reg.registerMethod(kURL + "->openConnection()" + url_connection, openConnection);
    reg.registerMethod(kURL + "->openConnection(Ljava/net/Proxy;)" + url_connection, openConnection);
    const auto connect = [](InterpreterHost& host, JavaObject& connection) {
        if (connection.hasField("status")) return true;
        HttpRequest request(sval(connection.getField("url")));
        if (connection.getField("direct").asBool()) request.useDirectConnection();
        if (connection.hasField("httpProxy")) {
            request.setProxy(sval(connection.getField("httpProxy")));
            request.disableTransportCookies();
        }
        const auto verb = sval(connection.getField("setRequestMethod"));
        const auto* stream = object(connection.getField("output"));
        if (verb == "HEAD") request.setMethod(HttpMethod::HEAD);
        if (verb == "POST" || stream) {
            std::string body;
            if (stream) {
                if (const auto* bytes = dynamic_cast<JavaArray*>(object(stream->getField("buf")))) {
                    body.reserve(bytes->length());
                    body.assign(bytes->bytes.begin(), bytes->bytes.end());
                }
            }
            request.setMethod(HttpMethod::POST).setBody(body, "");
        }
        if (const auto* headers = dynamic_cast<JavaMap*>(object(connection.getField("headers")))) {
            for (const auto& [key, header] : headers->entries) request.addHeader(key, sval(header));
            if (request.method() == HttpMethod::POST && !headers->containsKey("content-type"))
                request.addHeader("Content-Type", "application/x-www-form-urlencoded");
        }
        request.setPhaseLimits({connection.getField("setConnectTimeout").asInt(), 0,
                                connection.getField("setReadTimeout").asInt()});
        if (connection.hasField("setInstanceFollowRedirects"))
            request.setFollowRedirects(connection.getField("setInstanceFollowRedirects").asBool());
        HttpClient client;
        HttpResponse response;
        host.runBlockingIo([&] { response = client.perform(request); }, true);
        TVBOX_LOGD(kTag, "HttpURLConnection: HTTP status=%ld bytes=%zu", response.statusCode(), response.body().size());
        host.recordHttpStatus(response.statusCode());
        const char* wire_diagnostic = std::getenv("TVBOX_DIAG_HTTP_WIRE");
        if (wire_diagnostic != nullptr && std::strcmp(wire_diagnostic, "1") == 0) {
            const std::string& body = request.body();
            TVBOX_LOGD(kTag,
                       "HTTP wire class=URLConnection endpoint=%s method=%s headers=%s header_fingerprints=%s "
                       "request_bytes=%zu request_sha256=%s status=%ld response_bytes=%zu response_sha256=%s "
                       "response_shape=%s response_meta=%s",
                       httpEndpointForLog(request.url()).c_str(),
                       request.method() == HttpMethod::POST ? "POST" : request.method() == HttpMethod::HEAD ? "HEAD" : "GET",
                       httpHeaderNamesForLog(request).c_str(), httpHeaderFingerprintsForLog(request).c_str(),
                       body.size(), crypto::sha256Hex(body).c_str(), response.statusCode(), response.body().size(),
                       crypto::sha256Hex(response.body()).c_str(), jsonShapeForLog(response.body()).c_str(),
                       jsonStatusForLog(response.body()).c_str());
        }
        if (response.hasError() || response.statusCode() == 0) {
            host.throwException(httpException(response), "HTTP connection failed");
            return false;
        }
        connection.setField("status", Value::makeInt(static_cast<int>(response.statusCode())));
        connection.setField("input", makeBufferedInputStream(host, std::move(response.body())));
        int content_length = -1;
        const auto& length = response.header("Content-Length");
        if (std::from_chars(length.data(), length.data() + length.size(), content_length).ec != std::errc{})
            content_length = -1;
        connection.setField("length", Value::makeInt(content_length));
        return true;
    };
    for (const auto& owner : {url_connection, http_connection}) {
        for (const std::string method : {"setDoInput", "setDoOutput", "setConnectTimeout", "setReadTimeout",
                                        "setInstanceFollowRedirects", "setRequestMethod"}) {
            reg.registerMethod(owner, method,
                [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                    auto* connection = object(arg(args, 0));
                    if (!connection) return Value();
                    if (connection->hasField("status")) {
                        host.throwException("Ljava/lang/IllegalStateException;", "Already connected");
                        return Value();
                    }
                    if (name == "setRequestMethod") {
                        const auto method = sval(arg(args, 1));
                        if (method != "GET" && method != "POST" && method != "HEAD") {
                            host.throwException("Ljava/net/ProtocolException;", "Unsupported HTTP method");
                            return Value();
                        }
                    } else if ((name == "setConnectTimeout" || name == "setReadTimeout") && arg(args, 1).asInt() < 0) {
                        host.throwException("Ljava/lang/IllegalArgumentException;", "Negative HTTP timeout");
                        return Value();
                    }
                    connection->setField(name, arg(args, 1));
                    return Value();
                });
        }
        reg.registerMethod(owner + "->setRequestProperty(Ljava/lang/String;Ljava/lang/String;)V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* connection = object(arg(args, 0));
                if (connection->hasField("status")) {
                    host.throwException("Ljava/lang/IllegalStateException;", "Already connected");
                    return Value();
                }
                auto* headers = dynamic_cast<JavaMap*>(object(connection->getField("headers")));
                if (headers) headers->put(str::toLower(sval(arg(args, 1))), arg(args, 2));
                return Value();
            });
        reg.registerMethod(owner + "->getOutputStream()Ljava/io/OutputStream;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* connection = object(arg(args, 0));
                if (connection->hasField("status") || !connection->getField("setDoOutput").asBool() ||
                    sval(connection->getField("setRequestMethod")) == "HEAD") {
                    host.throwException("Ljava/net/ProtocolException;", "HTTP request output is unavailable");
                    return Value();
                }
                if (connection->hasField("output")) return connection->getField("output");
                auto* output = host.newObject("Ljava/io/ByteArrayOutputStream;");
                output->setField("buf", Value::makeArray(host.newArray(ValueType::BYTE, 0)));
                connection->setField("output", Value::makeObject(output));
                return Value::makeObject(output);
            });
        for (const std::string method : {"getInputStream", "getResponseCode", "getContentLength", "connect"}) {
            reg.registerMethod(owner, method,
                [connect](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                    auto* connection = object(arg(args, 0));
                    if (!connection || !connect(host, *connection)) return Value();
                    const auto status = connection->getField("status");
                    if (name == "getResponseCode") return status;
                    if (name == "getContentLength") return connection->getField("length");
                    if (name != "getInputStream") return Value();
                    if (status.asInt() >= 400) {
                        host.throwException(status.asInt() == 404 || status.asInt() == 410 ?
                                            "Ljava/io/FileNotFoundException;" : "Ljava/io/IOException;", "HTTP response error");
                        return Value();
                    }
                    return connection->getField("input");
                });
        }
    }
    reg.registerMethod(http_connection + "->disconnect()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (auto* connection = object(arg(args, 0))) {
                for (const char* field : {"status", "input", "output", "length"}) connection->fields.erase(field);
            }
            return Value();
        });
    reg.registerMethod(kURL + "->openStream()Ljava/io/InputStream;", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = object(arg(args, 0));
        const auto owner = self->getField("_resourceLoader");
        if (owner.asObject()) {
            auto stream = host.openLoaderResource(owner, self->getField("_resourceName").asString(), true);
            if (stream.isNull()) host.throwException("Ljava/io/IOException;", "Cannot read archive resource");
            return stream;
        }
        const std::string url = javaStringOf(self->getField("_url"));
        const std::string scheme = str::toLower(url.substr(0, url.find(':')));
        if ((scheme != "http" && scheme != "https") || url.find('\0') != std::string::npos) {
            host.throwException("Ljava/io/IOException;", "URL.openStream requires HTTP or HTTPS");
            return Value();
        }
        HttpClient client;
        // Only native locals are used while unlocked. Build the Java stream after reacquiring the interpreter.
        HttpResponse response;
        host.runBlockingIo([&] { response = client.get(url); }, true);
        const auto status = response.statusCode();
        TVBOX_LOGD(kTag, "URL.openStream: HTTP status=%ld bytes=%zu", status, response.body().size());
        if (response.hasError() || status == 0 || status >= 400) {
            const char* type = !response.hasError() && (status == 404 || status == 410)
                ? "Ljava/io/FileNotFoundException;" : httpException(response);
            host.throwException(type, "URL.openStream failed (HTTP " + std::to_string(status) + ")");
            return Value();
        }
        return makeBufferedInputStream(host, std::move(response.body()));
    });
    reg.registerMethod(kURL, "toString",         [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (!self) return Value::makeString({});
        return Value::makeString(javaStringOf(self->getField("_url")));
    });
    reg.registerMethod(kURL, "toExternalForm",   [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (!self) return Value::makeString({});
        return Value::makeString(javaStringOf(self->getField("_url")));
    });

    // ----------------------------------------------------------------
    // isBuiltinClass 前缀补充：确保以上类被识别为内置
    // （BuiltinRegistry::isBuiltinClass 已覆盖 Ljava/ Ljavax/ Landroid/ Lcom/github/）
    // 此处无需额外操作；仅注册方法即可。
    // ----------------------------------------------------------------

    TVBOX_LOGD(kTag, "net/crypto builtins 注册完成");
}

// ============================================================================
// createBuiltinObject 扩展：在 builtin_methods.cpp 的工厂函数末尾调用此处
// 实际工厂集成通过 registerNetCryptoBuiltins() 完成，
// 对象创建由 BuiltinRegistry::ensureInitialized 触发的 createBuiltinObject 负责。
// ============================================================================

bool createNetCryptoObject(InterpreterHost& host,
                           const std::string& class_name, Value& out) {
    if (class_name == kCatVodDnsClass) {
        out = Value::makeObject(host.heap().create<JavaOkDns>());
        return true;
    }
    if (class_name == kDohBuilder) {
        out = Value::makeObject(host.heap().create<JavaDoh>(class_name));
        return true;
    }
    if (class_name == kRsaPublicSpec || class_name == kRsaPrivateSpec) {
        out = Value::makeObject(host.heap().create<JavaObject>(class_name));
        return true;
    }
    if (class_name == "Ljavax/crypto/Cipher;") {
        out = Value::makeObject(host.heap().create<JavaCipher>());
        return true;
    }
    if (class_name == "Ljava/security/MessageDigest;") {
        out = Value::makeObject(host.heap().create<JavaMessageDigest>("MD5"));
        return true;
    }
    if (class_name == "Ljavax/crypto/spec/SecretKeySpec;") {
        out = Value::makeObject(host.heap().create<JavaSecretKeySpec>());
        return true;
    }
    if (class_name == "Ljavax/crypto/spec/IvParameterSpec;") {
        out = Value::makeObject(host.heap().create<JavaIvParameterSpec>());
        return true;
    }
    if (class_name == "Ljava/net/URL;") {
        out = Value::makeObject(host.heap().create<JavaObject>(class_name));
        return true;
    }
    return false;
}

} // namespace tvbox
