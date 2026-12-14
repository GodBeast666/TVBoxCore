#pragma once

#include <string>
#include <utility>
#include <vector>

namespace tvbox {

// HTTP 响应
class HttpResponse {
public:
    HttpResponse() = default;

    // HTTP 状态码，0 表示传输层失败
    long statusCode() const { return status_code_; }
    void setStatusCode(long code) { status_code_ = code; }

    const std::string& body() const { return body_; }
    std::string& body() { return body_; }
    void setBody(const std::string& body) { body_ = body; }

    enum class Failure : unsigned char { Generic, NameResolution, Connect, Timeout };
    const std::string& error() const { return error_; }
    Failure failure() const { return failure_; }
    void setError(const std::string& error, Failure kind = Failure::Generic) {
        error_ = error;
        failure_ = error.empty() ? Failure::Generic : kind;
    }

    const std::string& effectiveUrl() const { return effective_url_; }
    void setEffectiveUrl(const std::string& url) { effective_url_ = url; }

    bool gzipDecoded() const { return gzip_decoded_; }
    void markGzipDecoded() { gzip_decoded_ = true; }

    // ---------------- 头 ----------------

    void addHeader(const std::string& name, const std::string& value);
    void removeHeader(const std::string& name);
    void clearHeaders() { headers_.clear(); }
    const std::string& header(const std::string& name) const;
    bool hasHeader(const std::string& name) const;
    const std::vector<std::pair<std::string, std::string>>& headers() const { return headers_; }

    // ---------------- 状态判断 ----------------

    bool hasError() const { return !error_.empty(); }

    // 传输成功且状态码在 2xx/3xx 之间
    bool ok() const;

    // 便于日志输出
    std::string describe() const;

private:
    long status_code_ = 0;
    bool gzip_decoded_ = false;
    Failure failure_ = Failure::Generic;
    std::string body_;
    std::string error_;
    std::string effective_url_;
    std::vector<std::pair<std::string, std::string>> headers_;
};

} // namespace tvbox
