#include "interpreter/bytecode_interpreter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <system_error>

#include "utils/logger.h"
#include "http/cloud_cookies.h"
#include "http/worker_transport_stop.h"
#ifdef VOID
#undef VOID
#endif

namespace tvbox {

namespace {
constexpr char kThread[] = "Ljava/lang/Thread;";
constexpr char kSystemClock[] = "Landroid/os/SystemClock;";
constexpr char kRunnable[] = "Ljava/lang/Runnable;";
constexpr char kThreadFactory[] = "Ljava/util/concurrent/ThreadFactory;";
constexpr char kExecutorWorker[] = "tvbox.executor.worker";
constexpr char kExecutorFactory[] = "tvbox.executor.factory";
constexpr char kThreadLocal[] = "Ljava/lang/ThreadLocal;";
constexpr char kSuppliedThreadLocal[] = "Ljava/lang/ThreadLocal$SuppliedThreadLocal;";
constexpr char kSupplierField[] = "java.lang.ThreadLocal.supplier";
constexpr char kTimeUnit[] = "Ljava/util/concurrent/TimeUnit;";
constexpr char kTimeScale[] = "nanosecondsPerUnit";
constexpr char kExecutors[] = "Ljava/util/concurrent/Executors;";
constexpr char kExecutor[] = "Ljava/util/concurrent/Executor;";
constexpr char kThreadPool[] = "Ljava/util/concurrent/ThreadPoolExecutor;";
constexpr char kCallerRuns[] = "Ljava/util/concurrent/ThreadPoolExecutor$CallerRunsPolicy;";
constexpr char kAbort[] = "Ljava/util/concurrent/ThreadPoolExecutor$AbortPolicy;";
constexpr char kDiscard[] = "Ljava/util/concurrent/ThreadPoolExecutor$DiscardPolicy;";
constexpr char kSynchronous[] = "Ljava/util/concurrent/SynchronousQueue;";
constexpr char kLinked[] = "Ljava/util/concurrent/LinkedBlockingQueue;";
constexpr char kExecutorService[] = "Ljava/util/concurrent/ExecutorService;";
constexpr char kScheduledExecutor[] = "Ljava/util/concurrent/ScheduledExecutorService;";
constexpr char kScheduledFuture[] = "Ljava/util/concurrent/ScheduledFuture;";
constexpr char kCompletionService[] = "Ljava/util/concurrent/CompletionService;";
constexpr char kExecutorCompletionService[] = "Ljava/util/concurrent/ExecutorCompletionService;";
constexpr char kFuture[] = "Ljava/util/concurrent/Future;";
constexpr char kRunnableFuture[] = "Ljava/util/concurrent/RunnableFuture;";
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
constexpr auto kWorkerDrainTimeout = std::chrono::seconds(12);
using Clock = std::chrono::steady_clock;

Clock::time_point deadlineAfter(Clock::time_point start, std::chrono::nanoseconds delay) {
    const auto ticks = std::chrono::duration_cast<Clock::duration>(delay);
    return start > Clock::time_point::max() - ticks ? Clock::time_point::max() : start + ticks;
}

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
        if (worker_interpreter_ != &interpreter_) ++interpreter_.execution_generation_;
    }
}

BytecodeInterpreter::ExecutionScope::~ExecutionScope() {
    if (!lock_.owns_lock()) return;
    if (worker_interpreter_ != &interpreter_) {
        interpreter_.finishExecution();
        interpreter_.spider_init_scope_ = false;
        interpreter_.application_hook_scope_ = false;
    }
    state_.lock = nullptr;
}

void BytecodeInterpreter::yieldExecution() {
    auto& state = execution();
    if (!state.lock || state.initialization_depth || running_threads_ == 0) return;
    state.lock->unlock();
    std::this_thread::yield();
    state.lock->lock();
}

void BytecodeInterpreter::runBlockingIo(const std::function<void()>& operation, bool transport) {
    auto& state = execution();
    const bool worker = worker_interpreter_ == this;
    const bool unlock = worker && state.lock && !state.initialization_depth;
    if (transport && Logger::instance().level() <= LogLevel::Debug &&
        std::getenv("TVBOX_DIAG_TRANSPORT_CALLSITE") != nullptr) {
        const int depth = state.stack.depth();
        for (int offset = 0; offset < std::min(depth, 5); ++offset) {
            const auto* frame = state.stack.frameAt(static_cast<size_t>(depth - 1 - offset));
            const auto* method = frame->method;
            TVBOX_LOG_DEBUG("interpreter", "Java transport caller=%s->%s%s pc=%u worker=%d unlock=%d frame=%d",
                            method->class_name.c_str(), method->name.c_str(), method->descriptor.c_str(),
                            frame->pc, worker ? 1 : 0, unlock ? 1 : 0, offset);
        }
    }
    if (!unlock) {
        const auto started = worker && Logger::instance().level() <= LogLevel::Debug ? Clock::now() : Clock::time_point{};
        operation();
        if (started != Clock::time_point{}) {
            const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            if (ms >= 50) {
                TVBOX_LOG_DEBUG("interpreter", "Java worker locked I/O class_init=%d elapsed_ms=%.3f",
                                state.initialization_depth ? 1 : 0, ms);
            }
        }
        return;
    }
    auto& lock = *state.lock;
    auto& task = *state.worker_task;
    struct Relock {
        std::unique_lock<std::mutex>& lock;
        JavaThreadTask& task;
        ~Relock() { lock.lock(); task.blocking_io = task.blocking_transport = false; }
    } relock{lock, task};
    task.blocking_io = true;
    task.blocking_transport = transport;
#ifdef _WIN32
    task.transport_progress.store(0, std::memory_order_relaxed);
    // A plain startup thread may probe a local service and then fetch/retry
    // auxiliary data. Keep it owned by the session, just like a late download.
    // The first request and all explicit Thread.join calls still wait normally.
    if (transport && worker_loopback_connect_failed && spider_init_scope_ && !task.executor &&
        !task.application_thread && !task.session_init_transport) {
        task.session_init_transport = true;
        TVBOX_LOGD("interpreter", "retaining Spider init worker after loopback connect failure");
        thread_finished_.notify_all();
    }
    worker_loopback_connect_failed = false;
#endif
    lock.unlock();
    operation();
}

void BytecodeInterpreter::runListenerAccept(const std::function<void()>& wait) {
    auto& state = execution();
    auto* task = state.worker_task;
    auto* thread = asJavaObject(state.current_thread);
    if (worker_interpreter_ != this || !task || task->executor || !state.lock || state.initialization_depth ||
#ifdef _WIN32
        !task->transport_stop_event ||
#endif
        !thread || !thread->getField("java.lang.Thread.daemon").asBool()) {
        runBlockingIo(wait);
        return;
    }
    // The receiver/stack belong to this interpreter. Drop credentials inherited
    // from the host invocation before allowing its lifetime to end.
    CloudCookieScope::clearCurrent();
    task->waiting_listener_daemon = true;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{task->waiting_listener_daemon};
    thread_finished_.notify_all();
    runBlockingIo(wait);
}

BytecodeInterpreter::~BytecodeInterpreter() {
    std::unique_lock<std::mutex> lock(execution_mutex_);
    stopping_threads_ = true;
#ifdef _WIN32
    for (const auto& entry : threads_) {
        if (auto event = entry.second->transport_stop_event) SetEvent(event);
    }
#endif
    thread_finished_.notify_all();
    thread_finished_.wait(lock, [&] { return running_threads_ == 0; });
    for (auto& entry : threads_) {
        if (entry.second->native.joinable()) entry.second->native.join();
    }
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
    const auto drain_started = Logger::instance().level() <= LogLevel::Debug ? Clock::now() : Clock::time_point{};
    const auto workers_at_entry = running_threads_;
    size_t io_wait_intervals = 0;
    bool forced_stop = false;
    bool completion_grace_used = false;
    // Scheduled callbacks belong to the current host call. Do not retain a polling worker
    // (or a dialog / cookie context) after the Spider returns to its host.
    for (auto& entry : executor_pools_) {
        auto& pool = entry.second;
        if (pool.scheduled && pool.workers != 0) pool.scoped_stop = true;
    }
    thread_finished_.notify_all();
    auto& lock = *main_execution_.lock;
    constexpr auto kInitProgressWindow = std::chrono::seconds(3);
    constexpr auto kInitDrainLimit = std::chrono::seconds(35);
    const auto drain_start = Clock::now();
    const auto init_deadline = drain_start + kInitDrainLimit;
    const auto init_sleep_deadline = drain_start + std::chrono::seconds(8);
    bool init_sleep_grace_used = false;
    // Check at five seconds so short Android sleeps and active downloads can
    // use their own grace windows. Slow connections keep the 30s startup budget.
    const auto connection_deadline = drain_start + std::chrono::seconds(30);
    auto wait_interval = Clock::duration(spider_init_scope_ ? std::chrono::seconds(5) : kWorkerDrainTimeout);
    const auto retained = [](const JavaThreadTask& task) {
        return task.finished || task.application_thread || task.waiting_listener_daemon || task.session_init_transport;
    };
    const auto drained = [&] {
        return std::all_of(threads_.begin(), threads_.end(), [&](const auto& entry) {
            return retained(*entry.second);
        });
    };
    while (!thread_finished_.wait_for(lock, wait_interval, drained)) {
        // shutdown() lets accepted calls finish, including I/O with its own timeout.
        // Keep the heap alive until join; a slow remaining request must not replace the Spider result.
        bool orderly = true;
        bool draining_completion_transport = true;
        size_t pending_io = 0;
        size_t pending_completion_transport = 0;
        bool plain_init_workers = spider_init_scope_ && !callFailed();
        size_t progressing_init_downloads = 0;
        bool only_android_sleeps = spider_init_scope_ && !callFailed();
        bool only_short_android_sleeps = only_android_sleeps;
        const auto now = Clock::now();
        for (const auto& entry : threads_) {
            const auto& task = *entry.second;
            if (retained(task)) continue;
            only_android_sleeps = only_android_sleeps && !task.executor && task.android_sleep_until > now;
            only_short_android_sleeps = only_short_android_sleeps && only_android_sleeps &&
                task.android_sleep_until < init_sleep_deadline;
            const auto pool = executor_pools_.find(task.executor);
            if (pool == executor_pools_.end() || (!pool->second.shutdown && !pool->second.scoped_stop)) {
                orderly = false;
                if (pool != executor_pools_.end() && !pool->second.scheduled && pool->second.pending.empty() &&
                    pool->second.result_consumed_in == execution_generation_ && task.blocking_transport) {
                    ++pending_completion_transport;
                } else {
                    draining_completion_transport = false;
                }
            } else if (!task.blocking_transport) {
                draining_completion_transport = false;
            }
            if (task.blocking_io) ++pending_io;
#ifdef _WIN32
            const auto progress = task.transport_progress.load(std::memory_order_relaxed);
            plain_init_workers = plain_init_workers && !task.executor;
            if (task.blocking_transport && progress != 0 &&
                now - Clock::time_point(Clock::duration(progress)) <= kInitProgressWindow) {
                ++progressing_init_downloads;
            }
#else
            plain_init_workers = false;
#endif
        }
        if (plain_init_workers && progressing_init_downloads != 0 && now < init_deadline) {
            ++io_wait_intervals;
            wait_interval = std::min(Clock::duration(kInitProgressWindow), init_deadline - now);
            TVBOX_LOGD("interpreter", "draining Spider init downloads: %zu progressing worker(s)", progressing_init_downloads);
            continue;
        }
        if (!init_sleep_grace_used && only_short_android_sleeps && now < init_sleep_deadline) {
            // A short Android startup delay may finish just after the ordinary drain deadline.
            init_sleep_grace_used = true;
            wait_interval = init_sleep_deadline - now;
            TVBOX_LOGD("interpreter", "draining bounded Android startup delay");
            continue;
        }
        if (spider_init_scope_ && !callFailed() && !only_android_sleeps && now < connection_deadline) {
            wait_interval = std::min(Clock::duration(kInitProgressWindow), connection_deadline - now);
            continue;
        }
        wait_interval = kWorkerDrainTimeout;
        if (orderly && pending_io != 0) {
            ++io_wait_intervals;
            TVBOX_LOGD("interpreter", "draining shutdown executor: %zu worker(s) in blocking I/O", pending_io);
            continue;
        }
        // CompletionService callers can return after consuming a result without shutting
        // down the pool. Already-dispatched HTTP requests must be joined anyway. Give this
        // case one bounded opportunity to finish without poisoning the caller's result.
        if (!completion_grace_used && draining_completion_transport && pending_completion_transport != 0 &&
            !callFailed()) {
            completion_grace_used = true;
            ++io_wait_intervals;
            TVBOX_LOGD("interpreter", "draining completed result: %zu remaining transport worker(s)",
                       pending_completion_transport);
            continue;
        }
        // A plain Thread started by Spider.init can outlive that call on the JVM.
        // Keep a still-blocked transfer owned by this interpreter (not detached).
        // Explicit Java joins and shutdown cancellation continue to use threads_.
        if (spider_init_scope_ && !callFailed()) {
            for (auto& entry : threads_) {
                auto& worker = *entry.second;
                if (worker.finished || !worker.blocking_transport || worker.waiting_listener_daemon) continue;
                if (worker.executor) {
                    const auto pool = executor_pools_.find(worker.executor);
                    if (!worker.active_future || pool == executor_pools_.end() || pool->second.scheduled ||
                        pool->second.shutdown || pool->second.scoped_stop || !pool->second.pending.empty()) continue;
                    TVBOX_LOGD("interpreter", "retaining Spider init transport for Future target %s",
                               classNameOf(worker.active_future->getField("target")).c_str());
                }
                worker.session_init_transport = true;
            }
            if (drained()) break;
        }
        if (Logger::instance().level() <= LogLevel::Debug) {
            for (const auto& entry : threads_) {
                const auto& task = *entry.second;
                if (task.finished || task.waiting_listener_daemon) continue;
                const auto pool = executor_pools_.find(task.executor);
                const bool pooled = pool != executor_pools_.end();
                TVBOX_LOGD("interpreter", "joining worker at deadline: pool=%d future=%d io=%d transport=%d pending=%zu result_consumed=%d daemon=%d",
                           pooled, task.active_future != nullptr, task.blocking_io, task.blocking_transport,
                           pooled ? pool->second.pending.size() : size_t{0},
                           pooled && pool->second.result_consumed_in == execution_generation_,
                           !pooled && entry.first->getField("java.lang.Thread.daemon").asBool());
            }
        }
        stopping_threads_ = true;
#ifdef _WIN32
        for (auto& entry : threads_) {
            if (entry.second->transport_stop_event) SetEvent(entry.second->transport_stop_event);
        }
#endif
        thread_finished_.notify_all();
        forced_stop = true;
        if (!callFailed()) setError("Java worker did not finish before the host call ended");
        thread_finished_.wait(lock, [&] { return running_threads_ == 0; });
        break;
    }
    for (auto entry = threads_.begin(); entry != threads_.end();) {
        if (entry->second->finished) {
            entry->second->native.join();
            entry = threads_.erase(entry);
        } else {
            ++entry;
        }
    }
    for (auto& entry : executor_pools_) entry.second.scoped_stop = false;
    stopping_threads_ = false;
    if (drain_started != Clock::time_point{}) {
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - drain_started).count();
        TVBOX_LOG_DEBUG("interpreter",
            "Java worker drain workers=%zu io_wait_intervals=%zu forced_stop=%d elapsed_ms=%.3f",
            workers_at_entry, io_wait_intervals, forced_stop ? 1 : 0, ms);
    }
}

Value BytecodeInterpreter::withMonitor(JavaObject* object, const std::function<Value()>& operation) {
    ExecutionScope scope(*this);
    if (!enterMonitor(object)) return {};
    struct Release {
        BytecodeInterpreter& interpreter;
        JavaObject* object;
        ~Release() { interpreter.exitMonitor(object); }
    } release{*this, object};
    return operation();
}

bool BytecodeInterpreter::enterMonitor(const Value& receiver) {
    const auto* object = receiver.referenceIdentity();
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
    monitor.receiver = receiver;
    monitor.owner = owner;
    ++monitor.depth;
    return true;
}

bool BytecodeInterpreter::exitMonitor(const Value& receiver) {
    const auto* object = receiver.referenceIdentity();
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
    state.current_thread = Value::makeObject(receiver);
    worker_state_ = &state;
    worker_interpreter_ = this;
    {
        ExecutionScope scope(*this);
#ifdef _WIN32
        worker_transport_stop_event = CreateEventW(nullptr, TRUE, stopping_threads_, nullptr);
        task.transport_stop_event = worker_transport_stop_event;
        worker_transport_progress = &task.transport_progress;
#endif
        const auto started = Logger::instance().level() <= LogLevel::Debug ? Clock::now() : Clock::time_point{};
        const auto target = started != Clock::time_point{} && !task.executor
            ? asJavaObject(receiver->getField("java.lang.Thread.target")) : nullptr;
        const std::string kind = started == Clock::time_point{} ? std::string{} :
            task.executor ? "executor" : target ? target->class_name : receiver->class_name;
        try {
            if (task.executor && !task.executor->hasField(kExecutorFactory)) {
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
        if (started != Clock::time_point{}) {
            const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            TVBOX_LOG_DEBUG("interpreter", "Java worker complete kind=%s failed=%d elapsed_ms=%.3f",
                            kind.c_str(), callFailed() ? 1 : 0, ms);
        }
#ifdef _WIN32
        if (worker_transport_stop_event) CloseHandle(worker_transport_stop_event);
        task.transport_stop_event = worker_transport_stop_event = nullptr;
        worker_transport_progress = nullptr;
#endif
        if (task.executor) --executor_pools_.at(task.executor).workers;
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
    if (stopping_threads_ || running_threads_ >= kMaxWorkers || threads_.count(receiver)) return false;
    auto task = std::make_unique<JavaThreadTask>();
    task->executor = executor;
    if (!executor) task->transport_trace = TransportTrace::current();
    // Application startup can launch services that live until the interpreter closes.
    task->application_thread = !executor && application_hook_scope_ && worker_interpreter_ != this;
    auto* worker = task.get();
    threads_.emplace(receiver, std::move(task));
    try {
        worker->native = std::thread([this, worker, receiver, cookies = CloudCookieScope::current()]() mutable {
            CloudCookieScope scope(std::move(cookies));
            TransportTrace::Binding trace_scope(worker->transport_trace);
            runThread(*worker, receiver);
        });
    } catch (const std::system_error&) {
        threads_.erase(receiver);
        return false;
    }
    ++running_threads_;
    return true;
}

Value BytecodeInterpreter::submitExecutorTask(JavaObject* executor, JavaObject* completion,
                                              const Value& target, bool runnable,
                                              std::chrono::nanoseconds delay, std::chrono::nanoseconds interval,
                                              bool fixed_rate, bool scheduled, bool execute_only) {
    const Value null = Value::makeObject(nullptr);
    if (!asJavaObject(target)) {
        throwException("Ljava/lang/NullPointerException;", "Executor task");
        return null;
    }
    auto& pool = executor_pools_.at(executor);
    auto* queue = asJavaObject(executor->getField("workQueue"));
    const auto reject = [&]() -> Value {
        auto* handler = asJavaObject(executor->getField("handler"));
        if (!handler || handler->class_name == kAbort || stopping_threads_ || pool.scoped_stop) {
            throwException("Ljava/util/concurrent/RejectedExecutionException;", "Executor rejected task");
            return null;
        }
        auto* future = execute_only ? nullptr : newObject(kFutureTask);
        if (!execute_only && !future) {
            throwException("Ljava/lang/OutOfMemoryError;", "Rejected FutureTask");
            return null;
        }
        if (future) {
            future->setField("target", target);
            future->setField("runnable", Value::makeBool(runnable));
            future->setField("completion", Value::makeObject(completion));
        }
        if (handler->class_name == kCallerRuns) {
            if (!pool.shutdown) {
                if (execute_only) callInterfaceMethod(kRunnable, "run", "()V", {target});
                else {
                    runExecutorTask(future);
                    future->setField("done", Value::makeBool(true));
                    if (completion) completion_queues_.at(completion).completed.push_back(Value::makeObject(future));
                    thread_finished_.notify_all();
                }
            }
        } else if (handler->class_name != kDiscard) {
            callInterfaceMethod("Ljava/util/concurrent/RejectedExecutionHandler;", "rejectedExecution",
                "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V",
                {Value::makeObject(handler), execute_only ? target : Value::makeObject(future), Value::makeObject(executor)});
        }
        return Value::makeObject(future);
    };
    if (queue && pool.shutdown) return reject();
    if (pool.shutdown || pool.scoped_stop || stopping_threads_) {
        throwException("Ljava/util/concurrent/RejectedExecutionException;", "Executor has shut down");
        return null;
    }
    // Reserve a worker for a separate pool, such as the consumer of this pool's output.
    const size_t limit = pool.workers == 0 ? kMaxWorkers : kMaxWorkers - 1;
    // Workers exit when idle. Reserve one slot per busy worker or accepted job,
    // then queue up to capacity before expanding past corePoolSize. A synchronous
    // queue has zero slots, including before the first worker gets the VM lock.
    const auto occupied = [&] {
        size_t jobs = pool.pending.size();
        for (const auto& item : threads_) {
            if (item.second->executor == executor && item.second->active_future) ++jobs;
        }
        return jobs;
    };
    const size_t capacity = queue ? static_cast<size_t>(queue->getField("@queueCapacity").asInt()) : 0;
    const bool expand = !queue || pool.workers == 0 ||
        pool.workers < static_cast<size_t>(executor->getField("core").asInt()) || occupied() >= pool.workers + capacity;
    if (expand && pool.workers < pool.limit && running_threads_ < limit) {
        JavaObject* worker = nullptr;
        const auto factory = executor->getField(kExecutorFactory);
        if (asJavaObject(factory)) {
            auto* runnable = newObject(kRunnable);
            if (!runnable) {
                throwException("Ljava/lang/OutOfMemoryError;", "Executor worker runnable");
                return null;
            }
            runnable->setField(kExecutorWorker, Value::makeObject(executor));
            const auto thread = callInterfaceMethod(kThreadFactory, "newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;",
                                                    {factory, Value::makeObject(runnable)});
            if (callFailed()) return null;
            worker = asJavaObject(thread);
            if (worker && worker->getField("java.lang.Thread.started").asBool()) {
                throwException("Ljava/lang/IllegalThreadStateException;", "ThreadFactory returned a started thread");
                return null;
            }
        } else {
            worker = newObject(kThread);
        }
        if (!pool.shutdown && !pool.scoped_stop && worker && startThread(worker, executor)) {
            worker->setField("java.lang.Thread.started", Value::makeBool(true));
            ++pool.workers;
        }
    }
    if (queue && (pool.shutdown || pool.workers == 0 || occupied() >= pool.workers + capacity)) return reject();
    if (pool.shutdown || pool.scoped_stop || pool.workers == 0) {
        throwException("Ljava/util/concurrent/RejectedExecutionException;", "No native Java worker available");
        return null;
    }
    auto* future = newObject(scheduled ? kScheduledFuture : kFutureTask);
    if (!future) {
        throwException("Ljava/lang/OutOfMemoryError;", "Executor FutureTask");
        return null;
    }
    future->setField("target", target);
    future->setField("runnable", Value::makeBool(runnable));
    future->setField("completion", Value::makeObject(completion));
    pool.pending.push_back({future, pool.scheduled ? deadlineAfter(Clock::now(), delay) : Clock::time_point{},
                            interval, fixed_rate, TransportTrace::current()});
    thread_finished_.notify_all();
    return Value::makeObject(future);
}

void BytecodeInterpreter::runExecutor(JavaObject* executor) {
    auto& pool = executor_pools_.at(executor);
    while (!pool.pending.empty()) {
        const auto stopped = [&](const ExecutorPool::Job& job) {
            return stopping_threads_ || pool.scoped_stop || (pool.shutdown && job.interval.count() != 0);
        };
        auto next = pool.pending.begin();
        if (pool.scheduled) {
            const auto discarded = std::find_if(next, pool.pending.end(), [&](const auto& job) {
                return stopped(job) || job.future->getField("cancelled").asBool();
            });
            if (discarded != pool.pending.end()) next = discarded;
            else {
                next = std::min_element(next, pool.pending.end(), [](const auto& a, const auto& b) {
                    return a.due < b.due;
                });
                const auto now = Clock::now();
                if (now < next->due) {
                    thread_finished_.wait_until(*execution().lock, std::min(next->due, now + kWorkerDrainTimeout));
                    continue;
                }
            }
        }
        auto job = *next;
        pool.pending.erase(next);
        auto* future = job.future;
        if (stopped(job)) future->setField("cancelled", Value::makeBool(true));
        if (!future->getField("cancelled").asBool()) {
            auto& worker = *execution().worker_task;
            worker.active_future = future;
            TransportTrace::Binding trace_scope(job.transport_trace);
            runExecutorTask(future);
            worker.session_init_transport = false;
            worker.active_future = nullptr;
#ifdef _WIN32
            if (!stopping_threads_ && worker.transport_stop_event) ResetEvent(worker.transport_stop_event);
#endif
        }
        if (job.interval.count() != 0 && !asJavaObject(future->getField("failure"))) {
            if (stopped(job)) future->setField("cancelled", Value::makeBool(true));
            if (!future->getField("cancelled").asBool()) {
                job.due = deadlineAfter(job.fixed_rate ? job.due : Clock::now(), job.interval);
                pool.pending.push_back(job);
                yieldExecution();
                continue;
            }
        }
        future->setField("done", Value::makeBool(true));
        if (auto* completion = asJavaObject(future->getField("completion"))) {
            completion_queues_.at(completion).completed.push_back(Value::makeObject(future));
        }
        thread_finished_.notify_all();
        yieldExecution();
    }
}

void BytecodeInterpreter::cancelExecutorFuture(JavaObject* future, bool interrupt) {
    future->setField("cancelled", Value::makeBool(true));
    if (interrupt) {
        for (auto& entry : threads_) {
            auto& task = *entry.second;
            // An executor may itself be running a user-created FutureTask.
            auto* current = task.active_future;
            while (current && current != future) current = asJavaObject(current->getField("@outerFuture"));
            if (!current) continue;
            task.active_future->setField("interrupted", Value::makeBool(true));
#ifdef _WIN32
            if (task.transport_stop_event) SetEvent(task.transport_stop_event);
#endif
            break;
        }
    }
    thread_finished_.notify_all();
}

void BytecodeInterpreter::runExecutorTask(JavaObject* future) {
    const Value receiver = future->getField("target");
    const bool runnable = future->getField("runnable").asBool();
    MethodInfo call;
    call.class_name = runnable ? kRunnable : "Ljava/util/concurrent/Callable;";
    call.name = runnable ? "run" : "call";
    call.descriptor = runnable ? "()V" : "()Ljava/lang/Object;";
    try {
        bool dispatched = false;
        Value result;
        if (runnable) dispatchThread(call, {receiver}, dispatched);
        if (!dispatched) result = invokeLambda(call, {receiver}, dispatched);
        if (!dispatched) {
            const auto target = dex_bundle_.findMethod(classNameOf(receiver), call.name, call.descriptor);
            if (target) result = invoke(target, {receiver});
            else throwException("Ljava/lang/AbstractMethodError;", call.class_name + "->" + call.name);
        }
        if (execution().exception_pending) future->setField("failure", execution().pending_exception);
        else if (hasError()) future->setField("failure", makeExceptionValue("Ljava/lang/IllegalStateException;", lastError()));
        else if (!stopping_threads_) {
            if (!runnable) future->setField("result", result);
            else if (!future->hasField("result")) future->setField("result", Value::makeObject(nullptr));
        }
        else future->setField("cancelled", Value::makeBool(true));
    } catch (...) {
        future->setField("failure", makeExceptionValue("Ljava/lang/IllegalStateException;", "Native executor task failed"));
    }
    execution().exception_pending = false;
    execution().pending_exception = Value();
    clearError();
    if (worker_interpreter_ == this) resetInstructionCount();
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
    constexpr char kScheduleRunnable[] = "(Ljava/lang/Runnable;JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;";
    constexpr char kScheduleCallable[] = "(Ljava/util/concurrent/Callable;JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;";
    constexpr char kSchedulePeriodic[] = "(Ljava/lang/Runnable;JJLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;";

    auto* receiver = args.empty() ? nullptr : asJavaObject(args[0]);
    if (owner == kFutureTask && name == "<init>" && receiver &&
        ((signature == "(Ljava/util/concurrent/Callable;)V" && args.size() == 2) ||
         (signature == "(Ljava/lang/Runnable;Ljava/lang/Object;)V" && args.size() == 3))) {
        if (!asJavaObject(args[1])) {
            throwException("Ljava/lang/NullPointerException;", "FutureTask target");
            return {};
        }
        receiver->setField("target", args[1]);
        receiver->setField("runnable", Value::makeBool(args.size() == 3));
        receiver->setField("completion", null);
        receiver->setField("@standaloneFuture", Value::makeBool(true));
        if (args.size() == 3) receiver->setField("result", args[2]);
        return {};
    }
    if ((owner == kCallerRuns || owner == kAbort || owner == kDiscard) &&
        name == "<init>" && signature == "()V" && receiver) return {};
    if (owner == kThreadPool && name == "<init>" && receiver) {
        const std::string prefix = "(IIJLjava/util/concurrent/TimeUnit;Ljava/util/concurrent/BlockingQueue;";
        const std::string factory = "Ljava/util/concurrent/ThreadFactory;";
        const std::string handler = "Ljava/util/concurrent/RejectedExecutionHandler;";
        const bool both = signature == prefix + factory + handler + ")V";
        const bool has_factory = both || signature == prefix + factory + ")V";
        const bool has_handler = both || signature == prefix + handler + ")V";
        if ((!has_factory && !has_handler && signature != prefix + ")V") ||
            args.size() != 6u + has_factory + has_handler) {
            handled = false;
            return {};
        }
        const int core = args[1].asInt(), maximum = args[2].asInt();
        if (core < 0 || maximum <= 0 || core > maximum || args[3].asLong() < 0) {
            throwException("Ljava/lang/IllegalArgumentException;", "Invalid ThreadPoolExecutor bounds");
            return {};
        }
        auto* unit = asJavaObject(args[4]);
        auto* queue = asJavaObject(args[5]);
        if (!unit || !queue || (has_factory && !asJavaObject(args[6])) || (has_handler && !asJavaObject(args.back()))) {
            throwException("Ljava/lang/NullPointerException;", "ThreadPoolExecutor argument");
            return {};
        }
        if (!queue->hasField("@queueCapacity") || unit->getField(kTimeScale).asLong() <= 0) {
            throwException("Ljava/lang/UnsupportedOperationException;", "Unsupported executor queue or unit");
            return {};
        }
        receiver->setField("workQueue", args[5]);
        receiver->setField("core", args[1]);
        receiver->setField("maximum", args[2]);
        receiver->setField("keepAlive", Value::makeLong(convertTime(args[3].asLong(), unit->getField(kTimeScale).asLong(), 1)));
        if (has_factory) receiver->setField(kExecutorFactory, args[6]);
        if (has_handler) receiver->setField("handler", args.back());
        executor_pools_[receiver].limit = std::min(static_cast<size_t>(maximum), kMaxWorkers);
        return {};
    }
    const bool fixed = name == "newFixedThreadPool";
    const bool cached = name == "newCachedThreadPool";
    const bool single = name == "newSingleThreadExecutor";
    const bool scheduled = name == "newScheduledThreadPool";
    const bool single_scheduled = name == "newSingleThreadScheduledExecutor";
    const bool sized = fixed || scheduled;
    const std::string prefix = sized ? "(I" : "(";
    const std::string result = scheduled || single_scheduled ? kScheduledExecutor : kExecutorService;
    const bool custom_factory = signature == prefix + kThreadFactory + ")" + result && args.size() == (sized ? 2u : 1u);
    const bool plain = signature == prefix + ")" + result && args.size() == (sized ? 1u : 0u);
    if (owner == kExecutors && (sized || cached || single || single_scheduled) && (plain || custom_factory)) {
        if (custom_factory && !asJavaObject(args.back())) {
            throwException("Ljava/lang/NullPointerException;", "Executor ThreadFactory");
            return null;
        }
        int requested = 1;
        if (fixed || scheduled) requested = args[0].asInt();
        if (cached) requested = static_cast<int>(kMaxWorkers);
        if (requested < 0 || (fixed && requested == 0)) {
            throwException("Ljava/lang/IllegalArgumentException;", "Invalid thread pool size");
            return null;
        }
        auto* executor = newObject(scheduled || single_scheduled ? kScheduledExecutor : kExecutorService);
        if (!executor) {
            throwException("Ljava/lang/OutOfMemoryError;", "ExecutorService");
            return null;
        }
        auto& pool = executor_pools_[executor];
        pool.limit = std::min(static_cast<size_t>(std::max(requested, 1)), kMaxWorkers);
        pool.scheduled = scheduled || single_scheduled;
        if (custom_factory) executor->setField(kExecutorFactory, args.back());
        return Value::makeObject(executor);
    }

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
            const bool timed_poll = name == "poll" &&
                signature == "(JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/Future;" && args.size() == 3;
            if (timed_poll || ((name == "take" || name == "poll") && signature == "()Ljava/util/concurrent/Future;")) {
                if (timed_poll) {
                    const auto* unit = asJavaObject(args[2]);
                    if (!unit) {
                        throwException("Ljava/lang/NullPointerException;", "CompletionService TimeUnit is null");
                        return null;
                    }
                    auto& state = execution();
                    const auto interrupted = [&] {
                        const auto* future = state.worker_task ? state.worker_task->active_future : nullptr;
                        return stopping_threads_ || (future && future->getField("interrupted").asBool());
                    };
                    if (queue.completed.empty() && args[1].asLong() > 0 && state.lock) {
                        auto timeout = std::chrono::nanoseconds(
                            convertTime(args[1].asLong(), unit->getField(kTimeScale).asLong(), 1));
                        // 初始化期间也允许有限等待：JAR 的测速竞速是在 init 里 newFixedThreadPool +
                        // CompletionService.poll 取最快结果，不等待就会立刻判超时并 cancel(true) 全部任务，
                        // 远程配置与 cookie 池都拿不到，后续站点请求全部被拒。上限压到 10 秒，
                        // 避免异常权重把宿主卡住。
                        if (state.initialization_depth) {
                            const auto cap = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::milliseconds(10000));
                            if (timeout > cap) timeout = cap;
                        }
                        const auto deadline = deadlineAfter(Clock::now(), timeout);
                        thread_finished_.wait_until(*state.lock, deadline,
                                                    [&] { return !queue.completed.empty() || interrupted(); });
                    }
                    if (interrupted()) {
                        auto* task = state.worker_task;
                        if (task && task->active_future) task->active_future->setField("interrupted", Value::makeBool(false));
#ifdef _WIN32
                        if (task && !stopping_threads_ && task->transport_stop_event) ResetEvent(task->transport_stop_event);
#endif
                        throwException("Ljava/lang/InterruptedException;", "CompletionService poll interrupted");
                        return null;
                    }
                }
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

    if ((owner == kExecutorService || owner == kExecutor || owner == kScheduledExecutor ||
         owner == kThreadPool || owner == "Ljava/util/concurrent/AbstractExecutorService;") && receiver) {
        const auto entry = executor_pools_.find(receiver);
        if (entry != executor_pools_.end()) {
            auto& pool = entry->second;
            if (name == "execute" && signature == "(Ljava/lang/Runnable;)V" && args.size() == 2) {
                submitExecutorTask(receiver, nullptr, args[1], true, {}, {}, false, false, true);
                return Value();
            }
            const bool once = name == "schedule" && (signature == kScheduleRunnable || signature == kScheduleCallable);
            const bool periodic = (name == "scheduleAtFixedRate" || name == "scheduleWithFixedDelay") &&
                                  signature == kSchedulePeriodic;
            if (pool.scheduled && ((once && args.size() == 4) || (periodic && args.size() == 5))) {
                auto* unit = asJavaObject(args.back());
                if (!unit) {
                    throwException("Ljava/lang/NullPointerException;", "ScheduledExecutorService TimeUnit");
                    return null;
                }
                const auto scale = unit->getField(kTimeScale).asLong();
                if (scale <= 0 || (periodic && args[3].asLong() <= 0)) {
                    throwException("Ljava/lang/IllegalArgumentException;", "Invalid schedule interval or TimeUnit");
                    return null;
                }
                const auto delay = std::chrono::nanoseconds(convertTime(std::max<int64_t>(0, args[2].asLong()), scale, 1));
                const auto interval = std::chrono::nanoseconds(periodic ? convertTime(args[3].asLong(), scale, 1) : 0);
                TVBOX_LOGD("interpreter", "scheduled executor %s delay_ms=%lld interval_ms=%lld", name.c_str(),
                           static_cast<long long>(delay.count() / 1'000'000),
                           static_cast<long long>(interval.count() / 1'000'000));
                return submitExecutorTask(receiver, nullptr, args[1], signature != kScheduleCallable,
                                          delay, interval, name == "scheduleAtFixedRate", true);
            }
            if (name == "submit" && (signature == kSubmit || signature == kSubmitRunnable) && args.size() == 2) {
                return submitExecutorTask(receiver, nullptr, args[1], signature == kSubmitRunnable);
            }
            const bool timed_batch = signature == "(Ljava/util/Collection;JLjava/util/concurrent/TimeUnit;)Ljava/util/List;";
            if (name == "invokeAll" && ((timed_batch && args.size() == 4) ||
                (signature == "(Ljava/util/Collection;)Ljava/util/List;" && args.size() == 2))) {
                auto* tasks = asJavaObject(args[1]);
                auto* unit = timed_batch ? asJavaObject(args[3]) : nullptr;
                if (!tasks || (timed_batch && !unit)) {
                    throwException("Ljava/lang/NullPointerException;", "ExecutorService.invokeAll tasks or TimeUnit");
                    return null;
                }
                const auto started = Clock::now();
                auto until = started + kWorkerDrainTimeout;
                const auto requested = timed_batch ? std::chrono::nanoseconds(
                    convertTime(std::max<int64_t>(0, args[2].asLong()), unit->getField(kTimeScale).asLong(), 1))
                    : std::chrono::nanoseconds::max();
                const auto java_deadline = deadlineAfter(started, requested);
                until = std::min(until, java_deadline);
                auto* futures = newList();
                if (!futures) {
                    throwException("Ljava/lang/OutOfMemoryError;", "ExecutorService.invokeAll futures");
                    return null;
                }
                const Value result = Value::makeObject(futures);
                addRoot(&result);
                struct RootScope {
                    BytecodeInterpreter& vm;
                    const Value* value;
                    ~RootScope() { vm.removeRoot(value); }
                } result_root{*this, &result};
                const auto cancel_unfinished = [&] {
                    for (size_t i = 0; i < futures->size(); ++i) {
                        auto* future = asJavaObject(futures->get(i));
                        if (!future->getField("done").asBool() && !future->getField("cancelled").asBool()) {
                            cancelExecutorFuture(future, true);
                        }
                    }
                };
                const auto enqueue = [&](const Value& task) {
                    if (timed_batch && Clock::now() >= java_deadline) {
                        if (!asJavaObject(task)) {
                            throwException("Ljava/lang/NullPointerException;", "Executor task");
                            return false;
                        }
                        auto* cancelled = newObject(kFutureTask);
                        if (!cancelled) {
                            throwException("Ljava/lang/OutOfMemoryError;", "Executor FutureTask");
                            return false;
                        }
                        cancelled->setField("completion", null);
                        cancelled->setField("cancelled", Value::makeBool(true));
                        futures->add(Value::makeObject(cancelled));
                        return true;
                    }
                    const auto future = submitExecutorTask(receiver, nullptr, task, false);
                    if (execution().exception_pending || future.isNull()) return false;
                    futures->add(future);
                    return true;
                };
                bool accepted = true;
                if (const auto* list = dynamic_cast<const JavaList*>(tasks)) {
                    for (size_t i = 0; i < list->size() && accepted; ++i) accepted = enqueue(list->get(i));
                } else {
                    const auto iter = callInterfaceMethod("Ljava/util/Collection;", "iterator", "()Ljava/util/Iterator;", {args[1]});
                    if (!callFailed() && !asJavaObject(iter)) {
                        throwException("Ljava/lang/NullPointerException;", "ExecutorService.invokeAll iterator");
                    }
                    addRoot(&iter);
                    RootScope iterator_root{*this, &iter};
                    while (!callFailed() && accepted &&
                        callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iter}).asBool()) {
                        if (callFailed()) break;
                        const auto task = callInterfaceMethod("Ljava/util/Iterator;", "next", "()Ljava/lang/Object;", {iter});
                        accepted = !callFailed() && enqueue(task);
                    }
                    accepted = accepted && !callFailed();
                }
                if (!accepted) {
                    cancel_unfinished();
                    return null;
                }
                const auto all_done = [&] {
                    for (size_t i = 0; i < futures->size(); ++i) {
                        const auto* future = asJavaObject(futures->get(i));
                        if (!future->getField("done").asBool() && !future->getField("cancelled").asBool()) return false;
                    }
                    return true;
                };
                if (!all_done() && execution().lock && !execution().initialization_depth) {
                    thread_finished_.wait_until(*execution().lock, until, [&] { return all_done() || stopping_threads_; });
                }
                if (!all_done()) {
                    cancel_unfinished();
                    if (stopping_threads_ || Clock::now() < java_deadline) {
                        throwException("Ljava/lang/InterruptedException;", "ExecutorService.invokeAll reached the host worker limit");
                        return null;
                    }
                }
                return result;
            }
            if (owner == kThreadPool) {
                if (name == "getCorePoolSize" && signature == "()I") return receiver->getField("core");
                if (name == "getMaximumPoolSize" && signature == "()I") return receiver->getField("maximum");
                if (name == "getPoolSize" && signature == "()I") return Value::makeInt(static_cast<int32_t>(pool.workers));
                if (name == "getKeepAliveTime" && signature == "(Ljava/util/concurrent/TimeUnit;)J" && args.size() == 2) {
                    auto* unit = asJavaObject(args[1]);
                    if (!unit || unit->getField(kTimeScale).asLong() <= 0) {
                        throwException("Ljava/lang/NullPointerException;", "getKeepAliveTime unit");
                        return {};
                    }
                    return Value::makeLong(convertTime(receiver->getField("keepAlive").asLong(), 1, unit->getField(kTimeScale).asLong()));
                }
            }
            if (name == "shutdown" && signature == "()V") {
                pool.shutdown = true;
                thread_finished_.notify_all();
                return Value();
            }
            if (name == "shutdownNow" && signature == "()Ljava/util/List;") {
                auto* pending = newList();
                pool.shutdown = true;
                for (auto& job : pool.pending) {
                    if (!job.future->getField("cancelled").asBool()) pending->add(Value::makeObject(job.future));
                    job.future->setField("cancelled", Value::makeBool(true));
                }
                pool.pending.clear();
                for (auto& entry : threads_) {
                    auto& task = *entry.second;
                    if (task.executor == receiver && task.active_future) cancelExecutorFuture(task.active_future, true);
                }
                thread_finished_.notify_all();
                return Value::makeObject(pending);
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

    if ((owner == kFuture || owner == kRunnableFuture || owner == kFutureTask || owner == kScheduledFuture) && receiver && receiver->hasField("completion")) {
        const auto cancelled = [&] { return receiver->getField("cancelled").asBool(); };
        const auto done = [&] { return cancelled() || receiver->getField("done").asBool(); };
        if (name == "isDone" && signature == "()Z") return Value::makeBool(done());
        if (name == "isCancelled" && signature == "()Z") return Value::makeBool(cancelled());
        if (name == "cancel" && signature == "(Z)Z") {
            if (done()) return Value::makeBool(false);
            cancelExecutorFuture(receiver, args.size() == 2 && args[1].asBool());
            return Value::makeBool(true);
        }
        const bool timed_get = signature == "(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;" && args.size() == 3;
        if (name == "get" && (timed_get || signature == "()Ljava/lang/Object;")) {
            const auto limit = std::chrono::duration_cast<std::chrono::nanoseconds>(kWorkerDrainTimeout);
            auto requested = limit;
            if (timed_get) {
                auto* unit = asJavaObject(args[2]);
                if (!unit) {
                    throwException("Ljava/lang/NullPointerException;", "Future.get TimeUnit");
                    return null;
                }
                requested = std::chrono::nanoseconds(convertTime(args[1].asLong(), unit->getField(kTimeScale).asLong(), 1));
            }
            if (!done()) {
                if (requested.count() > 0 && !execution().initialization_depth) {
                    thread_finished_.wait_for(*execution().lock, std::min(requested, limit),
                                              [&] { return done() || stopping_threads_; });
                }
                if (!done()) {
                    if (timed_get && requested <= limit && !stopping_threads_ &&
                        (requested.count() <= 0 || !execution().initialization_depth)) {
                        throwException("Ljava/util/concurrent/TimeoutException;", "Future.get timed out");
                    } else {
                        throwException("Ljava/lang/InterruptedException;", "Future.get reached the host worker limit");
                    }
                    return null;
                }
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
            if (auto* completion = asJavaObject(receiver->getField("completion"))) {
                const auto queue = completion_queues_.find(completion);
                if (queue != completion_queues_.end()) {
                    const auto pool = executor_pools_.find(queue->second.executor);
                    if (pool != executor_pools_.end() && worker_interpreter_ != this) {
                        pool->second.result_consumed_in = execution_generation_;
                    }
                }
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

bool BytecodeInterpreter::awaitConcurrent(const std::function<bool()>& ready, const Value* duration, const Value* unit) {
    auto& state = execution();
    auto* task = state.worker_task;
    auto* future = task ? task->active_future : nullptr;
    const auto interrupted = [&] { return stopping_threads_ || (future && future->getField("interrupted").asBool()); };
    auto timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(kWorkerDrainTimeout);
    if (duration) {
        auto* scale = asJavaObject(*unit);
        if (!scale || scale->getField(kTimeScale).asLong() <= 0) {
            throwException("Ljava/lang/NullPointerException;", "Missing TimeUnit");
            return false;
        }
        timeout = std::min(timeout, std::chrono::nanoseconds(convertTime(duration->asLong(), scale->getField(kTimeScale).asLong(), 1)));
    }
    if (!interrupted() && ready()) return true;
    if (!interrupted() && timeout.count() > 0 && state.lock && !state.initialization_depth) {
        thread_finished_.wait_for(*state.lock, timeout, [&] { return ready() || interrupted(); });
        if (ready()) return true;
    }
    if (interrupted()) {
        if (future) future->setField("interrupted", Value::makeBool(false));
#ifdef _WIN32
        if (task && !stopping_threads_ && task->transport_stop_event) ResetEvent(task->transport_stop_event);
#endif
        throwException("Ljava/lang/InterruptedException;", "Concurrent wait interrupted");
    } else if (!duration) {
        throwException("Ljava/lang/IllegalStateException;", "Concurrent wait exceeded host deadline");
    }
    return false;
}

Value BytecodeInterpreter::dispatchSynchronizer(const MethodInfo& method, const std::vector<Value>& args, bool& handled) {
    const bool latch = method.class_name == "Ljava/util/concurrent/CountDownLatch;";
    const bool semaphore = method.class_name == "Ljava/util/concurrent/Semaphore;";
    const bool lock = method.class_name == "Ljava/util/concurrent/locks/ReentrantLock;" ||
                      method.class_name == "Ljava/util/concurrent/locks/Lock;";
    if ((!latch && !semaphore && !lock) || args.empty()) return {};
    auto* receiver = asJavaObject(args.front());
    if (!receiver || (lock && receiver->class_name != "Ljava/util/concurrent/locks/ReentrantLock;")) return {};
    const auto& name = method.name;
    const auto& sig = method.descriptor;
    handled = true;
    if (lock) {
        // Lock ownership is independent of synchronized(lock) on the public object.
        if (name == "<init>" && sig == "()V") {
            receiver->setField("@lock", Value::makeObject(newObject("Ljava/lang/Object;")));
            return {};
        }
        auto* token = asJavaObject(receiver->getField("@lock"));
        if (!token) {
            throwException("Ljava/lang/IllegalStateException;", "Uninitialized ReentrantLock");
            return {};
        }
        if (name == "lock" && sig == "()V") { enterMonitor(token); return {}; }
        if (name == "unlock" && sig == "()V") { exitMonitor(token); return {}; }
        const auto it = monitors_.find(token);
        const bool held = it != monitors_.end() && it->second.depth;
        const bool mine = held && it->second.owner == std::this_thread::get_id();
        if (name == "tryLock" && sig == "()Z") return Value::makeBool((!held || mine) && enterMonitor(token));
        if (name == "isLocked" && sig == "()Z") return Value::makeBool(held);
        if (name == "isHeldByCurrentThread" && sig == "()Z") return Value::makeBool(mine);
        if (name == "getHoldCount" && sig == "()I") return Value::makeInt(mine ? static_cast<int32_t>(it->second.depth) : 0);
        handled = false;
        return {};
    }
    if (name == "<init>" && sig == "(I)V" && args.size() == 2) {
        if (latch && args[1].asInt() < 0) throwException("Ljava/lang/IllegalArgumentException;", "Negative latch count");
        else receiver->setField("count", args[1]);
        return {};
    }
    const auto count = [&] { return receiver->getField("count").asInt(); };
    if (latch && name == "getCount" && sig == "()J") return Value::makeLong(count());
    if (semaphore && name == "availablePermits" && sig == "()I") return Value::makeInt(count());
    if ((latch && name == "countDown" && sig == "()V") ||
        (semaphore && name == "release" && (sig == "()V" || sig == "(I)V"))) {
        const int delta = latch ? (count() > 0 ? -1 : 0) : args.size() == 2 ? args[1].asInt() : 1;
        if (semaphore && delta < 0) throwException("Ljava/lang/IllegalArgumentException;", "Negative permits");
        else if (static_cast<int64_t>(count()) + delta > std::numeric_limits<int32_t>::max())
            throwException("Ljava/lang/Error;", "Maximum permit count exceeded");
        else receiver->setField("count", Value::makeInt(count() + delta));
        thread_finished_.notify_all();
        return {};
    }
    const bool timed = sig == "(JLjava/util/concurrent/TimeUnit;)Z" || (semaphore && sig == "(IJLjava/util/concurrent/TimeUnit;)Z");
    const bool immediate = semaphore && name == "tryAcquire" && (sig == "()Z" || sig == "(I)Z");
    if ((latch && name == "await" && (sig == "()V" || timed)) || immediate ||
        (semaphore && ((name == "tryAcquire" && timed) || (name == "acquire" && (sig == "()V" || sig == "(I)V"))))) {
        const int requested = sig[1] == 'I' ? args[1].asInt() : 1;
        if (requested < 0) {
            throwException("Ljava/lang/IllegalArgumentException;", "Negative permits");
            return {};
        }
        const auto ready = [&] { return latch ? count() == 0 : count() >= requested; };
        const bool acquired = immediate ? ready() : awaitConcurrent(ready, timed ? &args[args.size()-2] : nullptr, timed ? &args.back() : nullptr);
        if (semaphore && acquired) receiver->setField("count", Value::makeInt(count() - requested));
        return timed || immediate ? Value::makeBool(acquired) : Value();
    }
    handled = false;
    return {};
}

Value BytecodeInterpreter::dispatchBlockingQueue(const MethodInfo& method, const std::vector<Value>& args,
                                                 bool& handled) {
    auto* receiver = args.empty() ? nullptr : asJavaObject(args[0]);
    if (!receiver) return {};
    const bool sync = receiver->class_name == kSynchronous;
    if ((!sync && receiver->class_name != kLinked) || !dex_bundle_.isAssignable(receiver->class_name, method.class_name)) return {};
    const auto& name = method.name;
    const auto& sig = method.descriptor;
    const Value null = Value::makeObject(nullptr);
    handled = true;
    if (method.class_name == receiver->class_name && name == "<init>" &&
        (sig == "()V" || sig == (sync ? "(Z)V" : "(I)V"))) {
        const auto capacity = sync ? 0 : args.size() == 2 ? args[1].asInt() : std::numeric_limits<int32_t>::max();
        if (!sync && capacity <= 0) {
            throwException("Ljava/lang/IllegalArgumentException;", "Queue capacity must be positive");
            return {};
        }
        if (sync) receiver->setField("fair", Value::makeBool(args.size() == 2 && args[1].asBool()));
        else {
            auto* items = newList();
            if (!items) { throwException("Ljava/lang/OutOfMemoryError;", "Queue allocation failed"); return {}; }
            receiver->setField("@queueItems", Value::makeObject(items));
        }
        receiver->setField("@queueCapacity", Value::makeInt(capacity));
        return {};
    }
    auto* items = dynamic_cast<JavaList*>(asJavaObject(receiver->getField("@queueItems")));
    if (!sync && !items) {
        throwException("Ljava/lang/IllegalStateException;", "Queue is uninitialized");
        return null;
    }
    const int capacity = receiver->getField("@queueCapacity").asInt();
    const auto size = [&] { return items ? static_cast<int32_t>(items->size()) : 0; };
    if (name == "size" && sig == "()I") return Value::makeInt(size());
    if (name == "remainingCapacity" && sig == "()I") return Value::makeInt(capacity - size());
    if (name == "isEmpty" && sig == "()Z") return Value::makeBool(!size());
    if (name == "peek" && sig == "()Ljava/lang/Object;") return size() ? items->get(0) : null;
    if (name == "clear" && sig == "()V") {
        if (items) items->clear();
        thread_finished_.notify_all();
        return {};
    }
    if (name == "drainTo" && (sig == "(Ljava/util/Collection;I)I" || sig == "(Ljava/util/Collection;)I")) {
        auto* destination = asJavaObject(args[1]);
        if (!destination || destination == receiver) {
            throwException(destination ? "Ljava/lang/IllegalArgumentException;" : "Ljava/lang/NullPointerException;", "Invalid drain target");
            return {};
        }
        const int limit = args.size() == 3 ? args[2].asInt() : std::numeric_limits<int32_t>::max();
        MethodInfo poll;
        poll.class_name = receiver->class_name;
        poll.name = "poll";
        poll.descriptor = "()Ljava/lang/Object;";
        const std::vector<Value> source{args[0]};
        int n = 0;
        while (n < limit) {
            const auto item = dispatchBlockingQueue(poll, source, handled);
            if (item.isNull()) break;
            callInterfaceMethod("Ljava/util/Collection;", "add", "(Ljava/lang/Object;)Z", {args[1], item});
            if (callFailed()) {
                if (items) items->add(0, item);
                break;
            }
            ++n;
        }
        return Value::makeInt(n);
    }
    const bool put = name == "put" && sig == "(Ljava/lang/Object;)V";
    const bool take = name == "take" && sig == "()Ljava/lang/Object;";
    const bool timed_offer = name == "offer" && sig == "(Ljava/lang/Object;JLjava/util/concurrent/TimeUnit;)Z";
    const bool timed_poll = name == "poll" && sig == "(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;";
    const bool producing = put || timed_offer || ((name == "offer" || name == "add") && sig == "(Ljava/lang/Object;)Z");
    if (!producing && !take && !timed_poll && !(name == "poll" && sig == "()Ljava/lang/Object;")) {
        handled = false;
        return {};
    }
    const Value item = producing ? args[1] : null;
    if (producing && (item.isNull() || (item.type == ValueType::INT && item.asInt() == 0))) {
        throwException("Ljava/lang/NullPointerException;", "Queue element is null");
        return {};
    }
    const bool timed = timed_offer || timed_poll;
    const Value* duration = timed ? &args[args.size()-2] : nullptr;
    const Value* unit = timed ? &args.back() : nullptr;
    const bool blocking = put || take || timed;
    const auto failed = [&] {
        if (name == "add") throwException("Ljava/lang/IllegalStateException;", "Queue is full");
        return producing ? Value::makeBool(false) : null;
    };
    const Value success = put ? Value() : Value::makeBool(true);
    if (sync) {
        if (timed && !asJavaObject(*unit)) {
            throwException("Ljava/lang/NullPointerException;", "Queue TimeUnit is null");
            return {};
        }
        // A rendezvous never stores a buffered item. Only a live opposite waiter can accept it.
        auto& waiting = transfers_[receiver];
        if (!waiting.empty() && waiting.front()->producer != producing) {
            const bool fair = receiver->getField("fair").asBool();
            auto* peer = fair ? waiting.front() : waiting.back();
            if (fair) waiting.pop_front(); else waiting.pop_back();
            peer->matched = true;
            if (producing) peer->item = item;
            const auto result = producing ? success : peer->item;
            if (waiting.empty()) transfers_.erase(receiver);
            thread_finished_.notify_all();
            return result;
        }
        if (!blocking) {
            if (waiting.empty()) transfers_.erase(receiver);
            return failed();
        }
        Transfer transfer{producing, item};
        waiting.push_back(&transfer);
        // Unregister on timeout, Java interruption and native exception alike. A match
        // already removed the entry, possibly erasing the deque while we waited.
        struct Registration {
            decltype(transfers_)& queues;
            JavaObject* key;
            Transfer& entry;
            ~Registration() {
                if (entry.matched) return;
                const auto queue = queues.find(key);
                if (queue == queues.end()) return;
                auto& entries = queue->second;
                const auto position = std::find(entries.begin(), entries.end(), &entry);
                if (position != entries.end()) entries.erase(position);
                if (entries.empty()) queues.erase(queue);
            }
        } registration{transfers_, receiver, transfer};
        awaitConcurrent([&] { return transfer.matched; }, duration, unit);
        if (!transfer.matched) return failed();
        return producing ? success : transfer.item;
    }
    const auto ready = [&] { return producing ? size() < capacity : size() > 0; };
    if (!(blocking ? awaitConcurrent(ready, duration, unit) : ready())) return failed();
    const auto result = producing ? success : items->get(0);
    if (producing) items->add(item); else items->remove(0);
    thread_finished_.notify_all();
    return result;
}

Value BytecodeInterpreter::dispatchThread(const MethodInfo& method, const std::vector<Value>& args, bool& handled) {
    handled = false;
    if (method.name == "run" && method.descriptor == "()V" && !args.empty()) {
        auto* runnable = asJavaObject(args[0]);
        auto* task = execution().worker_task;
        if (runnable && runnable->hasField("@standaloneFuture")) {
            handled = true;
            // Claim under the interpreter lock before invoking any code that can yield it.
            if (runnable->getField("cancelled").asBool() || runnable->hasField("@started")) return {};
            runnable->setField("@started", Value::makeBool(true));
            auto* outer = task ? task->active_future : nullptr;
            if (outer) runnable->setField("@outerFuture", Value::makeObject(outer));
            if (task) task->active_future = runnable;
            runExecutorTask(runnable);
            if (task) task->active_future = outer;
            if (outer) runnable->setField("@outerFuture", Value::makeObject(nullptr));
            runnable->setField("target", Value::makeObject(nullptr));
            runnable->setField("done", Value::makeBool(true));
            thread_finished_.notify_all();
            return {};
        }
        if (runnable && task && task->executor &&
            asJavaObject(runnable->getField(kExecutorWorker)) == task->executor) {
            handled = true;
            runExecutor(task->executor);
            return Value();
        }
    }
    const auto synchronized = dispatchSynchronizer(method, args, handled);
    if (handled) return synchronized;
    const Value queued = dispatchBlockingQueue(method, args, handled);
    if (handled) return queued;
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
        const auto* receiver = args.empty() ? nullptr : args.front().referenceIdentity();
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
        if (!enterMonitor(args.front())) {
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
    const auto& name = method.name;
    const bool system_clock = method.class_name == kSystemClock;
    if ((method.class_name == kThread || system_clock) && name == "sleep" && method.descriptor == "(J)V") {
        handled = true;
        const auto millis = args.empty() ? 0 : args[0].asLong();
        if (millis < 0 && !system_clock) {
            throwException("Ljava/lang/IllegalArgumentException;", "Negative Thread.sleep duration");
        }
        else if (millis > 0) {
            auto& state = execution();
            if (state.lock && !state.initialization_depth && running_threads_ != 0) {
                const auto until = deadlineAfter(Clock::now(), std::chrono::nanoseconds(convertTime(millis, 1'000'000, 1)));
                const auto interrupted = [&] {
                    if (stopping_threads_) return true;
                    const auto* future = state.worker_task ? state.worker_task->active_future : nullptr;
                    if (future && future->getField("interrupted").asBool()) return true;
                    const auto pool = state.worker_task ? executor_pools_.find(state.worker_task->executor) : executor_pools_.end();
                    return pool != executor_pools_.end() && pool->second.scoped_stop;
                };
                auto* task = state.worker_task;
                if (system_clock && task) task->android_sleep_until = until;
                while (Clock::now() < until && !interrupted()) {
                    thread_finished_.wait_until(*state.lock, std::min(until, Clock::now() + kWorkerDrainTimeout), interrupted);
                }
                if (system_clock && task) task->android_sleep_until = {};
                if (interrupted()) {
                    if (task && task->active_future && task->active_future->getField("interrupted").asBool()) {
                        task->active_future->setField("interrupted", Value::makeBool(false));
#ifdef _WIN32
                        if (!stopping_threads_ && task->transport_stop_event) ResetEvent(task->transport_stop_event);
#endif
                    }
                    throwException("Ljava/lang/InterruptedException;", "Java worker sleep interrupted");
                }
            } else std::this_thread::sleep_for(std::chrono::milliseconds(millis));
        }
        return Value();
    }
    handled = method.class_name == kThread;
    if (!handled) return Value();
    if (name == "yield" && method.descriptor == "()V") {
        yieldExecution();
        return Value();
    }
    if (name == "currentThread" && method.descriptor == "()Ljava/lang/Thread;") {
        auto& current = execution().current_thread;
        if (!asJavaObject(current)) current = Value::makeObject(newObject(kThread));
        return current;
    }
    auto* receiver = args.empty() ? nullptr : asJavaObject(args.front());
    if (name == "<init>") {
        const auto& signature = method.descriptor;
        if (signature == "()V" || signature == "(Ljava/lang/Runnable;)V") {
            if (receiver && args.size() == 2) receiver->setField("java.lang.Thread.target", args[1]);
            return Value();
        }
        const bool grouped = signature == "(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;)V";
        const bool with_stack = signature == "(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;J)V";
        const bool named = signature == "(Ljava/lang/Runnable;Ljava/lang/String;)V";
        if (receiver && ((named && args.size() == 3) || (grouped && args.size() == 4) ||
                         (with_stack && args.size() == 5))) {
            const size_t target_index = named ? 1 : 2;
            const Value& thread_name = args[target_index + 1];
            if (thread_name.isNull() || thread_name.type == ValueType::VOID ||
                (thread_name.type == ValueType::INT && thread_name.asInt() == 0)) {
                throwException("Ljava/lang/NullPointerException;", "Thread name is null");
                return Value();
            }
            // The host owns worker scheduling and stack sizing. Retain the Java name and target.
            receiver->setField("java.lang.Thread.target", args[target_index]);
            receiver->setField("java.lang.Thread.name", thread_name);
            return Value();
        }
    }
    if (!receiver) {
        handled = false;
        return Value();
    }
    if (name == "isInterrupted" && method.descriptor == "()Z") {
        const auto entry = threads_.find(receiver);
        const auto* future = entry == threads_.end() ? nullptr : entry->second->active_future;
        return Value::makeBool(future && future->getField("interrupted").asBool());
    }
    if (name == "run" && method.descriptor == "()V") {
        const Value target = receiver->getField("java.lang.Thread.target");
        if (!asJavaObject(target)) return Value();
        MethodInfo runnable;
        runnable.class_name = kRunnable;
        runnable.name = "run";
        runnable.descriptor = "()V";
        bool lambda = false;
        dispatchThread(runnable, {target}, lambda);
        if (!lambda) invokeLambda(runnable, {target}, lambda);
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
    if (name == "getName" && method.descriptor == "()Ljava/lang/String;") {
        if (!receiver->hasField("java.lang.Thread.name")) {
            static std::atomic<uint64_t> next_name{0};
            const auto label = receiver == asJavaObject(main_execution_.current_thread) ? "main" :
                "Thread-" + std::to_string(next_name.fetch_add(1, std::memory_order_relaxed));
            receiver->setField("java.lang.Thread.name", Value::makeString(label));
        }
        return receiver->getField("java.lang.Thread.name");
    }
    if (name == "setName" && method.descriptor == "(Ljava/lang/String;)V") {
        if (args.size() < 2 || args[1].isNull() || args[1].type == ValueType::VOID ||
            (args[1].type == ValueType::INT && args[1].asInt() == 0)) {
            throwException("Ljava/lang/NullPointerException;", "Thread name is null");
            return Value();
        }
        receiver->setField("java.lang.Thread.name", args[1]);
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
        if (name == "isAlive") return Value::makeBool((task && !task->finished) ||
            receiver == asJavaObject(main_execution_.current_thread));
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
