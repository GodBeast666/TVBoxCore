#include "http/http_request.h"

#include <algorithm>
#include "utils/string_utils.h"

namespace tvbox {

namespace {

std::string normalizeDnsName(const std::string& value) {
    auto name = str::toLower(str::trim(value));
    if (!name.empty() && name.back() == '.') name.pop_back();
    return name;
}

} // namespace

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
