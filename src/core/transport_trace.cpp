#include "core/transport_trace.h"

namespace tvbox {

namespace {

// 与 worker_transport_stop.h 相同的约定：HTTP 请求要么发生在调用线程，
// 要么发生在该调用创建的 Java 工作线程上，所以 thread_local 足够且不会串线程。
thread_local std::shared_ptr<TransportTrace> tls_bound_trace;

bool sameOperation(const std::string& a, bool a_linked, const std::string& b, bool b_linked) {
    // 只有两边都带逻辑操作键时才能断言"同一操作"；否则关系不成立，按保守处理。
    return a_linked && b_linked && a == b;
}

} // namespace

TransportTrace::TransportTrace(std::string operation_key) {
    if (!operation_key.empty()) {
        root_.operation = std::move(operation_key);
        root_.linked = true;
    }
}

void TransportTrace::record(const std::string& message) {
    recordFor({}, message);
}

void TransportTrace::recordFor(const std::string& operation_key, const std::string& message,
                               bool loopback_connect_timeout) {
    if (message.empty()) return;
    std::lock_guard<std::mutex> guard(mutex_);
    if (!has_root_) {
        has_root_ = true;
        root_ = Entry{operation_key, !operation_key.empty(), message, loopback_connect_timeout};
        root_sequence_ = ++sequence_;
        return;
    }
    // 与本根因同一个逻辑操作的重复失败：合并（保留最早一条），不重复进上下文。
    if (sameOperation(root_.operation, root_.linked, operation_key, !operation_key.empty())) {
        root_.loopback_connect_timeout &= loopback_connect_timeout;
        return;
    }
    for (auto& entry : context_) {
        if (sameOperation(entry.operation, entry.linked, operation_key, !operation_key.empty())) return;
    }
    // 上下文只用于诊断，做有界保留，避免长时间运行下无上限增长（复核 P3）。
    constexpr size_t kMaxContext = 8;
    if (context_.size() >= kMaxContext) return;
    context_.push_back(Entry{operation_key, !operation_key.empty(), message});
}

void TransportTrace::recordRecovery(const std::string& operation_key) {
    if (operation_key.empty()) return;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        // 任何完整响应都会让"是否已恢复"不再可确认（兄弟请求 / 工作线程 / 重定向中间响应）。
        last_success_sequence_ = ++sequence_;
    }
    resetFor(operation_key);
}

void TransportTrace::resetFor(const std::string& operation_key) {
    if (operation_key.empty()) return;
    std::lock_guard<std::mutex> guard(mutex_);
    // 只撤销"同一逻辑操作"的根因；不匹配的保持原样（保守）。
    if (has_root_ && sameOperation(root_.operation, root_.linked, operation_key, true)) {
        has_root_ = false;
        root_ = Entry{};
    }
    for (auto it = context_.begin(); it != context_.end();) {
        if (sameOperation(it->operation, it->linked, operation_key, true)) it = context_.erase(it);
        else ++it;
    }
}

void TransportTrace::reset() {
    std::lock_guard<std::mutex> guard(mutex_);
    has_root_ = false;
    root_ = Entry{};
    context_.clear();
}

bool TransportTrace::hasError() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return has_root_ || !context_.empty();
}

std::string TransportTrace::take() {
    std::lock_guard<std::mutex> guard(mutex_);
    std::string message;
    if (has_root_) message = root_.message;
    has_root_ = false;
    root_ = Entry{};
    context_.clear();
    return message;
}

TransportTrace::Snapshot TransportTrace::snapshot() const {
    std::lock_guard<std::mutex> guard(mutex_);
    Snapshot out;
    if (has_root_) {
        out.root = root_.message;
        out.loopback_connect_timeout = root_.loopback_connect_timeout;
        out.root_operation = root_.operation;
        out.root_operation_linked = root_.linked;
        out.later_success = last_success_sequence_ > root_sequence_;
    }
    for (const auto& entry : context_) out.context.emplace_back(entry.operation, entry.message);
    return out;
}

TransportTrace::Binding::Binding(std::shared_ptr<TransportTrace> trace) {
    if (!trace) return;                       // 空绑定：完全不改动外层绑定
    previous_ = std::move(tls_bound_trace);
    tls_bound_trace = std::move(trace);
    bound_ = true;
}

TransportTrace::Binding::~Binding() {
    if (!bound_) return;                      // 空绑定析构必须是 no-op
    tls_bound_trace = std::move(previous_);
}

std::shared_ptr<TransportTrace> TransportTrace::current() {
    return tls_bound_trace;
}

void TransportTrace::bindCurrent(std::shared_ptr<TransportTrace> trace) {
    if (trace) tls_bound_trace = std::move(trace);
}

void TransportTrace::recordCurrent(const std::string& message) {
    if (!tls_bound_trace || message.empty()) return;
    tls_bound_trace->record(message);
}

void TransportTrace::recordCurrent(const std::string& operation_key, const std::string& message) {
    if (!tls_bound_trace || message.empty()) return;
    tls_bound_trace->recordFor(operation_key, message);
}

void TransportTrace::recoveryCurrent(const std::string& operation_key) {
    if (!tls_bound_trace || operation_key.empty()) return;
    tls_bound_trace->recordRecovery(operation_key);
}

void TransportTrace::resetCurrent() {
    if (tls_bound_trace) tls_bound_trace->reset();
}

} // namespace tvbox
