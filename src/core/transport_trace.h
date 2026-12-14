#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tvbox {

class TransferAudit;

// 一次"加载 / 单次调用"范围内的传输错误轨迹。
//
// 为什么不用进程全局变量（R25 的实现就是这样，被独立验收点名）：
// 并发 loadConfig、或任何无关 HTTP 请求都会互相污染。这里改成显式对象：
//   * 源加载及需要传输诊断的业务调用各自绑定一个 TransportTrace；
//   * HTTP 层只往"当前线程绑定的 trace"里写；
//   * Java 线程创建、线程池任务提交时捕获当前 trace，不复用旧调用的状态；
//   * 没有绑定时（宿主直接调用 homeContent 等）HTTP 层不记录，避免误归因。
//
// R28：失败/恢复都带"逻辑操作键"（= 请求 URL 的主机+端口+路径，不含查询串）。
//   * first-wins 的失败是本源的根因候选；
//   * 只有**同一逻辑操作**在失败之后又成功，才会撤销根因（reset）；
//   * 不相关的成功请求（兄弟请求 / 重定向的中间响应 / 别的 URL）不会抹掉真实失败。
//     这类交叉只能记为 context_（仅作上下文，不当作根因展示）。
class TransportTrace {
public:
    explicit TransportTrace(std::string operation_key = {});

    // Optional player-only state, installed before publishing the trace to workers.
    std::shared_ptr<TransferAudit> transfer_audit;

    // R28 之前的写法：未关联逻辑操作。撤销语义按"最早失败之后、同源内任意成功"处理，
    // 仅用于老的调用方，新代码请用 record/recordRecovery。
    void record(const std::string& message);
    void recordFor(const std::string& operation_key, const std::string& message,
                   bool loopback_connect_timeout = false);
    // 同一逻辑操作的失败后成功：只有当撤销的操作正是当前根因时才清空。
    void recordRecovery(const std::string& operation_key);

    std::string take();          // 取走并清空（根因 + 上下文）
    bool hasError() const;

    // 根因 + 无关联的上下文失败（供诊断展示；不含被同一操作成功撤销的记录）。
    struct Snapshot {
        std::string root;                 // 根因候选（first-wins）
        std::string root_operation;       // 根因所属逻辑操作
        bool root_operation_linked = false;
        // 根因之后是否出现过其它操作的完整响应：出现则"是否已恢复"不可确认，
        // 此时根因只作上下文，不宣称因果。
        bool later_success = false;
        bool loopback_connect_timeout = false;
        std::vector<std::pair<std::string, std::string>> context;  // 其它失败（仅上下文）
    };
    Snapshot snapshot() const;
    // 只撤销"这一逻辑操作"的失败；不匹配时什么都不做。
    void resetFor(const std::string& operation_key);
    void reset();

    // 把 trace 绑定到当前线程（RAII）。传空 trace 是空操作，析构时不动外层绑定。
    class Binding {
    public:
        explicit Binding(std::shared_ptr<TransportTrace> trace);
        ~Binding();
        Binding(const Binding&) = delete;
        Binding& operator=(const Binding&) = delete;

    private:
        std::shared_ptr<TransportTrace> previous_;
        bool bound_ = false;
    };

    static std::shared_ptr<TransportTrace> current();
    // 给"还没有绑定"的线程补一次绑定（工作线程启动时用）。
    static void bindCurrent(std::shared_ptr<TransportTrace> trace);
    // 写入当前线程绑定的 trace；没有绑定时丢弃。
    static void recordCurrent(const std::string& message);
    static void recordCurrent(const std::string& operation_key, const std::string& message);
    static void recoveryCurrent(const std::string& operation_key);
    static void resetCurrent();

private:
    struct Entry {
        std::string operation;   // 逻辑操作键（空 = 未关联）
        bool linked = false;
        std::string message;
        bool loopback_connect_timeout = false;
    };

    mutable std::mutex mutex_;
    // 上下文（同一逻辑操作的重复失败合并成一条）
    std::vector<Entry> context_;
    bool has_root_ = false;
    Entry root_{};
    unsigned long long sequence_ = 0;          // 事件序号
    unsigned long long root_sequence_ = 0;     // 根因写入时的序号
    unsigned long long last_success_sequence_ = 0;  // 最近一次（任意操作）完整响应的序号
};

using TransportTraceRef = std::shared_ptr<TransportTrace>;

} // namespace tvbox
