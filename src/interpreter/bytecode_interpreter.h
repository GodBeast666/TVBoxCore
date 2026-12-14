#pragma once

#include <atomic>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/transport_trace.h"
#include "dex/dex_bundle.h"
#include "html/native_html_dom.h"
#include "interpreter/instruction_set.h"
#include "interpreter/object_heap.h"
#include "interpreter/stack_machine.h"
#include "interpreter/value.h"
#include "runtime/builtin_methods.h"
#include "spider/spider_context.h"

namespace tvbox {

// Dalvik 字节码解释器
//
// 执行模型：
//   - 每个方法一帧，寄存器数组长度 = code_item.registers_size
//   - long/double 只占用低号寄存器（与真实 Dalvik 的双寄存器布局不同，但自洽）
//   - invoke 优先查内置方法表，未命中则在 JAR 的 DEX 定义中解析方法
//   - 异常通过 pending 标志传播，支持 try/catch（解析 encoded_catch_handler_list）
class BytecodeInterpreter : public InterpreterHost {
public:
    BytecodeInterpreter(const DexBundle& dex_bundle, ObjectHeap& heap);
    ~BytecodeInterpreter() override;

    // ---------------- 调用入口 ----------------

    Value invoke(ResolvedMethod method, const std::vector<Value>& args = {},
                 JavaObject* defining_loader = nullptr);
    ResolvedMethod resolveSpiderMethod(const std::string& owner, const std::string& name,
                                       const std::string& descriptor) const;
    Value invokeSpiderInit(ResolvedMethod method, const std::vector<Value>& args, bool application_hook = false);
    Value invokeByName(const std::string& class_name, const std::string& method_name,
                       const std::string& descriptor,
                       const std::vector<Value>& args = {});

    const DexBundle& dexBundle() const { return dex_bundle_; }
    void ensureClassInitialized(const std::string& class_name, JavaObject* defining_loader = nullptr);
    void initGuardHost();
    // Copy a quiescent host into a fresh interpreter for the same DEX bundle.
    // A failed copy must be discarded by the caller.
    bool copyHostTo(BytecodeInterpreter& target) const;

    // ---------------- 状态 ----------------

    bool hasError() const { return !execution().last_error.empty(); }
    const std::string& lastError() const { return execution().last_error; }
    void clearError() { execution().last_error.clear(); }
    // 丢弃未捕获的 Java 异常。宿主发起"尽力而为"的补偿调用（例如替壳层调用
    // AwInit.init）时必须成对调用，否则残留的 pending exception 会污染后续调用，
    // 表现为本来能加载的源突然初始化失败。
    void clearPendingException() {
        execution().pending_exception = Value();
        execution().exception_pending = false;
    }
    bool hasPendingException() const { return execution().exception_pending; }

    void setInstructionLimit(size_t limit) {
        instruction_limit_ = limit;
        execution().check_at = 0;
    }
    // Thread CPU time allowed between resetInstructionCount calls; 0 disables the check.
    void setCpuTimeLimit(int milliseconds) {
        cpu_limit_ticks_ = milliseconds > 0 ? static_cast<int64_t>(milliseconds) * 10000 : 0;
    }
    size_t instructionCount() const { return execution().instruction_count; }
    void resetInstructionCount();
    bool sawEmptyHttpResponse() const { return execution().empty_http_response; }
    long lastHttpErrorStatus() const { return execution().last_http_error_status; }
    bool sawHttpRejection() const { return execution().http_rejected; }
    bool sawUnpresentedChoiceDialog() const { return execution().unpresented_choice_dialog; }

    // Values owned by host code that must survive garbage collection (for example the Spider
    // instance). The pointer must stay valid until removeRoot.
    void addRoot(const Value* root) override;
    void setGcThreshold(size_t bytes) { gc_threshold_bytes_ = bytes; }
    void removeRoot(const Value* root) override;

    StackMachine& stack() { return execution().stack; }
    const StackMachine& stack() const { return execution().stack; }

    // ---------------- InterpreterHost ----------------

    JavaObject* newObject(const std::string& class_name) override;
    JavaObject* newJsonObject(const std::string& descriptor) override;
    JavaArray* newTypedArray(const std::string& descriptor, size_t size) override;
    JavaList* newList() override;
    JavaMap* newMap() override;
    JavaArray* newArray(ValueType type, size_t size) override;
    JavaStringBuilder* newStringBuilder(const std::string& initial) override;
    Value classObject(const std::string& descriptor) override;
    Value internString(const Value& value) override;
    Value classObject(const std::string& descriptor, JavaObject* defining_loader) override;
    Value systemClassLoader() override;
    std::vector<Value> resourceLoaders(const Value& loader, const std::string& name) override;
    Value openLoaderResource(const Value& loader, const std::string& name, bool local = false) override;
    void resolveClass(const Value& klass) override;

    Value callMethod(const std::string& class_name, const std::string& method_name,
                     const std::string& descriptor,
                     const std::vector<Value>& args) override;
    Value callInterfaceMethod(const std::string& owner, const std::string& name,
                              const std::string& descriptor, const std::vector<Value>& args) override;
    bool hasGuestCallback(JavaObject* receiver, const char* owner, const char* name,
                          const char* descriptor) const override;
    bool callObjectOverride(const char* name, const char* descriptor,
                            const std::vector<Value>& args, Value& result) override;
    bool callFailed() const override { return execution().exception_pending || hasError(); }
    void closeResource(const Value& resource) override;
    void recordEmptyHttpResponse() override { execution().empty_http_response = true; }
    void recordUnpresentedChoiceDialog() override { execution().unpresented_choice_dialog = true; }
    void recordHttpStatus(long status) override {
        execution().last_http_error_status = status >= 400 ? status : 0;
        if (status == 401 || status == 403 || status == 429) execution().http_rejected = true;
    }
    Value loadClass(const Value& loader, const Value& name, bool resolve) override;
    Value findLoadedClass(const Value& loader, const Value& name) override;
    Value findClass(const Value& loader, const Value& name) override;

    void throwException(const std::string& class_name, const std::string& message) override;
    bool removeEldestMapEntry(JavaMap& map, const Value& entry) override;
    Value withMonitor(JavaObject* object, const std::function<Value()>& operation) override;
    void runListenerAccept(const std::function<void()>& wait) override;
    void runBlockingIo(const std::function<void()>& operation, bool transport = false) override;
    void setApplication(Value application);
    Value spiderApi() override { return spider_api_; }
    Value systemDns() override;
    Value safeDns() override;
    void bindSpiderDialog(const SpiderContext& context);
    void bindSpiderSiteKey(JavaObject& object);
    Value spiderDialog(const Value& spec, const Value& callback) override;
    size_t dialogGeneration() const { return dialog_generation_; }
    Value application() const override { return application_; }
    Value defaultCharset() override;
    Value jsonNull() override;
    Value emptyList() override;
    Value emptyMap() override;
    std::vector<JavaJsonField> jsonFields(const std::string& descriptor) const override;
    std::string genericSuperclass(const std::string& descriptor) const override;

    ObjectHeap& heap() override { return heap_; }
    Value boxedByte(int8_t value) override;

private:
    Value application_;
    Value spider_api_;
    Value system_dns_;
    Value safe_dns_;
    std::shared_ptr<SpiderDialogState> dialogs_;
    std::string spider_key_;
    Value dex_native_loader_;
    struct JavaThreadTask;
    struct ExecutionState {
        JavaThreadTask* worker_task = nullptr;
        Value current_thread;
        StackMachine stack;
        std::string last_error;
        Value pending_exception;
        bool exception_pending = false;
        bool empty_http_response = false;
        bool unpresented_choice_dialog = false;
        long last_http_error_status = 0;
        bool http_rejected = false;
        size_t instruction_count = 0;
        int64_t cpu_start_ticks = -1;  // thread CPU time at resetInstructionCount, 100 ns units
        bool cpu_exceeded = false;     // every frame stops once the CPU budget is spent
        // execute() takes its periodic path (budget, yield, CPU sample) when instruction_count
        // reaches check_at; 0 forces it on the next instruction.
        size_t check_at = 0;
        size_t next_cpu_check = 0;
        // Host code holding references the collector cannot see; collection waits while > 0.
        size_t gc_blockers = 0;
        size_t jni_depth = 0;
        // Set by invokeAt right before invoke(); runFrame marks the pushed frame managed.
        bool managed_call_pending = false;
        // Argument vectors built by forwarding shims for the duration of the forwarded call.
        std::vector<const std::vector<Value>*> rooted_arguments;
        size_t handle_depth = 0;
        size_t initialization_depth = 0;
        std::unique_lock<std::mutex>* lock = nullptr;
        std::unordered_map<JavaObject*, Value> thread_locals;
        // Argument vectors reused by call depth; deque keeps references valid as it grows.
        std::deque<std::vector<Value>> argument_pool;
    };

    struct JavaThreadTask {
        std::thread native;
        bool finished = false;
        bool blocking_io = false;
        bool blocking_transport = false;
        bool waiting_listener_daemon = false;
        bool application_thread = false;
        bool session_init_transport = false;
        std::chrono::steady_clock::time_point android_sleep_until{};
        JavaObject* active_future = nullptr;
        // 普通线程继承创建者的调用，线程池则在每个 Job 上单独绑定。
        TransportTraceRef transport_trace;
#ifdef _WIN32
        void* transport_stop_event = nullptr;
        std::atomic<std::chrono::steady_clock::duration::rep> transport_progress{0};
#endif
        JavaObject* executor = nullptr;
    };
    struct ExecutorPool {
        struct Job {
            JavaObject* future;
            std::chrono::steady_clock::time_point due{};
            std::chrono::nanoseconds interval{};
            bool fixed_rate = false;
            TransportTraceRef transport_trace;
        };
        size_t limit = 0;
        size_t workers = 0;
        bool shutdown = false;
        bool scheduled = false;
        bool scoped_stop = false;
        uint64_t result_consumed_in = 0;
        std::deque<Job> pending;
    };
    struct CompletionQueue {
        JavaObject* executor;
        std::deque<Value> completed;
    };

    struct Monitor {
        Value receiver; // Keep the identity alive while held or waiting.
        std::thread::id owner;
        size_t depth = 0;
        std::vector<bool*> waiters;
    };

    class ExecutionScope {
    public:
        explicit ExecutionScope(BytecodeInterpreter& interpreter);
        ~ExecutionScope();
    private:
        BytecodeInterpreter& interpreter_;
        ExecutionState& state_;
        std::unique_lock<std::mutex> lock_;
    };

    ExecutionState& execution() {
        return worker_interpreter_ == this ? *worker_state_ : main_execution_;
    }
    const ExecutionState& execution() const {
        return worker_interpreter_ == this ? *worker_state_ : main_execution_;
    }
    void yieldExecution();
    void finishExecution();
    uint64_t execution_generation_ = 0;
    bool application_hook_scope_ = false;
    bool spider_init_scope_ = false;
    Value dispatchThread(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value dispatchThreadLocal(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    bool awaitConcurrent(const std::function<bool()>& ready, const Value* duration, const Value* unit);
    Value dispatchSynchronizer(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value dispatchBlockingQueue(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value dispatchExecutor(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    bool startThread(JavaObject* receiver, JavaObject* executor = nullptr);
    Value submitExecutorTask(JavaObject* executor, JavaObject* completion, const Value& target,
                             bool runnable, std::chrono::nanoseconds delay = {},
                             std::chrono::nanoseconds interval = {}, bool fixed_rate = false,
                             bool scheduled = false, bool execute_only = false);
    void runExecutor(JavaObject* executor);
    void runExecutorTask(JavaObject* future);
    void cancelExecutorFuture(JavaObject* future, bool interrupt);
    Value timeUnit(const std::string& name);
    void runThread(JavaThreadTask& task, JavaObject* receiver);
    bool enterMonitor(const Value& receiver);
    bool exitMonitor(const Value& receiver);
    bool enterMonitor(JavaObject* object) { return enterMonitor(Value::makeObject(object)); }
    bool exitMonitor(JavaObject* object) { return exitMonitor(Value::makeObject(object)); }
    static thread_local ExecutionState* worker_state_;
    static thread_local BytecodeInterpreter* worker_interpreter_;

    enum class InvokeKind {
        Virtual,
        Super,
        Direct,
        Static,
        Interface
    };

    Value runFrame(const DexFile& dex, const MethodInfo& method, const std::vector<Value>& args,
                   JavaObject* defining_loader = nullptr, bool managed = false, bool unresolved_static = false);
    // Returns nullptr when collection is safe, otherwise the reason it must wait.
    const char* garbageCollectionBlocker(const ExecutionState& state) const;
    void collectGarbage();
    void markRoots(HeapTracer& tracer) const;
    Value execute(CallFrame& frame);
    Value invokeAt(const DecodedInstruction& insn, InvokeKind kind, CallFrame& frame);
    bool tryNativeHtmlParse(const MethodInfo& method, const std::vector<Value>& args,
                            JavaObject* defining_loader, Value& result);
    bool tryNativeHtmlStaticSelector(const MethodInfo& method, const std::vector<Value>& args,
                                     Value& result);
    bool tryNativeHtmlMethod(const MethodInfo& method, const std::vector<Value>& args,
                             Value& result);
    Value invokeCustom(const DecodedInstruction& insn, CallFrame& frame);
    Value invokePolymorphic(const DecodedInstruction& insn, CallFrame& frame);
    Value invokeHandle(const Value& handle, const MethodPrototype& prototype,
                       const std::vector<Value>& args, bool exact);
    Value makeMethodHandle(const DexFile& dex, uint32_t index);
    Value makeMethodHandle(const DexFile& dex, DexMethodHandle handle);
    Value makeMethodType(MethodPrototype prototype);
    Value primitiveClass(const std::string& wrapper);
    Value byteOrder(bool little);
    Value serializedLambda(const Value& value) override;
    Value restoreSerializedLambda(const Value& value) override;
    bool jsonTargetDescriptor(const Value& type, std::string& descriptor) override;
    Value invokeDynamicBuiltin(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value invokeReflection(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value invokeAnnotation(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    Value annotationValue(const DexFile& dex, const DexAnnotationValue& value,
                          const std::string& descriptor, JavaObject* loader);
    Value parseGenericType(std::string_view& signature, JavaObject* loader,
                           JavaObject* declaration, unsigned depth = 0);
    Value classTypeVariable(JavaObject* declaration, std::string_view name);
    Value newReflectiveArray(const std::string& component, const std::vector<int32_t>& dimensions,
                             JavaObject* defining_loader);
    bool reflectionAccess(const std::string& caller, const std::string& owner,
                          uint32_t flags, const std::string& receiver,
                          JavaObject* owner_loader = nullptr,
                          JavaObject* receiver_loader = nullptr);
    Value accessVariable(const Value& receiver, const std::string& mode,
                         const MethodPrototype& prototype, const std::vector<Value>& args);
    bool dynamicInstanceOf(const Value& value, const std::string& type,
                           JavaObject* target_loader = nullptr);
    Value constantValue(const DexFile& dex, const DexConstant& constant,
                        JavaObject* initiating_loader = nullptr);
    Value boxedBoolean(bool value);
    Value invokeLambda(const MethodInfo& method, const std::vector<Value>& args, bool& handled);
    bool readDynamicArguments(const DecodedInstruction& insn, const CallFrame& frame,
                              const MethodPrototype& prototype, bool receiver, std::vector<Value>& args);
    bool adaptDynamicValue(const Value& input, const std::string& from, const std::string& to,
                           Value& output);
    bool dynamicTypeMatches(const std::string& from, const std::string& to) const;
    bool canAdaptDynamicType(const std::string& from, const std::string& to) const;
    void dynamicError(const CallFrame& frame, const DecodedInstruction& insn, const std::string& message);

    // used_handler receives the registry handler when the call reached BuiltinRegistry::find.
    Value dispatchBuiltin(const MethodInfo& method, const std::vector<Value>& args,
                          bool& handled, const NativeHandler** used_handler = nullptr);
    bool executionCheckpoint(CallFrame& frame);
    bool hostCastIdentity(const std::string& actual, const std::string& target);
    // Calls target with arguments the shim built itself. The arguments are traced for the
    // duration of the call, and the pushed frame is managed only when the shim's own call was.
    ResolvedMethod externalSpiderMethod(const DexFile& origin, const std::string& owner,
                                        const std::string& name, const std::string& descriptor) const;
    Value invokeSpiderBase(const MethodInfo& method, const std::vector<Value>& args, bool managed,
                           JavaObject* defining_loader);
    Value spiderHttpClient(JavaObject* defining_loader);
    std::string staticFieldOwner(const std::string& owner, const std::string& name, const std::string& type) const;
    Value forwardCall(ResolvedMethod target, const std::vector<Value>& args, bool managed);
    Value getDexNativeSpider(const std::vector<Value>& args);
    // 标准密码学 native 兜底：加固壳把 md5/sha/hmac/aes 等标准算法放进随包 ARM64 库
    // 并用 RegisterNatives 注册；DEX 里只有 native 声明。引擎已有等价实现时，按
    // 「方法名 + 签名」识别算法语义后直接计算，避免缺少壳私有库就整站失败。
    // 未识别时返回空 Value（调用方继续走原有的 UnsatisfiedLinkError 路径）。
    Value dispatchStandardCryptoNative(const MethodInfo& method, const std::vector<Value>& args);

    // 异常处理：返回 true 表示已被本帧的 try 块捕获
    bool handleException(CallFrame& frame);
    bool exceptionMatches(const Value& exception, const std::string& catch_type,
                          JavaObject* defining_loader);

    const std::string& classNameOf(const Value& value) const;
    Value classObjectFromLoader(const std::string& descriptor, JavaObject* initiating_loader);
    Value classObjectForLoader(const std::string& descriptor, const Value& loader);
    JavaObject* currentClassLoader();
    JavaObject* loaderForClassName(const std::string& descriptor, JavaObject* initiating_loader);
    const DexBundle& bundleForDefinition(JavaObject* loader, const std::string& descriptor) const;
    JavaObject* loaderForClassObject(const JavaObject* klass) const;
    JavaObject* newObjectForLoader(const std::string& class_name, JavaObject* defining_loader);
    Value& staticField(const std::string& class_name, const std::string& field_name,
                       JavaObject* defining_loader = nullptr);
    std::string classStateKey(const std::string& class_name, JavaObject* defining_loader);
    const std::string& instanceFieldKey(const DexFile& dex, uint32_t index);
    JavaObject* asJavaObject(const Value& value) const;

    void setError(const std::string& message);
    void reportUncaughtException();
    Value makeExceptionValue(const std::string& class_name, const std::string& message);

    const DexBundle& dex_bundle_;
    ObjectHeap& heap_;
    ExecutionState main_execution_;
    std::mutex execution_mutex_;
    size_t dialog_generation_ = 0;
    std::condition_variable thread_finished_;
    std::unordered_map<JavaObject*, std::unique_ptr<JavaThreadTask>> threads_;
    struct Transfer {
        bool producer;
        Value item;
        bool matched = false;
    };
    // Waiters are stack-owned, registered only during a wait under execution_mutex_.
    std::unordered_map<JavaObject*, std::deque<Transfer*>> transfers_;
    std::unordered_map<JavaObject*, ExecutorPool> executor_pools_;
    std::unordered_map<JavaObject*, CompletionQueue> completion_queues_;
    std::unordered_map<const void*, Monitor> monitors_;
    std::unordered_map<std::string, Value> interned_strings_;
    std::unordered_map<std::string, Value> bootstrap_class_objects_;
    std::unordered_map<JavaObject*, std::unordered_map<std::string, Value>> class_objects_;
    std::unordered_map<JavaObject*, std::unordered_map<std::string, Value>> loaded_classes_;
    std::unordered_set<const ClassInfo*> resolved_system_classes_;
    std::unordered_set<const ClassInfo*> initialized_system_classes_;
    std::unordered_map<const DexFieldId*, std::string> instance_field_keys_;
    std::unordered_map<const MethodInfo*, std::unordered_map<std::string, ResolvedMethod>> dispatch_targets_;
    std::unordered_map<JavaObject*, NativeHtmlNodeHandle> native_html_nodes_;
    std::unordered_map<JavaObject*, std::string> native_html_element_types_;
    std::unordered_map<const NativeHtmlTree*, std::unordered_map<lxb_dom_node*, JavaObject*>> native_html_wrappers_;
    std::unordered_map<JavaObject*, bool> native_html_attribute_maps_;
    struct InvokeCacheEntry {
        const MethodInfo* declared = nullptr;
        InvokeKind kind = InvokeKind::Virtual;
        std::string receiver;
        const NativeHandler* handler = nullptr;
        ResolvedMethod target;
        // System loader whose definition of target's class is already resolved.
        JavaObject* resolved_loader = nullptr;
        // Direct frame setup for a resolved DEX target; see prepareFastInvoke.
        bool fast = false;
        uint8_t arg_count = 0;
        uint8_t copy_count = 0;
        uint8_t src_slots[16] = {};
        uint16_t dst_slots[16] = {};
        MethodCode code;
        CallFrame::CachedInstruction* decoded = nullptr;
        // Static target whose class initialization already passed for resolved_loader.
        bool static_ready = false;
        // handler is a static builtin; it receives the declared class name.
        bool static_builtin = false;
    };
    struct HostCastEntry {
        const std::string* target = nullptr;
        bool host = false;  // target's base component is primitive or outside the DEX
    };
    std::array<HostCastEntry, 512> host_casts_{};
    // Type descriptors (by DEX string address) that are not DEX classes and have finished
    // ensureClassInitialized; new-instance of these needs neither loader lookup nor init.
    std::unordered_set<const std::string*> ready_host_types_;
    std::array<JavaObject*, 256> byte_boxes_{};
    void prepareFastInvoke(InvokeCacheEntry& entry, const DecodedInstruction& insn);
    bool tryFastInvoke(InvokeCacheEntry& entry, const DecodedInstruction& insn, CallFrame& caller,
                       Value& result);
    std::array<InvokeCacheEntry, 256> invoke_cache_{};
    // Decoded instructions per code item. Execution is serialized by execution_mutex_.
    std::unordered_map<const uint16_t*, std::unique_ptr<CallFrame::CachedInstruction[]>> decoded_methods_;
    std::unordered_map<std::string, Value> dex_native_spiders_;
    std::unordered_set<std::string> dex_native_constructing_;
    bool stopping_threads_ = false;
    size_t running_threads_ = 0;

    std::unordered_map<std::string, Value> static_fields_;
    struct StaticReadEntry {
        const DexFieldId* field = nullptr;
        const Value* slot = nullptr;
    };
    std::array<StaticReadEntry, 128> system_static_reads_{};
    // The execution lock is held throughout class initialization (including worker I/O).
    // Only recursive uses by the initializing thread may see a class in progress.
    std::unordered_set<std::string> initializing_classes_;
    std::unordered_map<std::string, Value> failed_initializations_;
    std::unordered_set<std::string> initialized_classes_;
    // Static methods whose class passed ensureClassInitialized for a loader. Initialization
    // state never reverts, so later calls with the same method and loader skip the check.
    struct StaticInitKey {
        const MethodInfo* method;
        JavaObject* loader;
        bool operator==(const StaticInitKey& other) const {
            return method == other.method && loader == other.loader;
        }
    };
    struct StaticInitHash {
        size_t operator()(const StaticInitKey& key) const {
            return std::hash<const void*>()(key.method) * 31 + std::hash<const void*>()(key.loader);
        }
    };
    std::unordered_set<StaticInitKey, StaticInitHash> initialized_static_methods_;
    std::unordered_map<JavaObject*,
        std::unordered_map<const MethodInfo*, std::unordered_map<uint32_t, Value>>> linked_call_sites_;

    std::vector<const Value*> external_roots_;
    size_t gc_backoff_bytes_ = 0;              // extra allocation before retrying an incomplete mark
    size_t gc_threshold_bytes_ = 32u << 20;
    size_t gc_deferred_logged_ = 0;            // allocation level at the last "deferred" log
    size_t instruction_limit_ = 20'000'000;   // 防止死循环拖死宿主
    int64_t cpu_limit_ticks_ = 0;              // 100 ns units, 0 = unlimited
};

} // namespace tvbox
