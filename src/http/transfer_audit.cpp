#include "http/transfer_audit.h"

#include <cstdlib>
#include <string_view>

#include "http/http_request.h"
#include "http/http_response.h"
#include "json/json_builder.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"

namespace tvbox {
namespace {
bool identifier(const JsonValue& value) {
    if (!value.isString()) return false;
    const auto id = value.asString();
    return !id.empty() && id != "0" && id.size() <= 128 &&
           id.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_") == id.npos;
}

bool singleId(const JsonValue& list) {
    return list.isArray() && list.size() == 1 && identifier(list.at(0));
}

bool integer(const JsonValue& value, int expected) {
    return value.isIntegral() && value.asInt() == expected;
}
} // namespace

const char* TransferAudit::baseline() {
    // Dedicated analyzer worker only. A random 128-bit salt followed by a
    // concatenation of salted SHA-256 digests of pre-existing directory IDs.
    static const std::string snapshot = [] {
        const auto* value = std::getenv("TVBOX_DIAG_QUARK_BASELINE");
        return std::string(value ? value : "");
    }();
    return snapshot.empty() ? nullptr : snapshot.c_str();
}

TransferAudit::Step TransferAudit::prepare(HttpRequest& request, TransferAudit* audit) {
    constexpr std::string_view root = "https://drive-pc.quark.cn/1/clouddrive/";
    constexpr std::string_view poll = "task?pr=ucpro&fr=pc&task_id=";
    std::string_view url(request.url());
    if (url.substr(0, root.size()) != root) {
        if (url.find("/clouddrive/file/delete") != url.npos || url.find("/clouddrive/share/sharepage/save") != url.npos)
            return Step::Block;
        return Step::Ignore;
    }
    url.remove_prefix(root.size());
    request.setFollowRedirects(false);
    const auto path = url.substr(0, url.find('?'));
    if (path != "task" && path != "share/sharepage/save" && path != "file/delete") {
        if (request.method() != HttpMethod::POST || path == "share/sharepage/token" ||
            path == "file/download" || path == "file/v2/play") return Step::Ignore;
        return Step::Block;
    }
    if (!audit || !request.verifySsl() || !request.params().empty()) return Step::Block;
    std::lock_guard<std::mutex> lock(audit->mutex_);
    if (path == "task") {
        if (request.method() != HttpMethod::GET || audit->state_ != Pending ||
            url.substr(0, poll.size()) != poll) return Step::Block;
        url.remove_prefix(poll.size());
        const auto suffix = url.find("&retry_index=");
        if (suffix == url.npos || url.substr(0, suffix) != audit->task_) return Step::Block;
        url.remove_prefix(suffix + sizeof("&retry_index=") - 1);
        return url.size() == 1 && url.front() >= '0' && url.front() <= '7' ? Step::Poll : Step::Block;
    }
    if (request.method() != HttpMethod::POST || request.body().size() > 16384) return Step::Block;
    const auto body = JsonParser::parse(request.body());
    // Only the compact, unambiguous JSON emitted by this guest is in scope.
    if (!body.isObject() || toJson(body) != request.body()) return Step::Block;
    if (url == "share/sharepage/save?pr=ucpro&fr=pc" && audit->state_ == Idle) {
        const auto snapshot = audit->snapshot_;
        if (snapshot.size() % 64 != 32 || snapshot.find_first_not_of("0123456789abcdef") != snapshot.npos ||
            !singleId(body.get("fid_list")) || body.get("pdir_fid").asString() != "0") return Step::Block;
        audit->state_ = Saving;
        return Step::Save;
    }
    const auto& files = body.get("filelist");
    const auto& exclude = body.get("exclude_fids");
    if (url != "file/delete?pr=ucpro&fr=pc" || audit->state_ != Ready || body.size() != 3 ||
        !integer(body.get("action_type"), 2) || !exclude.isArray() || exclude.size() != 0 ||
        !singleId(files) || files.at(0).asString() != audit->copy_) return Step::Block;
    // Consume before I/O, even on timeout. A retry cannot prove the first request failed.
    audit->state_ = Spent;
    TVBOX_LOGD("transfer", "copy-audit target-matched");
    return Step::Cleanup;
}

void TransferAudit::observe(Step step, const HttpResponse& response) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto result = JsonParser::parse(response.body());
    if (response.hasError() || response.statusCode() != 200 || !integer(result.get("status"), 200) ||
        !integer(result.get("code"), 0)) {
        TVBOX_LOGD("transfer", "copy-audit response-failed");
        return;
    }
    const auto& data = result.get("data");
    const auto& task = data.get("task_id");
    if (step == Step::Save && state_ == Saving && identifier(task)) {
        task_ = task.asString();
        state_ = Pending;
        TVBOX_LOGD("transfer", "copy-audit task-registered");
    } else if (step == Step::Poll && state_ == Pending && integer(data.get("status"), 2)) {
        const auto& ids = data.get("save_as").get("save_as_top_fids");
        if (!singleId(ids) || (data.has("task_id") && (!identifier(task) || task.asString() != task_))) return;
        const auto id = ids.at(0).asString();
        const auto digest = crypto::sha256Hex(std::string(snapshot_.substr(0, 32)) + id);
        if (snapshot_.substr(32).find(digest) != std::string_view::npos) {
            TVBOX_LOGD("transfer", "copy-audit pre-existing");
            return;
        }
        copy_ = id;
        state_ = Ready;
        TVBOX_LOGD("transfer", "copy-audit new-copy digest=%s", digest.c_str());
    } else if (step == Step::Cleanup && state_ == Spent) {
        TVBOX_LOGD("transfer", "copy-audit cleanup-accepted");
    }
}
} // namespace tvbox
