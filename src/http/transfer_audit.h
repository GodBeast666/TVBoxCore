#pragma once

#include <mutex>
#include <string>
#include <string_view>

namespace tvbox {
class HttpRequest;
class HttpResponse;

// Opt-in acceptance run for a single shared file per playerContent invocation.
// The guest still issues every request. Never create a cleanup request here.
class TransferAudit {
public:
    enum class Step { Ignore, Block, Save, Poll, Cleanup };
    static const char* baseline();
    explicit TransferAudit(std::string_view snapshot) : snapshot_(snapshot) {}
    static Step prepare(HttpRequest& request, TransferAudit* audit);
    void observe(Step step, const HttpResponse& response);

private:
    std::mutex mutex_;
    const std::string_view snapshot_;
    enum { Idle, Saving, Pending, Ready, Spent } state_ = Idle;
    std::string task_, copy_;
};
} // namespace tvbox
