#include "runtime/java_net_crypto.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <fstream>
#include <limits>
#include <memory>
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
#undef VOID
#else
#include <arpa/inet.h>
#include <netdb.h>
#endif

#include "http/http_client.h"
#include "http/dns_message.h"
#include "http/http_request.h"
#include "json/json_parser.h"
#include "json/json_builder.h"
#include "platform/windows/win_utils.h"
#include "runtime/java_json.h"
#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {
const char* kTag = "net_crypto";

const Value& arg(const std::vector<Value>& args, size_t i) {
    static const Value empty;
    return i < args.size() ? args[i] : empty;
}

std::string sval(const Value& v) { return javaStringOf(v); }
Value makeByteArray(InterpreterHost& host, const std::string& bytes);
JavaObject* object(const Value& value);
HttpResponse performWithDns(InterpreterHost& host, const HttpRequest& request, const Value& resolver);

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
                [&](const auto& operation) { host.runBlockingIo(operation); });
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

std::vector<ResolvedAddress> resolveAddresses(const std::string& name) {
    if (name.find('\0') != std::string::npos) return {};
#ifdef _WIN32
    const struct Winsock {
        bool ready = false;
        Winsock() {
            WSADATA data{};
            ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }
        ~Winsock() { if (ready) WSACleanup(); }
    } winsock;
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
                    for (const auto& value : array->elements) bytes.push_back(static_cast<char>(value.asInt()));
                    return inetAddress(host, args.size() == 2 ? sval(args.front()) : "", bytes);
                }
                host.throwException("Ljava/net/UnknownHostException;", "Invalid IP address byte array");
                return Value();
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
    for (const auto& byte : array->elements) bytes.push_back(static_cast<char>(byte.asInt()));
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

std::string encodeFormField(const std::string& value, bool already_encoded) {
    constexpr char hex[] = "0123456789ABCDEF";
    constexpr char reserved[] = " \"':;<=>@[]^\x60{}|/\\?#&!$(),~";
    std::string result;
    for (const unsigned char c : value) {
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
    return result;
}

HttpResponse performOkHttpRequest(const HttpRequest& request) {
    const auto& url = request.url();
    // SpiderApi exposes this logical port. MisaTV rewrites the playback URL to its real listener.
    if (request.method() == HttpMethod::GET &&
        (url == "http://127.0.0.1:9978/proxy?do=ck" || url == "http://localhost:9978/proxy?do=ck")) {
        TVBOX_LOGD(kTag, "Answered Spider proxy health check");
        HttpResponse response;
        response.setStatusCode(200);
        response.addHeader("Content-Type", "text/plain");
        response.setBody("ok");
        return response;
    }
    HttpClient http;
    return http.perform(request);
}

HttpResponse performWithDns(InterpreterHost& host, const HttpRequest& request, const Value& resolver) {
    const auto* object_dns = object(resolver);
    const auto* catvod = dynamic_cast<const JavaOkDns*>(object_dns);
    const bool system = object_dns && object_dns->class_name == kDnsInterface &&
                        object_dns == object(host.systemDns());
    if (!object_dns || system || (catvod && catvod->fallback.endpoint.empty())) {
        auto input = request;
        if (catvod) input.setDnsOverrides(catvod->overrides);
        HttpResponse response;
        host.runBlockingIo([&] { response = performOkHttpRequest(input); });
        return response;
    }

    HttpClient client;
    return client.performResolved(request, [&](const std::string& name) {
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
    }, [&](const auto& operation) { host.runBlockingIo(operation); });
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
        const auto run = [&]() {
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
        for (const auto& byte : array->elements) bytes.push_back(static_cast<char>(byte.asInt()));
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
            bytes += encodeFormField(sval(arg(args, 1)), name == "addEncoded");
            bytes.push_back('=');
            bytes += encodeFormField(sval(arg(args, 2)), name == "addEncoded");
            builder->setField("bytes", Value::makeString(bytes));
            return arg(args, 0);
        });
    }
    registry.registerMethod(form_builder, "<init>", [](InterpreterHost&, const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
        object(arg(args, 0))->setField("bytes", Value::makeString(""));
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
    registry.registerMethod(dispatcher, "<init>", initialize);
    registry.registerMethod(connection_pool, "<init>", initialize);
    for (const char* method : {"readTimeout", "writeTimeout", "connectTimeout",
                               "callTimeout", "retryOnConnectionFailure", "sslSocketFactory"}) {
        registry.registerMethod(client_builder, method, fluent);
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
    registry.registerMethod(request_builder, "post", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        if (object(arg(args, 1)) == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "POST requires a request body");
            return Value();
        }
        object(arg(args, 0))->setField("body", arg(args, 1));
        return arg(args, 0);
    });
    registry.registerMethod(request_builder, "get", [](InterpreterHost&,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        object(arg(args, 0))->setField("body", Value());
        return arg(args, 0);
    });
    registry.registerMethod(request_builder, "build", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        JavaObject* request = host.newObject("Lokhttp3/Request;");
        request->fields = object(arg(args, 0))->fields;
        return Value::makeObject(request);
    });
    registry.registerMethod(client, "newCall", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        JavaObject* call = host.newObject("Lokhttp3/Call;");
        call->setField("request", arg(args, 1));
        call->setField("cookieJar", object(arg(args, 0))->getField("cookieJar"));
        call->setField("followRedirects", object(arg(args, 0))->getField("followRedirects"));
        call->setField("followSslRedirects", object(arg(args, 0))->getField("followSslRedirects"));
        call->setField("dns", object(arg(args, 0))->getField("dns"));
        return Value::makeObject(call);
    });
    registry.registerMethod("Lokhttp3/Call;", "execute", [](InterpreterHost& host,
                             const std::vector<Value>& args, const std::string&, const std::string&) {
        const auto* call = object(arg(args, 0));
        JavaObject* request = object(call->getField("request"));
        if (request == nullptr) {
            host.throwException("Ljava/io/IOException;", "Missing HTTP request");
            return Value();
        }
        const std::string url = okhttpRequestUrl(sval(request->getField("url")));
        HttpRequest http_request(url);
        const auto redirects = call->getField("followRedirects");
        if (redirects.type != ValueType::VOID) http_request.setFollowRedirects(redirects.asBool());
        const auto ssl_redirects = call->getField("followSslRedirects");
        if (ssl_redirects.type != ValueType::VOID) http_request.setFollowSslRedirects(ssl_redirects.asBool());
        if (auto* headers = dynamic_cast<JavaMap*>(object(request->getField("headers")))) {
            for (const auto& header : headers->entries) {
                http_request.addHeader(header.first, sval(header.second));
            }
        }
        if (const auto* body = object(request->getField("body"))) {
            const std::string content_type = sval(body->getField("contentType"));
            // Keep explicit headers as the single source of Content-Type for both backends.
            http_request.setMethod(HttpMethod::POST).setBody(sval(body->getField("bytes")), "");
            if (!content_type.empty()) http_request.addHeader("Content-Type", content_type);
        }
        const Value cookie_jar = call->getField("cookieJar");
        auto* jar = object(cookie_jar);
        Value http_url;
        if (jar != nullptr) {
            const auto scheme = url.find("://");
            const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
            const size_t end = url.find_first_of("/:?#", start);
            auto* address = host.newObject("Lokhttp3/HttpUrl;");
            address->setField("host", Value::makeString(str::toLower(url.substr(start, end - start))));
            http_url = Value::makeObject(address);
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
        auto response = performWithDns(host, http_request, dns);
        if (http_request.method() == HttpMethod::GET && response.statusCode() == 403 &&
            !response.hasError() && !host.callFailed() && object(dns) &&
            object(dns) != object(host.systemDns()) &&
            str::toLower(str::trim(response.body())) == "error code: 1034") {
            TVBOX_LOGD(kTag, "Retrying GET with system DNS after HTTP 403/1034");
            response = performWithDns(host, http_request, host.systemDns());
        }
        if (http_request.method() == HttpMethod::GET && response.statusCode() == 502 &&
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
            host.throwException("Ljava/io/IOException;", response.error());
            return Value();
        }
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
        JavaObject* body = host.newObject("Lokhttp3/ResponseBody;");
        body->setField("string", Value::makeString(response.body()));
        JavaObject* result = host.newObject("Lokhttp3/Response;");
        result->setField("body", Value::makeObject(body));
        result->setField("headers", Value::makeObject(headers));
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
    registry.registerMethod("Lokhttp3/Response;->isSuccessful()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int status = object(arg(args, 0))->getField("code").asInt();
            return Value::makeBool(status >= 200 && status < 300);
        });
    registry.registerMethod("Lokhttp3/Response;", "close", initialize);
    registry.registerMethod("Lokhttp3/ResponseBody;", "string", get_field);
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
    registry.registerMethod("Lokhttp3/HttpUrl;", "host", get_field);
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
                auto* value = host.newObject("Lokhttp3/HttpUrl;");
                value->setField("url", Value::makeString(url));
                return Value::makeObject(value);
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
            for (const auto& el : arr->elements)
                self->key_bytes.push_back((char)el.asInt());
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
                for (const auto& value : bytes->elements) input.push_back(static_cast<char>(value.asInt()));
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
            for (const auto& el : arr->elements)
                self->iv_bytes.push_back((char)el.asInt());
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
    reg.registerMethod(kCipher, "init", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaCipher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        self->mode = arg(args, 1).asInt();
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
                difference |= static_cast<uint8_t>(left->elements[index].asInt()) ^
                              static_cast<uint8_t>(right->elements[right_index].asInt());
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
            for (const auto& byte : bytes->elements) input.push_back(static_cast<char>(byte.asInt() & 0xff));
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
            for (size_t i = 0; i < bytes.size(); ++i) output->elements[i] = Value::makeInt(static_cast<int8_t>(bytes[i]));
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
        if (owner == uri && port != std::string::npos && port + 1 < authority.size()) {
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
    reg.registerMethod(uri + "->getScheme()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getHost()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getPort()I", urlComponent);
    reg.registerMethod(uri + "->getUserInfo()Ljava/lang/String;", urlComponent);
    reg.registerMethod(uri + "->getRawUserInfo()Ljava/lang/String;", urlComponent);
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
    reg.registerMethod(uri + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& input = arg(args, 1);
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
                    host.throwException("Ljava/net/URISyntaxException;", "Invalid URI");
                    return Value();
                }
            }
            object(arg(args, 0))->setField("_url", input);
            return Value();
        });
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

            auto encoded_key = str::urlEncode(sval(key));
            // Android Uri.encode also leaves these characters unescaped.
            for (const auto* escape : {"%21", "%27", "%28", "%29", "%2A"}) {
                encoded_key = str::replaceAll(encoded_key, escape, str::urlDecode(escape));
            }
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
    for (const std::string method : {"getEncodedPath", "getPath", "getLastPathSegment"}) {
        reg.registerMethod(android_uri + "->" + method + "()Ljava/lang/String;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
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
                if (name == "getEncodedPath") return Value::makeString(path);
                if (name == "getLastPathSegment") {
                    const auto end = path.find_last_not_of('/');
                    if (end == std::string::npos) return Value::makeObject(nullptr);
                    const auto start = path.rfind('/', end) + 1;
                    path = path.substr(start, end - start + 1);
                }
                return Value::makeString(str::urlDecode(str::replaceAll(path, "+", "%2B")));
            });
    }
    reg.registerMethod(kURL, "<init>", [](InterpreterHost&,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaObject*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) return Value::makeVoid();
        self->setField("_url", arg(args, 1));
        return Value::makeVoid();
    });
    reg.registerMethod(kURL + "->openStream()Ljava/io/InputStream;", [](InterpreterHost& host,
        const std::vector<Value>& args, const std::string&, const std::string&) {
        const std::string url = javaStringOf(object(arg(args, 0))->getField("_url"));
        const std::string scheme = str::toLower(url.substr(0, url.find(':')));
        if ((scheme != "http" && scheme != "https") || url.find('\0') != std::string::npos) {
            host.throwException("Ljava/io/IOException;", "URL.openStream requires HTTP or HTTPS");
            return Value();
        }
        HttpClient client;
        auto response = client.get(url);
        const auto status = response.statusCode();
        TVBOX_LOGD(kTag, "URL.openStream: HTTP status=%ld bytes=%zu", status, response.body().size());
        if (response.hasError() || status == 0 || status >= 400) {
            const char* type = status == 404 || status == 410 ? "Ljava/io/FileNotFoundException;"
                                                             : "Ljava/io/IOException;";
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

