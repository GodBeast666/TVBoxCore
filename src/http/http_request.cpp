#include "http/http_request.h"
#include "http/http_client.h"

#include <algorithm>
#include <cctype>
#include "utils/string_utils.h"

namespace tvbox {

namespace {

std::string normalizeDnsName(const std::string& value) {
    auto name = str::toLower(str::trim(value));
    if (!name.empty() && name.back() == '.') name.pop_back();
    return name;
}

} // namespace

const char* HttpClient::describeTransportError(long code) {
    switch (code) {
        case 12002: return "ERROR_WINHTTP_TIMEOUT";
        case 12007: return "ERROR_WINHTTP_NAME_NOT_RESOLVED";
        case 12029: return "ERROR_WINHTTP_CANNOT_CONNECT";
        case 12030: return "ERROR_WINHTTP_CONNECTION_ERROR";
        case 12152: return "ERROR_WINHTTP_INVALID_SERVER_RESPONSE";
        case 12175: return "ERROR_WINHTTP_SECURE_FAILURE";
        case 12185: return "ERROR_WINHTTP_CLIENT_CERT_NO_PRIVATE_KEY";
        case 12186: return "ERROR_WINHTTP_CLIENT_CERT_NO_ACCESS_PRIVATE_KEY";
        case 12017: return "ERROR_WINHTTP_OPERATION_CANCELLED";
        default: return "";
    }
}

namespace {

// 把 URL 里可能存在的 userinfo（user:password@）剥掉。返回值不含原始路径/查询/片段。
std::string stripUserInfo(const std::string& authority) {
    const auto at = authority.rfind('@');
    return at == std::string::npos ? authority : authority.substr(at + 1);
}

// 只接受 host 或 host:port 形态；含其它字符（路径、括号、空格、控制字符）时返回 "<host>"。
std::string sanitizeAuthority(const std::string& authority) {
    const auto host = stripUserInfo(authority);
    if (host.empty()) return "<host>";
    for (size_t i = 0; i < host.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(host[i]);
        const bool allowed = std::isalnum(c) != 0 || c == '.' || c == '-' || c == ':' ||
                             (c == '[' || c == ']');
        if (!allowed) return "<host>";
    }
    return host;
}

} // namespace

std::string HttpClient::operationKeyForDiagnostics(const std::string& url) {
    // 逻辑操作键：主机+端口+路径（不含查询串/片段、也不含 userinfo）。
    // 仅用于判断"两次失败/成功是不是同一个操作"，不进任何错误文本。
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return {};
    const auto authority_start = scheme_end + 3;
    auto path_start = url.find_first_of("/?#", authority_start);
    if (path_start == std::string::npos || url[path_start] != '/') path_start = url.size();
    const std::string host = sanitizeAuthority(
        url.substr(authority_start, path_start - authority_start));
    auto path_end = (path_start == url.size()) ? url.size() : url.find_first_of("?#", path_start);
    if (path_end == std::string::npos) path_end = url.size();
    std::string path = path_start == url.size() ? std::string("/") : url.substr(path_start, path_end - path_start);
    // 规范化：合并重复斜杠、去掉末尾斜杠
    std::string normalized;
    for (char c : path) {
        if (c == '/' && !normalized.empty() && normalized.back() == '/') continue;
        normalized.push_back(c);
    }
    while (normalized.size() > 1 && normalized.back() == '/') normalized.pop_back();
    return host + normalized;
}

std::string HttpClient::redactUrlForDiagnostics(const std::string& url) {
    // 诊断只输出"经解析且排除用户信息"的目标主机与端口；路径、查询、片段、userinfo
    // 一律不输出（路径里可能有任意密钥，靠长度猜不够）。
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return "<target>";
    const auto authority_start = scheme_end + 3;
    auto authority_end = url.find_first_of("/?#", authority_start);
    if (authority_end == std::string::npos) authority_end = url.size();
    const std::string scheme = url.substr(0, scheme_end);
    const std::string authority = sanitizeAuthority(url.substr(authority_start, authority_end - authority_start));
    return "<target " + scheme + "://" + authority + ">";
}

void DnsOverrides::add(const std::string& rule) {
    const auto separator = rule.find('=');
    if (separator == std::string::npos) return;
    const auto name = normalizeDnsName(rule.substr(0, separator));
    const auto mapped = str::trim(rule.substr(separator + 1));
    const auto domain = str::startsWith(name, "*.") ? name.substr(2) : name;
    if (domain.empty() || domain.front() == '.' ||
        domain.find_first_of("*/\\:@[]?#= \t\r\n") != std::string::npos ||
        mapped.empty() || mapped.find_first_of("*/\\@[]?#= \t\r\n") != std::string::npos ||
        rule.find('\0') != std::string::npos) return;
    targets_[name] = mapped;
}

std::string DnsOverrides::target(const std::string& hostname) const {
    const auto name = normalizeDnsName(hostname);
    if (const auto exact = targets_.find(name); exact != targets_.end()) return exact->second;
    for (size_t dot = name.find('.'); dot != std::string::npos; dot = name.find('.', dot + 1)) {
        const auto suffix = name.substr(dot + 1);
        if (const auto wildcard = targets_.find("*." + suffix); wildcard != targets_.end()) return wildcard->second;
        if (const auto parent = targets_.find(suffix); parent != targets_.end()) return parent->second;
    }
    return {};
}

HttpRequest& HttpRequest::addParam(const std::string& name, const std::string& value) {
    params_.emplace_back(name, value);
    return *this;
}

HttpRequest& HttpRequest::addHeader(const std::string& name, const std::string& value) {
    for (auto& header : headers_) {
        if (str::toLower(header.first) == str::toLower(name)) {
            header.second = value;      // 同名头覆盖
            return *this;
        }
    }
    headers_.emplace_back(name, value);
    return *this;
}

HttpRequest& HttpRequest::setBody(const std::string& body, const std::string& content_type) {
    body_ = body;
    content_type_ = content_type;
    return *this;
}

void HttpRequest::removeHeader(const std::string& name) {
    const auto lower = str::toLower(name);
    headers_.erase(std::remove_if(headers_.begin(), headers_.end(), [&](const auto& header) {
        return str::toLower(header.first) == lower;
    }), headers_.end());
}

std::string HttpRequest::fullUrl() const {
    if (params_.empty()) return url_;

    std::string query;
    for (const auto& param : params_) {
        if (!query.empty()) query += '&';
        query += str::urlEncode(param.first);
        query += '=';
        query += str::urlEncode(param.second);
    }

    std::string result = url_;
    result += (url_.find('?') == std::string::npos) ? '?' : '&';
    result += query;
    return result;
}

} // namespace tvbox
