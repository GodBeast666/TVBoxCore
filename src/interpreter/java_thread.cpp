#include "interpreter/bytecode_interpreter.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <system_error>

#include "utils/logger.h"

namespace tvbox {

namespace {
constexpr char kThread[] = "Ljava/lang/Thread;";
constexpr char kRunnable[] = "Ljava/lang/Runnable;";
constexpr char kThreadLocal[] = "Ljava/lang/ThreadLocal;";
constexpr char kSuppliedThreadLocal[] = "Ljava/lang/ThreadLocal$SuppliedThreadLocal;";
constexpr char kSupplierField[] = "java.lang.ThreadLocal.supplier";
constexpr char kTimeUnit[] = "Ljava/util/concurrent/TimeUnit;";
constexpr char kTimeScale[] = "nanosecondsPerUnit";
constexpr char kExecutors[] = "Ljava/util/concurrent/Executors;";
constexpr char kExecutor[] = "Ljava/util/concurrent/Executor;";
constexpr char kExecutorService[] = "Ljava/util/concurrent/ExecutorService;";
constexpr char kCompletionService[] = "Ljava/util/concurrent/CompletionService;";
constexpr char kExecutorCompletionService[] = "Ljava/util/concurrent/ExecutorCompletionService;";
constexpr char kFuture[] = "Ljava/util/concurrent/Future;";
constexpr char kFutureTask[] = "Ljava/util/concurrent/FutureTask;";
constexpr char kExecutionException[] = "Ljava/util/concurrent/ExecutionException;";
constexpr int64_t kNanosPerSecond = 1'000'000'000;
struct TimeScale {
    const char* name;
    const char* conversion;
    int64_t nanoseconds;
};
constexpr TimeScale kTimeScales[] = {
    {"NANOSECONDS", "toNanos", 1},
    {"MICROSECONDS", "toMicros", 1'000},
    {"MILLISECONDS", "toMillis", 1'000'000},
    {"SECONDS", "toSeconds", kNanosPerSecond},
    {"MINUTES", "toMinutes", 60 * kNanosPerSecond},
    {"HOURS", "toHours", 3'600 * kNanosPerSecond},
    {"DAYS", "toDays", 86'400 * kNanosPerSecond},
};
constexpr size_t kMaxWorkers = 16;
constexpr auto kWorkerDrainTimeout = std::chrono::seconds(5);

int64_t convertTime(int64_t duration, int64_t source, int64_t target) {
    if (source <= target) return duration / (target / source);
    const int64_t multiplier = source / target;
    if (duration > std::numeric_limits<int64_t>::max() / multiplier) {
        return std::numeric_limits<int64_t>::max();
    }
    if (duration < std::numeric_limits<int64_t>::min() / multiplier) {
        return std::numeric_limits<int64_t>::min();
    }
    return duration * multiplier;
}
}

thread_local BytecodeInterpreter::ExecutionState* BytecodeInterpreter::worker_state_ = nullptr;
thread_local BytecodeInterpreter* BytecodeInterpreter::worker_interpreter_ = nullptr;


BytecodeInterpreter::ExecutionScope::ExecutionScope(BytecodeInterpreter& interpreter)
    : interpreter_(interpreter), state_(interpreter.execution()), lock_(interpreter.execution_mutex_, std::defer_lock) {
    if (state_.lock == nullptr) {
        lock_.lock();
        state_.lock = &lock_;
    }
}

BytecodeInterpreter::ExecutionScope::~ExecutionScope() {
    if (!lock_.owns_lock()) return;
    if (worker_interpreter_ != &interpreter_) interpreter_.finishExecution();
    state_.lock = nullptr;
}

void BytecodeInterpreter::yieldExecution() {
    auto& state = execution();
    if (!state.lock || state.initialization_depth || running_threads_ == 0) return;
    state.lock->unlock();
    std::this_thread::yield();
    state.lock->lock();
}

void BytecodeInterpreter::runBlockingIo(const std::function<void()>& operation) {
    auto& state = execution();
    if (worker_interpreter_ != this || !state.lock || state.initialization_depth) {
        operation();
        return;
    }
    auto& lock = *state.lock;
    auto& task = *state.worker_task;
    struct Relock {
        std::unique_lock<std::mutex>& lock;
        JavaThreadTask& task;
        ~Relock() { lock.lock(); task.blocking_io = false; }
    } relock{lock, task};
    task.blocking_io = true;
    lock.unlock();
    operation();
}

void BytecodeInterpreter::finishExecution() {
    // Valid bytecode releases its monitors on every exit. Reclaim any left by a failed host call.
    const auto owner = std::this_thread::get_id();
    for (auto monitor = monitors_.begin(); monitor != monitors_.end();) {
        if (monitor->second.owner == owner) {
            if (monitor->second.waiters.empty()) {
                monitor = monitors_.erase(monitor);
                continue;
            }
            monitor->second.owner = {};
            monitor->second.depth = 0;
        }
        ++monitor;
    }
    if (threads_.empty()) return;
    thread_finished_.notify_all();
    auto& lock = *main_execution_.lock;
    while (!thread_finished_.wait_for(lock, kWorkerDrainTimeout, [&] { return running_threads_ == 0; })) {
        // shutdown() lets accepted calls finish, including I/O with its own timeout.
        // Keep the heap alive until join; a slow remaining request must not replace the Spider result.
        bool orderly = true;
        size_t pending_io = 0;
        for (const auto& entry : threads_) {
            const auto& task = *entry.second;
            if (task.finished) continue;
            const auto pool = executor_pools_.find(task.executor);
            if (pool == executor_pools_.end() || !pool->second.shutdown) orderly = false;
            if (task.blocking_io) ++pending_io;
        }
        if (orderly && pending_io != 0) {
            TVBOX_LOGD("interpreter", "draining shutdown executor: %zu worker(s) in blocking I/O", pending_io);
            continue;
        }
        stopping_threads_ = true;
        thread_finished_.notify_all();
        setError("Java worker did not finish before the host call ended");
        thread_finished_.wait(lock, [&] { return running_threads_ == 0; });
        break;
    }
    for (auto& entry : threads_) {
        auto& native = entry.second->native;
        if (!native.joinable()) continue;
        native.join();
    }
    threads_.clear();
    stopping_threads_ = false;
}

bool BytecodeInterpreter::enterMonitor(JavaObject* object) {
    if (!object) {
        throwException("Ljava/lang/NullPointerException;", "monitor receiver");
        return false;
    }
    const auto owner = std::this_thread::get_id();
    const auto available = [&] {
        const auto monitor = monitors_.find(object);
        return monitor == monitors_.end() || monitor->second.depth == 0 || monitor->second.owner == owner;
    };
    if (!available() && (execution().initialization_depth != 0 ||
        !thread_finished_.wait_for(*execution().lock, kWorkerDrainTimeout,
                                   [&] { return available() || stopping_threads_; }) || !available())) {
        throwException("Ljava/lang/IllegalMonitorStateException;", "monitor acquisition timed out");
        return false;
    }
    auto& monitor = monitors_[object];
    monitor.owner = owner;
    ++monitor.depth;
    return true;
}

bool BytecodeInterpreter::exitMonitor(JavaObject* object) {
    if (!object) {
        throwException("Ljava/lang/NullPointerException;", "monitor receiver");
        return false;
    }
    const auto monitor = monitors_.find(object);
    if (monitor == monitors_.end() || monitor->second.depth == 0 || monitor->second.owner != std::this_thread::get_id()) {
        throwException("Ljava/lang/IllegalMonitorStateException;", "monitor is not held by this thread");
        return false;
    }
    if (--monitor->second.depth == 0) {
        monitor->second.owner = {};
        if (monitor->second.waiters.empty()) monitors_.erase(monitor);
        thread_finished_.notify_all();
    }
    return true;
}

void BytecodeInterpreter::runThread(JavaThreadTask& task, JavaObject* receiver) {
    ExecutionState state;
    state.worker_task = &task;
    worker_state_ = &state;
    worker_interpreter_ = this;
    {
        ExecutionScope scope(*this);
        try {
            if (task.executor) {
                runExecutor(task.executor);
            } else if (!stopping_threads_) {
                const auto run = dex_bundle_.findMethod(receiver->class_name, "run", "()V");
                if (run && run.method->hasCode()) invoke(run, {Value::makeObject(receiver)});
                else {
                    MethodInfo method;
                    method.class_name = kThread;
                    method.name = "run";
                    method.descriptor = "()V";
                    bool handled = false;
                    dispatchThread(method, {Value::makeObject(receiver)}, handled);
                }
            }
        } catch (...) {
            TVBOX_LOGW("interpreter", "Java worker aborted with a native exception");
        }
        for (auto monitor = monitors_.begin(); monitor != monitors_.end();) {
            if (monitor->second.owner == std::this_thread::get_id()) {
                if (monitor->second.waiters.empty()) {
                    monitor = monitors_.erase(monitor);
                    continue;
                }
                monitor->second.owner = {};
                monitor->second.depth = 0;
            }
            ++monitor;
        }
        task.finished = true;
        --running_threads_;
        thread_finished_.notify_all();
    }
    worker_interpreter_ = nullptr;
    worker_state_ = nullptr;
}

bool BytecodeInterpreter::startThread(JavaObject* receiver, JavaObject* executor) {
    for (auto entry = threads_.begin(); entry != threads_.end();) {
        if (!entry->second->finished) {
            ++entry;
            continue;
        }
        entry->second->native.join();
        entry = threads_.erase(entry);
    }
    if (stopping_threads_ || running_threads_ >= kMaxWorkers) return false;
    auto task = std::make_unique<JavaThreadTask>();
    task->executor = executor;
    auto* worker = task.get();
    threads_.emplace(receiver, std::move(task));
    try {
        worker->native = std::thread(&BytecodeInterpreter::runThread, this, std::ref(*worker), receiver);
    } catch (const std::system_error&) {
        threads_.erase(receiver);
        return false;
    }
    ++running_threads_;
    return true;
}

Value BytecodeInterpreter::submitExecutorTask(JavaObject* executor, JavaObject* completion,
                                              const Value& target, bool runnable) {
    const Value null = Value::makeObject(nullptr);
    if (!asJavaObject(target)) {
        throwException("Ljava/lang/NullPointerException;", "Executor task");
        return null;
    }
    auto& pool = executor_pools_.at(executor);
    if (pool.shutdown || stopping_threads_) {
        throwException("Ljava/util/concurrent/RejectedExecutionException;", "Executor has shut down");
        return null;
    }
    if (pool.workers < pool.limit && running_threads_ < kMaxWorkers) {
        auto* worker = newObject(kThread);
        if (worker && startThread(worker, executor)) ++pool.workers;
    }
    if (pool.workers == 0) {
        throwException("Ljava/util/concurrent/RejectedExecutionException;", "No native Java worker available");
        return null;
    }
    auto* future = newObject(kFutureTask);
    if (!future) {
        throwException("Ljava/lang/OutOfMemoryError;", "Executor FutureTask");
        return null;
    }
    future->setField("target", target);
    future->setField("runnable", Value::makeBool(runnable));
    future->setField("completion", Value::makeObject(completion));
    pool.pending.push_back(future);
    return Value::makeObject(future);
}

void BytecodeInterpreter::runExecutor(JavaObject* executor) {
    auto& pool = executor_pools_.at(executor);
    while (!pool.pending.empty()) {
        auto* future = pool.pending.front();
        pool.pending.pop_front();
        if (stopping_threads_) future->setField("cancelled", Value::makeBool(true));
        if (!future->getField("cancelled").asBool()) runExecutorTask(future);
        future->setField("done", Value::makeBool(true));
        if (auto* completion = asJavaObject(future->getField("completion"))) {
            completion_queues_.at(completion).completed.push_back(Value::makeObject(future));
        }
        thread_finished_.notify_all();
        yieldExecution();
    }
    --pool.workers;
}

void BytecodeInterpreter::runExecutorTask(JavaObject* future) {
    const Value receiver = future->getField("target");
    const bool runnable = future->getField("runnable").asBool();
    MethodInfo call;
    call.class_name = runnable ? kRunnable : "Ljava/util/concurrent/Callable;";
    call.name = runnable ? "run" : "call";
    call.descriptor = runnable ? "()V" : "()Ljava/lang/Object;";
    try {
        bool lambda = false;
        Value result = invokeLambda(call, {receiver}, lambda);
        if (!lambda) {
            const auto target = dex_bundle_.findMethod(classNameOf(receiver), call.name, call.descriptor);
            if (target) result = invoke(target, {receiver});
            else throwException("Ljava/lang/AbstractMethodError;", call.class_name + "->" + call.name);
        }
        if (execution().exception_pending) future->setField("failure", execution().pending_exception);
        else if (hasError()) future->setField("failure", makeExceptionValue("Ljava/lang/IllegalStateException;", lastError()));
        else if (!stopping_threads_) future->setField("result", runnable ? Value::makeObject(nullptr) : result);
        else future->setField("cancelled", Value::makeBool(true));
    } catch (...) {
        future->setField("failure", makeExceptionValue("Ljava/lang/IllegalStateException;", "Native executor task failed"));
    }
    execution().exception_pending = false;
    execution().pending_exception = Value();
    clearError();
    resetInstructionCount();
}

Value BytecodeInterpreter::dispatchExecutor(const MethodInfo& method, const std::vector<Value>& args,
                                            bool& handled) {
    const auto& owner = method.class_name;
    const auto& name = method.name;
    const auto& signature = method.descriptor;
    const Value null = Value::makeObject(nullptr);
    handled = false;
    if (owner.compare(0, 22, "Ljava/util/concurrent/") != 0) return Value();
    handled = true;
    constexpr char kSubmit[] = "(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;";
    constexpr char kSubmitRunnable[] = "(Ljava/lang/Runnable;)Ljava/util/concurrent/Future;";

    if (owner == kExecutors && name == "newFixedThreadPool" &&
        signature == "(I)Ljava/util/concurrent/ExecutorService;" && args.size() == 1) {
        const auto requested = args[0].asInt();
        if (requested <= 0) {
            throwException("Ljava/lang/IllegalArgumentException;", "Thread pool size must be positive");
            return null;
        }
        auto* executor = newObject(kExecutorService);
        if (!executor) {
            throwException("Ljava/lang/OutOfMemoryError;", "ExecutorService");
            return null;
        }
        executor_pools_[executor].limit = std::min(static_cast<size_t>(requested), kMaxWorkers);
        return Value::makeObject(executor);
    }

    auto* receiver = args.empty() ? nullptr : asJavaObject(args[0]);
    if (owner == kExecutionException && name == "getCause" && signature == "()Ljava/lang/Throwable;" && receiver) {
        return receiver->getField("cause");
    }
    if (owner == kExecutorCompletionService || owner == kCompletionService) {
        if (name == "<init>" && signature == "(Ljava/util/concurrent/Executor;)V" && args.size() == 2) {
            auto* executor = asJavaObject(args[1]);
            if (!executor) throwException("Ljava/lang/NullPointerException;", "CompletionService executor");
            else if (executor_pools_.find(executor) == executor_pools_.end()) {
                throwException("Ljava/lang/UnsupportedOperationException;", "Unsupported CompletionService executor");
            } else completion_queues_.insert_or_assign(receiver, CompletionQueue{executor, {}});
            return Value();
        }
        auto entry = completion_queues_.find(receiver);
        if (entry != completion_queues_.end()) {
            auto& queue = entry->second;
            if (name == "submit" && signature == kSubmit && args.size() == 2) {
                return submitExecutorTask(queue.executor, receiver, args[1], false);
            }
            if ((name == "take" || name == "poll") && signature == "()Ljava/util/concurrent/Future;") {
                if (queue.completed.empty() && name == "take") {
                    if (execution().initialization_depth || !thread_finished_.wait_for(*execution().lock,
                        kWorkerDrainTimeout, [&] { return !queue.completed.empty() || stopping_threads_; }) ||
                        queue.completed.empty()) {
                        throwException("Ljava/lang/InterruptedException;", "CompletionService.take reached the host worker limit");
                        return null;
                    }
                }
                if (queue.completed.empty()) return null;
                Value future = std::move(queue.completed.front());
                queue.completed.pop_front();
                return future;
            }
        }
    }

    if ((owner == kExecutorService || owner == kExecutor) && receiver) {
        const auto entry = executor_pools_.find(receiver);
        if (entry != executor_pools_.end()) {
            auto& pool = entry->second;
            if (name == "submit" && (signature == kSubmit || signature == kSubmitRunnable) && args.size() == 2) {
                return submitExecutorTask(receiver, nullptr, args[1], signature == kSubmitRunnable);
            }
            if (name == "shutdown" && signature == "()V") {
                pool.shutdown = true;
                thread_finished_.notify_all();
                return Value();
            }
            if (name == "isShutdown" && signature == "()Z") return Value::makeBool(pool.shutdown);
            const auto terminated = [&] { return pool.shutdown && pool.workers == 0; };
            if (name == "isTerminated" && signature == "()Z") {
                return Value::makeBool(terminated());
            }
            if (name == "awaitTermination" && signature == "(JLjava/util/concurrent/TimeUnit;)Z" && args.size() == 3) {
                auto* unit = asJavaObject(args[2]);
                if (!unit) {
                    throwException("Ljava/lang/NullPointerException;", "ExecutorService.awaitTermination unit");
                    return Value();
                }
                const auto scale = unit->getField(kTimeScale).asLong();
                const auto requested = std::chrono::nanoseconds(convertTime(args[1].asLong(), scale, 1));
                const auto maximum = std::chrono::duration_cast<std::chrono::nanoseconds>(kWorkerDrainTimeout);
                if (!terminated() && requested.count() > 0 && !execution().initialization_depth) {
                    thread_finished_.wait_for(*execution().lock, std::min(requested, maximum),
                                              [&] { return terminated() || stopping_threads_; });
                }
                return Value::makeBool(terminated());
            }
        }
    }

    if ((owner == kFuture || owner == kFutureTask) && receiver && receiver->hasField("completion")) {
        const auto cancelled = [&] { return receiver->getField("cancelled").asBool(); };
        const auto done = [&] { return cancelled() || receiver->getField("done").asBool(); };
        if (name == "isDone" && signature == "()Z") return Value::makeBool(done());
        if (name == "isCancelled" && signature == "()Z") return Value::makeBool(cancelled());
        if (name == "cancel" && signature == "(Z)Z") {
            if (done()) return Value::makeBool(false);
            receiver->setField("cancelled", Value::makeBool(true));
            thread_finished_.notify_all();
            return Value::makeBool(true);
        }
        if (name == "get" && signature == "()Ljava/lang/Object;") {
            if (!done() && (execution().initialization_depth ||
                !thread_finished_.wait_for(*execution().lock, kWorkerDrainTimeout,
                                           [&] { return done() || stopping_threads_; }) || !done())) {
                throwException("Ljava/lang/InterruptedException;", "Future.get reached the host worker limit");
                return null;
            }
            if (cancelled()) {
                throwException("Ljava/util/concurrent/CancellationException;", "Future was cancelled");
                return null;
            }
            const Value failure = receiver->getField("failure");
            if (asJavaObject(failure)) {
                throwException(kExecutionException, "Executor task failed");
                if (auto* exception = asJavaObject(execution().pending_exception)) exception->setField("cause", failure);
                return null;
            }
            return receiver->getField("result");
        }
    }
    handled = false;
    return Value();
}

Value BytecodeInterpreter::timeUnit(const std::string& name) {
    for (const auto& unit : kTimeScales) {
        if (name != unit.name) continue;
        auto& value = staticField(kTimeUnit, name);
        if (value.type == ValueType::VOID) {
            auto* object = newObject(kTimeUnit);
            object->setField(kTimeScale, Value::makeLong(unit.nanoseconds));
            object->setField("name", Value::makeString(name));
            value = Value::makeObject(object);
        }
        return value;
    }
    return Value::makeObject(nullptr);
}

Value BytecodeInterpreter::dispatchThreadLocal(const MethodInfo& method, const std::vector<Value>& args,
                                               bool& handled) {
    handled = method.class_name == kThreadLocal || method.class_name == kSuppliedThreadLocal;
    if (!handled) return Value();

    const Value null = Value::makeObject(nullptr);
    const auto& signature = method.descriptor;
    const auto& name = method.name;
    if (name == "withInitial" && signature == "(Ljava/util/function/Supplier;)Ljava/lang/ThreadLocal;") {
        if (args.size() != 1 || args[0].isNull()) {
            throwException("Ljava/lang/NullPointerException;", "ThreadLocal supplier");
            return null;
        }
        auto* local = newObject(kSuppliedThreadLocal);
        local->setField(kSupplierField, args[0]);
        return Value::makeObject(local);
    }
    auto* receiver = args.empty() ? nullptr : asJavaObject(args.front());
    if (!receiver) {
        throwException("Ljava/lang/NullPointerException;", "ThreadLocal receiver");
        return null;
    }
    if (signature == "()V" && name == "<init>") return Value();
    if (signature == "()Ljava/lang/Object;" && name == "initialValue") return null;

    auto& values = execution().thread_locals;
    if (signature == "()V" && name == "remove") {
        values.erase(receiver);
        return Value();
    }
    if (signature == "(Ljava/lang/Object;)V" && name == "set" && args.size() == 2) {
        values.insert_or_assign(receiver, args[1]);
        return Value();
    }
    if (signature == "()Ljava/lang/Object;" && name == "get") {
        if (const auto entry = values.find(receiver); entry != values.end()) return entry->second;

        Value initial = null;
        if (receiver->hasField(kSupplierField)) {
            const Value supplier = receiver->getField(kSupplierField);
            MethodInfo get;
            get.class_name = "Ljava/util/function/Supplier;";
            get.name = "get";
            get.descriptor = "()Ljava/lang/Object;";
            bool lambda = false;
            initial = invokeLambda(get, {supplier}, lambda);
            if (!lambda) initial = invokeByName(classNameOf(supplier), get.name, get.descriptor, {supplier});
        } else if (const auto initializer = dex_bundle_.findMethod(receiver->class_name, "initialValue", signature);
                   initializer && initializer.method->hasCode()) {
            initial = invoke(initializer, {args.front()});
        }
        if (execution().exception_pending || hasError()) return null;
        values.insert_or_assign(receiver, initial);
        return initial;
    }
    handled = false;
    return Value();
}

Value BytecodeInterpreter::dispatchThread(const MethodInfo& method, const std::vector<Value>& args, bool& handled) {
    const Value executor = dispatchExecutor(method, args, handled);
    if (handled) return executor;
    const Value local = dispatchThreadLocal(method, args, handled);
    if (handled) return local;
    if (method.class_name == kTimeUnit && args.size() >= 2 && asJavaObject(args[0])) {
        const auto source = asJavaObject(args[0])->getField(kTimeScale).asLong();
        if (method.name == "convert" && method.descriptor == "(JLjava/util/concurrent/TimeUnit;)J") {
            handled = true;
            const auto* unit = args.size() >= 3 ? asJavaObject(args[2]) : nullptr;
            if (!unit) {
                throwException("Ljava/lang/NullPointerException;", "TimeUnit.convert unit");
                return Value();
            }
            const auto other = unit->getField(kTimeScale).asLong();
            if (source > 0 && other > 0) return Value::makeLong(convertTime(args[1].asLong(), other, source));
            throwException("Ljava/lang/IllegalArgumentException;", "Invalid TimeUnit");
            return Value();
        }
        if (method.descriptor == "(J)J") {
            for (const auto& unit : kTimeScales) {
                if (method.name != unit.conversion) continue;
                handled = true;
                if (source > 0) return Value::makeLong(convertTime(args[1].asLong(), source, unit.nanoseconds));
                throwException("Ljava/lang/IllegalArgumentException;", "Invalid TimeUnit");
                return Value();
            }
        }
    }
    if (method.class_name == "Ljava/lang/Object;" &&
        (method.name == "wait" || method.name == "notify" || method.name == "notifyAll")) {
        handled = true;
        auto* receiver = args.empty() ? nullptr : asJavaObject(args.front());
        if (!receiver) {
            throwException("Ljava/lang/NullPointerException;", "monitor receiver");
            return Value();
        }
        const auto monitor = monitors_.find(receiver);
        if (monitor == monitors_.end() || monitor->second.owner != std::this_thread::get_id()) {
            throwException("Ljava/lang/IllegalMonitorStateException;", "monitor is not held by this thread");
            return Value();
        }
        auto& state = monitor->second;
        if (method.name != "wait") {
            for (auto* notified : state.waiters) {
                if (*notified) continue;
                *notified = true;
                if (method.name == "notify") break;
            }
            thread_finished_.notify_all();
            return Value();
        }

        const auto millis = args.size() > 1 ? args[1].asLong() : 0;
        const auto nanos = args.size() > 2 ? args[2].asInt() : 0;
        if (millis < 0 || nanos < 0 || nanos > 999999) {
            throwException("Ljava/lang/IllegalArgumentException;", "Object.wait timeout");
            return Value();
        }
        if (execution().initialization_depth != 0) {
            throwException("Ljava/lang/IllegalThreadStateException;", "Object.wait during class initialization");
            return Value();
        }
        const auto depth = state.depth;
        bool notified = false;
        state.waiters.push_back(&notified);
        state.owner = {};
        state.depth = 0;
        thread_finished_.notify_all();
        const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(kWorkerDrainTimeout).count();
        const bool limited = (millis == 0 && nanos == 0) || millis >= maximum;
        const auto timeout = std::chrono::milliseconds(limited ? maximum : millis + (nanos != 0));
        const bool resumed = thread_finished_.wait_for(*execution().lock, timeout,
                                                        [&] { return notified || stopping_threads_; });
        if (!enterMonitor(receiver)) {
            state.waiters.erase(std::find(state.waiters.begin(), state.waiters.end(), &notified));
            return Value();
        }
        state.depth = depth;
        state.waiters.erase(std::find(state.waiters.begin(), state.waiters.end(), &notified));
        if ((!resumed && limited) || stopping_threads_) {
            throwException("Ljava/lang/InterruptedException;", "Object.wait reached the host worker limit");
        }
        return Value();
    }
    handled = method.class_name == kThread;
    if (!handled) return Value();
    const auto& name = method.name;
    if (name == "yield" && method.descriptor == "()V") {
        yieldExecution();
        return Value();
    }
    if (name == "sleep" && method.descriptor == "(J)V") {
        const auto millis = args.empty() ? 0 : args[0].asLong();
        if (millis >= 500) TVBOX_LOGD("interpreter", "Thread.sleep requested_ms=%lld", static_cast<long long>(millis));
        if (millis > 0) runBlockingIo([&] { std::this_thread::sleep_for(std::chrono::milliseconds(millis)); });
        return Value();
    }
    auto* receiver = args.empty() ? nullptr : asJavaObject(args.front());
    if (name == "<init>" && (method.descriptor == "()V" || method.descriptor == "(Ljava/lang/Runnable;)V")) {
        if (receiver && args.size() == 2) receiver->setField("java.lang.Thread.target", args[1]);
        return Value();
    }
    if (!receiver) {
        handled = false;
        return Value();
    }
    if (name == "run" && method.descriptor == "()V") {
        const Value target = receiver->getField("java.lang.Thread.target");
        if (!asJavaObject(target)) return Value();
        MethodInfo runnable;
        runnable.class_name = kRunnable;
        runnable.name = "run";
        runnable.descriptor = "()V";
        bool lambda = false;
        invokeLambda(runnable, {target}, lambda);
        if (!lambda) invoke(dex_bundle_.findMethod(classNameOf(target), "run", "()V"), {target});
        return Value();
    }
    if (name == "setDaemon" && method.descriptor == "(Z)V") {
        receiver->setField("java.lang.Thread.daemon", Value::makeBool(args.size() > 1 && args[1].asBool()));
        return Value();
    }
    if (name == "isDaemon" && method.descriptor == "()Z") {
        return receiver->getField("java.lang.Thread.daemon");
    }
    if (name == "setName" && method.descriptor == "(Ljava/lang/String;)V") {
        receiver->setField("java.lang.Thread.name", args.size() > 1 ? args[1] : Value::makeString(""));
        return Value();
    }
    if (name == "start" && method.descriptor == "()V") {
        if (receiver->getField("java.lang.Thread.started").asBool()) {
            throwException("Ljava/lang/IllegalThreadStateException;", "Java worker already started");
            return Value();
        }
        if (!startThread(receiver)) {
            throwException("Ljava/lang/OutOfMemoryError;", "Could not start Java worker");
            return Value();
        }
        receiver->setField("java.lang.Thread.started", Value::makeBool(true));
        return Value();
    }
    if ((name == "join" && method.descriptor == "()V") || (name == "isAlive" && method.descriptor == "()Z")) {
        const auto entry = threads_.find(receiver);
        auto* task = entry == threads_.end() ? nullptr : entry->second.get();
        if (name == "isAlive") return Value::makeBool(task && !task->finished);
        if (!task || task->finished) return Value();
        if (execution().initialization_depth || task->native.get_id() == std::this_thread::get_id()) {
            throwException("Ljava/lang/IllegalThreadStateException;", "Java worker cannot join here");
            return Value();
        }
        if (!thread_finished_.wait_for(*execution().lock, kWorkerDrainTimeout,
                                      [&] { return task->finished || stopping_threads_; })) {
            throwException("Ljava/lang/InterruptedException;", "Java worker join timed out");
        }
        return Value();
    }
    throwException("Ljava/lang/UnsupportedOperationException;", "Unsupported Thread method: " + name + method.descriptor);
    return Value();
}

} // namespace tvbox
