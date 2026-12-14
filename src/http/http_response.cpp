#include "http/http_response.h"

#include <algorithm>

#include "utils/string_utils.h"

namespace tvbox {

void HttpResponse::addHeader(const std::string& name, const std::string& value) {
    headers_.emplace_back(name, value);
}

void HttpResponse::removeHeader(const std::string& name) {
    const std::string target = str::toLower(name);
    headers_.erase(std::remove_if(headers_.begin(), headers_.end(), [&](const auto& entry) {
        return str::toLower(entry.first) == target;
    }), headers_.end());
}

const std::string& HttpResponse::header(const std::string& name) const {
    static const std::string kEmpty;
    const std::string target = str::toLower(name);

    for (const auto& entry : headers_) {
        if (str::toLower(entry.first) == target) return entry.second;
    }
    return kEmpty;
}

bool HttpResponse::hasHeader(const std::string& name) const {
    return !header(name).empty();
}

bool HttpResponse::ok() const {
    return error_.empty() && status_code_ >= 200 && status_code_ < 400;
}

std::string HttpResponse::describe() const {
    std::string text = "HTTP " + std::to_string(status_code_);
    if (!error_.empty()) {
        text += " 错误：" + error_;
    } else {
        text += "，正文 " + std::to_string(body_.size()) + " 字节";
    }
    return text;
}

} // namespace tvbox
