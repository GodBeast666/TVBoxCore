#include "interpreter/bytecode_interpreter.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <set>
#include <typeinfo>
#include <unordered_map>

#include "dex/dex_utils.h"
#include "dex/arm64_constructor.h"
#include "platform/common/platform.h"
#include "json/json_builder.h"
#include "runtime/java_json.h"
#include "runtime/java_object.h"
#include "runtime/java_net_crypto.h"
#include "runtime/java_string.h"
#include "spider/playback_route.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kLogTag = "interp";
constexpr char kDexNative[] = "Lcom/github/catvod/spider/DexNative;";
// 加固壳的 ARM64 桥类。DEX 里只声明 native 方法（code_off=0），实现由
// JNI_OnLoad + RegisterNatives 动态注册，因此按导出符号名查找一定落空。
constexpr char kNativeAmns[] = "Lcom/github/catvod/spider/NativeAmns;";
constexpr char kHideUtils[] = "Lcom/github/catvod/spider/HideUtils;";
constexpr char kGetSpiderSignature[] = "(Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/Object;";
constexpr char kProxySignature[] = "(Ljava/util/Map;)[Ljava/lang/Object;";
constexpr char kProxyOrigin[] = "Lcom/github/catvod/spider/ProxyOrigin;";
constexpr size_t kMaxDexArrayLength = (128u << 20) / sizeof(Value);

std::string safeExceptionDetail(std::string detail) {
    std::string lower = detail;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    if (detail.find("://") != std::string::npos || lower.find("token") != std::string::npos ||
        lower.find("cookie") != std::string::npos || lower.find("password") != std::string::npos ||
        lower.find("secret") != std::string::npos || lower.find("sign") != std::string::npos ||
        detail.find("令牌") != std::string::npos || detail.find("密码") != std::string::npos ||
        detail.find("签名") != std::string::npos) return "<redacted>";
    std::replace_if(detail.begin(), detail.end(), [](unsigned char value) {
        return value < 0x20 || value == '"' || value == 92;
    }, ' ');
    if (detail.size() > 160) detail = detail.substr(0, 160) + "...";
    return detail;
}

inline uint16_t readU2(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

inline uint32_t readU4(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint32_t readUleb(const uint8_t*& p) {
    uint32_t result = 0;
    int shift = 0;
    while (true) {
        uint8_t byte = *p++;
        result |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) break;
        shift += 7;
        if (shift > 35) break;
    }
    return result;
}

inline int32_t readSleb(const uint8_t*& p) {
    int32_t result = 0;
    int shift = 0;
    uint8_t byte = 0;
    do {
        byte = *p++;
        result |= static_cast<int32_t>(byte & 0x7F) << shift;
        shift += 7;
    } while (byte & 0x80);

    if (shift < 32 && (byte & 0x40)) {
        result |= -(1 << shift);
    }
    return result;
}

template <class Matches>
bool findCatchHandler(const CallFrame& frame, uint32_t pc, uint32_t& handler_pc, Matches matches) {
    if (frame.code.tries == nullptr || frame.code.tries_size == 0 ||
        frame.code.handlers == nullptr) {
        return false;
    }

    for (uint32_t i = 0; i < frame.code.tries_size; ++i) {
        const uint8_t* entry = frame.code.tries + static_cast<size_t>(i) * 8;
        const uint32_t start = readU4(entry);
        const uint16_t count = readU2(entry + 4);
        const uint16_t handler_offset = readU2(entry + 6);

        if (pc < start || pc >= start + count) continue;
        if (handler_offset == 0) continue;

        const uint8_t* handler = frame.code.handlers + handler_offset;
        const int32_t size = readSleb(handler);
        const int32_t pair_count = size > 0 ? size : -size;

        for (int32_t pair = 0; pair < pair_count; ++pair) {
            const uint32_t type_idx = readUleb(handler);
            const uint32_t address = readUleb(handler);

            const std::string catch_type = frame.dex->getType(type_idx);
            if (matches(catch_type)) {
                handler_pc = address;
                return true;
            }
        }

        if (size <= 0 && matches(std::string{})) {    // 带 catch-all
            const uint32_t address = readUleb(handler);
            handler_pc = address;
            return true;
        }
    }

    return false;
}

// A missing host implementation alone does not prove the external class is absent.
// Only opt into linkage errors for explicit optional-dependency guards. Keep the
// existing host fallback for unguarded calls and ordinary catch(Exception) paths.
bool guardsOptionalDependency(const CallFrame* caller) {
    if (!caller || caller->pc == 0) return false;
    uint32_t unused = 0;
    return findCatchHandler(*caller, caller->pc - 1, unused, [](const std::string& type) {
        return type == "Ljava/lang/NoClassDefFoundError;" || type == "Ljava/lang/LinkageError;";
    });
}

inline bool isWideType(const std::string& descriptor) {
    return descriptor == "J" || descriptor == "D";
}

ValueType valueTypeOf(const std::string& descriptor) {
    if (descriptor == "Z") return ValueType::BOOLEAN;
    if (descriptor == "B") return ValueType::BYTE;
    if (descriptor == "C") return ValueType::CHAR;
    if (descriptor == "S") return ValueType::SHORT;
    if (descriptor == "I") return ValueType::INT;
    if (descriptor == "J") return ValueType::LONG;
    if (descriptor == "F") return ValueType::FLOAT;
    if (descriptor == "D") return ValueType::DOUBLE;
    return ValueType::OBJECT;
}

// 字段未显式赋值时的 Java 默认值
Value defaultValueOf(const std::string& descriptor) {
    if (descriptor == "Z") return Value::makeBool(false);
    if (descriptor == "J") return Value::makeLong(0);
    if (descriptor == "F") return Value::makeFloat(0.0f);
    if (descriptor == "D") return Value::makeDouble(0.0);
    if (!descriptor.empty() && (descriptor[0] == 'L' || descriptor[0] == '[')) {
        return Value::makeObject(nullptr);
    }
    return Value::makeInt(0);
}

// valueTypeOf(descriptor.substr(1)) for an array descriptor, without the copy.
ValueType arrayElementType(const std::string& descriptor) {
    if (descriptor.size() == 2) {
        switch (descriptor[1]) {
            case 'Z': return ValueType::BOOLEAN;
            case 'B': return ValueType::BYTE;
            case 'C': return ValueType::CHAR;
            case 'S': return ValueType::SHORT;
            case 'I': return ValueType::INT;
            case 'J': return ValueType::LONG;
            case 'F': return ValueType::FLOAT;
            case 'D': return ValueType::DOUBLE;
            default: break;
        }
    }
    return ValueType::OBJECT;
}

// DEX const and const-wide carry untyped bits. Interpret them at a typed use,
// leaving the explicit int-to-float and long-to-double opcodes as numeric casts.
float dexFloat(const Value& value) {
    if (value.type != ValueType::INT) return value.asFloat();
    float result;
    static_assert(sizeof(result) == sizeof(value.data.i));
    std::memcpy(&result, &value.data.i, sizeof(result));
    return result;
}

double dexDouble(const Value& value) {
    if (value.type != ValueType::LONG) return value.asDouble();
    double result;
    static_assert(sizeof(result) == sizeof(value.data.j));
    std::memcpy(&result, &value.data.j, sizeof(result));
    return result;
}

Value typedRegister(const std::string& descriptor, const Value& value) {
    if (value.type == ValueType::LONG && descriptor == "D") return Value::makeDouble(dexDouble(value));
    if (value.type == ValueType::INT && descriptor == "F") return Value::makeFloat(dexFloat(value));
    return value;
}

// 按声明类型归一化取值
Value normalizeValue(const std::string& descriptor, const Value& value) {
    if (value.type != ValueType::VOID) return typedRegister(descriptor, value);
    return defaultValueOf(descriptor);
}

Value normalizeReference(const Value& value) {
    // DEX encodes a null reference as const/4 with a value of zero.
    if (value.type == ValueType::VOID || (value.type == ValueType::INT && value.asInt() == 0)) {
        return Value::makeObject(nullptr);
    }
    return value;
}

bool referencesEqual(const Value& x, const Value& y) {
    return x.referenceIdentity() == y.referenceIdentity();
}

bool isBinaryClassName(const std::string& name) {
    if (name.empty() || name.front() == '.' || name.back() == '.') return false;
    bool segment_empty = true;
    for (const unsigned char character : name) {
        if (character == '.') {
            if (segment_empty) return false;
            segment_empty = true;
            continue;
        }
        if (character == '/' || character == ';' || character == '[' || character == ']' ||
            character == '\\' || character == 0 || character <= 0x20) {
            return false;
        }
        segment_empty = false;
    }
    return !segment_empty;
}

} // namespace

// ============================================================================
// 生命周期
// ============================================================================

BytecodeInterpreter::BytecodeInterpreter(const DexBundle& dex_bundle, ObjectHeap& heap)
    : dex_bundle_(dex_bundle), heap_(heap) {}



const std::string& BytecodeInterpreter::instanceFieldKey(const DexFile& dex, uint32_t index) {
    const auto* field = dex.getFieldId(index);
    static const std::string empty;
    if (!field) return empty;
    const auto cached = instance_field_keys_.find(field);
    if (cached != instance_field_keys_.end()) return cached->second;
    const auto& name = dex.getString(field->name_idx);
    const auto& type = dex.getType(field->type_idx);
    const auto owner = dex_bundle_.fieldOwner(dex.getType(field->class_idx), name, type, false);
    return instance_field_keys_.emplace(field, owner.empty() ? name : owner + "->" + name + ':' + type).first->second;
}

namespace {

class HeapMarker final : public HeapTracer {
public:
    explicit HeapMarker(ObjectHeap& heap) : heap_(heap) {}
    using HeapTracer::visit;
    void visit(const JavaObject* object) override {
        if (heap_.mark(object)) pending.push_back(object);
    }
    std::vector<const JavaObject*> pending;

private:
    ObjectHeap& heap_;
};
} // namespace

void BytecodeInterpreter::addRoot(const Value* root) {
    if (root != nullptr) external_roots_.push_back(root);
}

void BytecodeInterpreter::removeRoot(const Value* root) {
    const auto found = std::find(external_roots_.begin(), external_roots_.end(), root);
    if (found != external_roots_.end()) external_roots_.erase(found);
}

const char* BytecodeInterpreter::garbageCollectionBlocker(const ExecutionState& state) const {
    // Only the main execution may collect, and only while no Java thread can run, no host code
    // holds untraced references and every frame above the host entry came from invokeAt.
    if (&state != &main_execution_ || worker_interpreter_ == this) return "worker thread";
    if (running_threads_ != 0) return "java threads running";
    if (state.gc_blockers != 0) return "host call holds arguments";
    if (state.initialization_depth != 0) return "class initialization";
    if (state.handle_depth != 0) return "method handle call";
    if (state.exception_pending) return "pending exception";
    for (const auto& pool : executor_pools_) {
        if (pool.second.workers != 0) return "executor workers";
    }
    auto& stack = const_cast<StackMachine&>(state.stack);
    for (size_t i = 1; i < static_cast<size_t>(stack.depth()); ++i) {
        const auto* frame = stack.frameAt(i);
        if (frame == nullptr || !frame->managed_entry) return "frame entered from host code";
    }
    return nullptr;
}

void BytecodeInterpreter::markRoots(HeapTracer& tracer) const {
    for (const auto* root : external_roots_) tracer.visit(*root);
    for (const auto* value : {&application_, &spider_api_, &system_dns_, &safe_dns_, &dex_native_loader_}) {
        tracer.visit(*value);
    }
    const auto& state = main_execution_;
    auto& stack = const_cast<StackMachine&>(state.stack);
    for (size_t i = 0; i < static_cast<size_t>(stack.depth()); ++i) {
        const auto* frame = stack.frameAt(i);
        if (frame == nullptr) continue;
        tracer.visit(frame->defining_loader);
        for (const auto& value : frame->registers) tracer.visit(value);
        tracer.visit(frame->result);
        tracer.visit(frame->exception);
    }
    tracer.visit(state.pending_exception);
    tracer.visit(state.current_thread);
    for (const auto& [key, value] : state.thread_locals) {
        tracer.visit(key);
        tracer.visit(value);
    }
    for (const auto& args : state.argument_pool) {
        for (const auto& value : args) tracer.visit(value);
    }
    for (const auto* args : state.rooted_arguments) {
        for (const auto& value : *args) tracer.visit(value);
    }
    for (const auto& [key, task] : threads_) {
        tracer.visit(key);
        if (task) {
            tracer.visit(task->executor);
            tracer.visit(task->active_future);
        }
    }
    for (const auto& [key, pool] : executor_pools_) {
        tracer.visit(key);
        for (const auto& pending : pool.pending) tracer.visit(pending.future);
    }
    for (const auto& [key, queue] : completion_queues_) {
        tracer.visit(key);
        tracer.visit(queue.executor);
        for (const auto& value : queue.completed) tracer.visit(value);
    }
    for (const auto& [queue, waiting] : transfers_) {
        tracer.visit(queue);
        for (const auto* transfer : waiting) tracer.visit(transfer->item);
    }
    for (const auto& entry : monitors_) tracer.visit(entry.second.receiver);
    for (const auto& entry : bootstrap_class_objects_) tracer.visit(entry.second);
    for (const auto* table : {&class_objects_, &loaded_classes_}) {
        for (const auto& [loader, classes] : *table) {
            tracer.visit(loader);
            for (const auto& entry : classes) tracer.visit(entry.second);
        }
    }
    for (const auto& entry : native_html_nodes_) tracer.visit(entry.first);
    for (const auto& entry : native_html_element_types_) tracer.visit(entry.first);
    for (const auto& tree : native_html_wrappers_) {
        for (const auto& entry : tree.second) tracer.visit(entry.second);
    }
    for (const auto& entry : native_html_attribute_maps_) tracer.visit(entry.first);
    for (const auto& entry : invoke_cache_) tracer.visit(entry.resolved_loader);
    for (const auto& entry : dex_native_spiders_) tracer.visit(entry.second);
    for (const auto& entry : static_fields_) tracer.visit(entry.second);
    for (const auto& entry : failed_initializations_) tracer.visit(entry.second);
    for (const auto* boxed : byte_boxes_) tracer.visit(boxed);
    for (const auto& [loader, methods] : linked_call_sites_) {
        tracer.visit(loader);
        for (const auto& method : methods) {
            for (const auto& site : method.second) tracer.visit(site.second);
        }
    }
    for (const auto& key : initialized_static_methods_) tracer.visit(key.loader);
}

void BytecodeInterpreter::collectGarbage() {
    const auto started = std::chrono::steady_clock::now();
    const size_t before_objects = heap_.objectCount();
    const size_t before_bytes = heap_.usedBytes();
    const auto epoch = heap_.beginMark();
    HeapMarker marker(heap_);
    markRoots(marker);
    const JavaObject* unsupported = nullptr;
    while (!marker.pending.empty()) {
        const auto* object = marker.pending.back();
        marker.pending.pop_back();
        if (!object->traceReferences(marker)) {
            unsupported = object;
            break;
        }
    }
    if (unsupported != nullptr) {
        // A live object of an undeclared type may hold references; keep everything this time.
        gc_backoff_bytes_ = std::max<size_t>(32u << 20, heap_.allocatedSinceSweep());
        TVBOX_LOGD("gc", "collection skipped: live %s has no reference map", unsupported->class_name.c_str());
        return;
    }
    gc_backoff_bytes_ = 0;
    // The pool is not a GC root. Drop unreachable boxed and inline strings before sweep.
    for (auto it = interned_strings_.begin(); it != interned_strings_.end();) {
        const auto* boxed = asJavaObject(it->second);
        if (boxed ? boxed->gc_mark != epoch : it->second.soleStringOwner()) it = interned_strings_.erase(it);
        else ++it;
    }
    const size_t freed = heap_.sweep();
    // Reused frames above the stack top may still point at freed objects.
    auto& stack = main_execution_.stack;
    for (size_t i = static_cast<size_t>(stack.depth()); i < stack.allocatedFrames(); ++i) {
        if (auto* frame = stack.frameAt(i)) {
            frame->registers.clear();
            frame->result = Value();
            frame->exception = Value();
            frame->defining_loader = nullptr;
        }
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    TVBOX_LOGD("gc", "freed=%zu/%zu objects bytes=%zu->%zu pause_us=%lld", freed, before_objects,
               before_bytes, heap_.usedBytes(), static_cast<long long>(elapsed));
}

bool BytecodeInterpreter::executionCheckpoint(CallFrame& frame) {
    auto& state = execution();
    const size_t count = state.instruction_count;
    if (state.cpu_exceeded) return false;
    const DexFile& dex = *frame.dex;
    if (count > instruction_limit_) {
        setError(dex_bundle_.entryName(dex) + "：指令数超过上限，" + frame.method->class_name +
                 "->" + frame.method->name + frame.method->descriptor + " @ " + std::to_string(frame.pc));
        return false;  // check_at stays at or below the count, so every later instruction stops too
    }
    // A lone worker still yields so the host can observe deadlines and cancellation.
    // With multiple workers retain the shorter quantum for Java-level contention.
    if (running_threads_ != 0 && (count & (running_threads_ == 1 ? 1023 : 63)) == 0) {
        yieldExecution();
    }
    if ((count & 0xffff) == 0 && cpu_limit_ticks_ > 0 && state.cpu_start_ticks >= 0) {
        const int64_t now = platform::threadCpuTicks();
        if (now >= 0 && now - state.cpu_start_ticks > cpu_limit_ticks_) {
            state.cpu_exceeded = true;
            state.check_at = 0;
            setError(dex_bundle_.entryName(dex) + "：CPU 时间超过上限（" +
                     std::to_string(cpu_limit_ticks_ / 10000) + " ms，已执行 " +
                     std::to_string(count) + " 条指令），" + frame.method->class_name +
                     "->" + frame.method->name + frame.method->descriptor + " @ " + std::to_string(frame.pc));
            return false;
        }
    }
    if ((count & 0xfffff) == 0) {
        TVBOX_LOGD("dex_sample", "instructions=%zu thread_cpu_ticks=%lld %s->%s%s pc=%u",
                   count, static_cast<long long>(platform::threadCpuTicks()),
                   frame.method->class_name.c_str(), frame.method->name.c_str(),
                   frame.method->descriptor.c_str(), frame.pc);
    }
    if (heap_.allocatedSinceSweep() >= std::max(gc_threshold_bytes_, gc_threshold_bytes_ == 0 ? 0 : heap_.liveBytesAfterSweep()) + gc_backoff_bytes_ &&
        true) {
        if (const char* blocker = garbageCollectionBlocker(state)) {
            const size_t allocated = heap_.allocatedSinceSweep();
            if (gc_deferred_logged_ == 0 || allocated >= gc_deferred_logged_ + (256u << 20) || allocated < gc_deferred_logged_) {
                gc_deferred_logged_ = allocated;
                const auto& stack = state.stack;
                const CallFrame* top = stack.current();
                TVBOX_LOGD("gc", "collection deferred: %s allocated=%zu depth=%d method=%s->%s", blocker,
                           allocated, stack.depth(), top ? top->method->class_name.c_str() : "-",
                           top ? top->method->name.c_str() : "-");
                auto& frames = const_cast<StackMachine&>(stack);
                for (size_t i = 0; i < static_cast<size_t>(frames.depth()); ++i) {
                    const auto* item = frames.frameAt(i);
                    TVBOX_LOGD("gc", "  frame %zu managed=%d %s->%s%s", i, item->managed_entry ? 1 : 0,
                               item->method->class_name.c_str(), item->method->name.c_str(),
                               item->method->descriptor.c_str());
                }
            }
        } else {
            gc_deferred_logged_ = 0;
            collectGarbage();
        }
    }
    // Next multiple of 64 holds every periodic boundary above; stop early for the limit.
    size_t next = (count | 63) + 1;
    if (instruction_limit_ < next - 1) next = instruction_limit_ + 1;
    state.check_at = next;
    return true;
}

bool BytecodeInterpreter::hostCastIdentity(const std::string& actual, const std::string& target) {
    // dynamicInstanceOf(x, T) is true when x's class is exactly T and T's base component is a
    // primitive or a class outside the DEX: each array level recurses down to isAssignable(T, T).
    if (actual.empty() || actual != target) return false;
    auto& entry = host_casts_[(reinterpret_cast<uintptr_t>(&target) >> 4) % host_casts_.size()];
    if (entry.target != &target) {
        const auto base = target.find_first_not_of('[');
        const bool primitive = base != std::string::npos && base > 0 && base + 1 == target.size();
        entry.host = base != std::string::npos &&
            (primitive || dex_bundle_.findClass(base == 0 ? target : target.substr(base)) == nullptr);
        entry.target = &target;
    }
    return entry.host;
}

void BytecodeInterpreter::resetInstructionCount() {
    auto& state = execution();
    state.instruction_count = 0;
    state.check_at = 0;
    state.empty_http_response = false;
    state.unpresented_choice_dialog = false;
    state.last_http_error_status = 0;
    state.http_rejected = false;
    state.cpu_exceeded = false;
    state.cpu_start_ticks = cpu_limit_ticks_ > 0 ? platform::threadCpuTicks() : -1;
}

void BytecodeInterpreter::setError(const std::string& message) {
    execution().last_error = message;
    TVBOX_LOGW(kLogTag, "%s", message.c_str());
}

Value BytecodeInterpreter::makeExceptionValue(const std::string& class_name,
                                              const std::string& message) {
    JavaObject* exception = heap_.createInstance(class_name);
    if (exception != nullptr) {
        if (dex_bundle_.findClass(class_name) != nullptr) {
            exception->defining_loader = currentClassLoader();
        }
        exception->setField("detailMessage", Value::makeString(message));
    }
    return Value::makeObject(exception);
}

void BytecodeInterpreter::throwException(const std::string& class_name,
                                         const std::string& message) {
    execution().pending_exception = makeExceptionValue(class_name, message);
    execution().exception_pending = true;
}

// ============================================================================
// 调用入口
// ============================================================================

Value BytecodeInterpreter::invoke(ResolvedMethod method, const std::vector<Value>& args,
                                  JavaObject* defining_loader) {
    ExecutionScope scope(*this);
    const bool managed = execution().managed_call_pending;
    execution().managed_call_pending = false;
    if (!method) return Value();
    if (method.method->method_idx == NO_INDEX && method.method->class_name == kCatVodSpiderClass) {
        return invokeSpiderBase(*method.method, args, managed, defining_loader);
    }
    if (defining_loader == nullptr && !method.method->is_static && !args.empty()) {
        if (auto* receiver = asJavaObject(args.front())) defining_loader = receiver->defining_loader;
    }
    if (defining_loader == nullptr) {
        if (const auto* frame = stack().current()) defining_loader = frame->defining_loader;
    }
    if (defining_loader == nullptr && dex_bundle_.findClass(method.method->class_name) != nullptr) {
        defining_loader = asJavaObject(systemClassLoader());
    }
    Value native_html_result;
    if (tryNativeHtmlStaticSelector(*method.method, args, native_html_result)) {
        return native_html_result;
    }
    if (tryNativeHtmlParse(*method.method, args, defining_loader, native_html_result)) {
        return native_html_result;
    }
    if (!method.method->is_static &&
        tryNativeHtmlMethod(*method.method, args, native_html_result)) {
        return native_html_result;
    }
    auto result = runFrame(*method.dex, *method.method, args, defining_loader, managed);
    if (worker_interpreter_ != this && execution().stack.empty() && running_threads_ != 0) {
        TVBOX_LOGD(kLogTag, "host return before thread join: %s type=%d failed=%d",
                   method.method->name.c_str(), static_cast<int>(result.type), callFailed() ? 1 : 0);
    }
    return result;
}

Value BytecodeInterpreter::invokeSpiderInit(ResolvedMethod method, const std::vector<Value>& args, bool application_hook) {
    ExecutionScope scope(*this);
    spider_init_scope_ = true;
    application_hook_scope_ = application_hook;
    return invoke(method, args);
}

bool BytecodeInterpreter::tryNativeHtmlStaticSelector(const MethodInfo& method,
                                                       const std::vector<Value>& args,
                                                       Value& result) {
    if (!method.is_static || method.name != "yq" || args.size() != 2 || method.parameter_types.size() != 2 ||
        method.parameter_types[0] != "Ljava/lang/String;" ||
        method.parameter_types[1] != method.return_type ||
        args[0].isNull() ||
        (args[0].type != ValueType::STRING && classNameOf(args[0]) != "Ljava/lang/String;")) return false;
    auto* context = asJavaObject(args[1]);
    const auto found = native_html_nodes_.find(context);
    if (context == nullptr || found == native_html_nodes_.end()) return false;
    // AD.yq(String, hs) is Selector.selectFirst in this relocated Jsoup ABI.
    const auto prefix = method.class_name.substr(0, method.class_name.rfind('/') + 1);
    if (method.class_name != prefix + "AD;" || method.return_type != prefix + "hs;") return false;

    const auto matches = found->second.tree->select(found->second.node, javaStringOf(args[0]));
    if (matches.empty()) {
        result = Value::makeObject(nullptr);
        return true;
    }
    auto& wrappers = native_html_wrappers_[found->second.tree.get()];
    auto wrapper = wrappers.find(matches.front());
    if (wrapper != wrappers.end()) {
        result = Value::makeObject(wrapper->second);
        return true;
    }
    JavaObject* element = newObjectForLoader(method.return_type, context->defining_loader);
    if (element == nullptr) return false;
    native_html_nodes_[element] = {found->second.tree, matches.front()};
    wrappers[matches.front()] = element;
    result = Value::makeObject(element);
    return true;
}

bool BytecodeInterpreter::tryNativeHtmlParse(const MethodInfo& method,
                                             const std::vector<Value>& args,
                                             JavaObject* defining_loader,
                                             Value& result) {
    // Only ru.yq(String) and rS.tF(String, String) are parse entry points; test the name first.
    if (!method.is_static || (method.name != "yq" && method.name != "tF") ||
        method.return_type.empty() || method.return_type.front() != 'L' ||
        args.empty() || args.front().isNull() ||
        (args.front().type != ValueType::STRING && classNameOf(args.front()) != "Ljava/lang/String;")) return false;
    const auto prefix = method.class_name.substr(0, method.class_name.rfind('/') + 1);
    const bool parse_one = method.class_name == prefix + "ru;" && method.name == "yq" && args.size() == 1;
    const bool parse_two = method.class_name == prefix + "rS;" && method.name == "tF" && args.size() == 2;
    if ((!parse_one && !parse_two) || method.return_type != prefix + "hB;") return false;
    if (method.parameter_types.empty() || method.parameter_types.front() != "Ljava/lang/String;") return false;
    for (const auto& parameter : method.parameter_types) {
        if (parameter != "Ljava/lang/String;") return false;
    }

    const auto* document_class = dex_bundle_.findClass(method.return_type);
    if (document_class == nullptr ||
        !dex_bundle_.findMethod(method.return_type, "Fo", "()Ljava/lang/String;") ||
        !dex_bundle_.findMethod(method.return_type, "tl", "()Ljava/lang/String;") ||
        !dex_bundle_.findMethod(method.return_type, "N", "(Ljava/lang/String;)Ljava/lang/String;")) return false;

    const MethodInfo* select_method = nullptr;
    for (const ClassInfo* current = document_class; current != nullptr;) {
        const DexFile* dex = dex_bundle_.findDex(current->name);
        if (dex == nullptr) break;
        auto inspect = [&](const std::vector<uint32_t>& indices) {
            for (uint32_t index : indices) {
                const MethodInfo* candidate = dex->getMethod(index);
                if (candidate == nullptr || candidate->name != "cS" || candidate->parameter_types.size() != 1 ||
                    candidate->parameter_types.front() != "Ljava/lang/String;" ||
                    candidate->return_type.empty() || candidate->return_type.front() != 'L') continue;
                const auto* list_class = dex_bundle_.findClass(candidate->return_type);
                if (list_class != nullptr && list_class->super_name == "Ljava/util/ArrayList;") {
                    select_method = candidate;
                    return true;
                }
            }
            return false;
        };
        if (inspect(current->virtual_methods) || inspect(current->direct_methods)) break;
        current = dex_bundle_.findClass(current->super_name);
    }
    if (select_method == nullptr) return false;

    if (parse_two && args[1].isNull()) return false;
    const std::string html = javaStringOf(args.front());
    const std::string base_url = parse_two ? javaStringOf(args[1]) : std::string();
    auto tree = NativeHtmlTree::parse(html, base_url);
    if (!tree || tree->root() == nullptr) return false;
    auto* document = newObjectForLoader(method.return_type, defining_loader);
    if (document == nullptr) return false;
    native_html_nodes_[document] = {std::move(tree), nullptr};
    native_html_nodes_[document].node = native_html_nodes_[document].tree->root();
    native_html_wrappers_[native_html_nodes_[document].tree.get()][native_html_nodes_[document].node] = document;
    native_html_element_types_[document] = select_method->class_name;
    TVBOX_LOGD(kLogTag, "native HTML5 parse: %zu bytes, document=%s, element=%s, sha256=%s",
               html.size(), method.return_type.c_str(), select_method->class_name.c_str(),
               crypto::sha256Hex(html).c_str());
    result = Value::makeObject(document);
    return true;
}

bool BytecodeInterpreter::tryNativeHtmlMethod(const MethodInfo& method,
                                              const std::vector<Value>& args,
                                              Value& result) {
    if (args.empty() || native_html_nodes_.empty()) return false;
    auto* receiver = asJavaObject(args.front());
    const auto found = native_html_nodes_.find(receiver);
    if (receiver == nullptr || found == native_html_nodes_.end() || found->second.node == nullptr) return false;
    const auto& handle = found->second;
    const bool attribute_map = native_html_attribute_maps_.count(receiver) != 0;
    const bool string_argument = args.size() == 2 && !args[1].isNull() &&
        (args[1].type == ValueType::STRING || classNameOf(args[1]) == "Ljava/lang/String;");
    const std::string argument_text = string_argument ? javaStringOf(args[1]) : std::string();
    const auto wrapperFor = [&](lxb_dom_node* node) -> JavaObject* {
        if (node == nullptr) return nullptr;
        auto& wrappers = native_html_wrappers_[handle.tree.get()];
        const auto existing = wrappers.find(node);
        if (existing != wrappers.end()) return existing->second;
        const std::string wrapper_type = native_html_element_types_.count(receiver)
            ? native_html_element_types_.at(receiver) : receiver->class_name;
        JavaObject* wrapper = newObjectForLoader(wrapper_type, receiver->defining_loader);
        if (wrapper != nullptr) {
            native_html_nodes_[wrapper] = {handle.tree, node};
            wrappers[node] = wrapper;
        }
        return wrapper;
    };

    if (attribute_map && string_argument && method.name == "G" &&
        method.return_type == "Ljava/lang/String;") {
        result = Value::makeString(handle.tree->attribute(handle.node, argument_text));
        return true;
    }
    if (attribute_map && string_argument && method.name == "dT" && method.return_type == "Z") {
        result = Value::makeBool(handle.tree->hasAttribute(handle.node, argument_text));
        return true;
    }
    if (!attribute_map && string_argument && method.name == "G4" &&
        method.descriptor == "(Ljava/lang/String;)Z" && argument_text.compare(0, 4, "abs:") != 0) {
        result = Value::makeBool(handle.tree->hasAttribute(handle.node, argument_text));
        return true;
    }

    if (!attribute_map && method.name == "tF" && method.parameter_types.empty() &&
        method.return_type.size() > 1 && method.return_type.front() == 'L' &&
        dex_bundle_.findMethod(method.return_type, "G", "(Ljava/lang/String;)Ljava/lang/String;")) {
        JavaObject* attributes = newObjectForLoader(method.return_type, receiver->defining_loader);
        if (attributes == nullptr) return false;
        native_html_nodes_[attributes] = handle;
        native_html_attribute_maps_[attributes] = true;
        result = Value::makeObject(attributes);
        return true;
    }

    if (!attribute_map && method.name == "cS" && string_argument && method.parameter_types.size() == 1 &&
        method.parameter_types.front() == "Ljava/lang/String;" &&
        method.return_type.size() > 1 && method.return_type.front() == 'L') {
        const auto* list_class = dex_bundle_.findClass(method.return_type);
        if (list_class != nullptr && list_class->super_name == "Ljava/util/ArrayList;") {
            JavaObject* list_object = newObjectForLoader(method.return_type, receiver->defining_loader);
            auto* list = dynamic_cast<JavaList*>(list_object);
            if (list == nullptr) return false;
            const auto nodes = handle.tree->select(handle.node, argument_text);
            TVBOX_LOGD(kLogTag, "native DOM select %s -> %zu", argument_text.c_str(), nodes.size());
            for (lxb_dom_node* node : nodes) {
                JavaObject* element = wrapperFor(node);
                if (element == nullptr) return false;
                list->add(Value::makeObject(element));
            }
            result = Value::makeObject(list_object);
            return true;
        }
    }

    if (string_argument && method.name == "N" && method.return_type == "Ljava/lang/String;") {
        result = Value::makeString(handle.tree->attribute(handle.node, argument_text));
        return true;
    }
    if (method.name == "t0" && method.return_type == "I" && method.parameter_types.empty()) {
        result = Value::makeInt(static_cast<int32_t>(handle.tree->childCount(handle.node)));
        return true;
    }
    if ((method.name == "O" || method.name == "W") && method.parameter_types.empty() &&
        method.return_type.size() > 1 && method.return_type.front() == 'L') {
        auto* node = method.name == "O" ? handle.tree->parent(handle.node)
                                         : handle.tree->nextSibling(handle.node);
        result = Value::makeObject(wrapperFor(node));
        return true;
    }
    if (method.name == "i" && args.size() == 2 && args[1].type == ValueType::INT &&
        method.return_type.size() > 1 && method.return_type.front() == 'L') {
        result = Value::makeObject(wrapperFor(handle.tree->child(handle.node,
            static_cast<size_t>(std::max(0, args[1].asInt())))));
        return true;
    }
    if (method.name == "Dr" && method.parameter_types.empty() && method.return_type == "I") {
        result = Value::makeInt(static_cast<int32_t>(handle.tree->siblingIndex(handle.node)));
        return true;
    }
    if (method.name == "F5" && method.parameter_types.empty() && method.return_type == "Z") {
        result = Value::makeBool(handle.tree->parent(handle.node) != nullptr);
        return true;
    }
    if (!attribute_map && method.name == "w" && method.descriptor == "()Z") {
        result = Value::makeBool(handle.tree->hasText(handle.node));
        return true;
    }
    if (method.name == "G" && method.parameter_types.empty() &&
        method.return_type == "Ljava/util/List;") {
        auto* children = heap_.createList();
        for (auto* node = handle.tree->child(handle.node, 0); node; node = handle.tree->nextSibling(node)) {
            children->add(Value::makeObject(wrapperFor(node)));
        }
        result = Value::makeObject(children);
        return true;
    }
    if (string_argument && method.name == "p" && method.return_type == "Z") {
        const std::string classes = handle.tree->attribute(handle.node, "class");
        const std::string requested = argument_text;
        size_t start = 0;
        while (start < classes.size()) {
            while (start < classes.size() && std::isspace(static_cast<unsigned char>(classes[start]))) ++start;
            size_t end = start;
            while (end < classes.size() && !std::isspace(static_cast<unsigned char>(classes[end]))) ++end;
            if (classes.compare(start, end - start, requested) == 0) {
                result = Value::makeBool(true);
                return true;
            }
            start = end;
        }
        result = Value::makeBool(false);
        return true;
    }
    if (method.parameter_types.empty() && method.return_type == "Ljava/lang/String;") {
        if (method.name == "Fo") result = Value::makeString(handle.tree->text(handle.node));
        else if (!attribute_map && method.name == "mG" &&
                 method.class_name == "Lcom/github/catvod/spider/merge/hs;")
            result = Value::makeString(handle.tree->innerHtml(handle.node));
        else if (!attribute_map && method.name == "kR")
            result = Value::makeString(handle.tree->ownText(handle.node));
        else if (method.name == "tl" || method.name == "v" || method.name == "nQ")
            result = Value::makeString(handle.tree->tagName(handle.node));
        else return false;
        return true;
    }
    return false;
}

void BytecodeInterpreter::setApplication(Value application) {
    application_ = std::move(application);
    spider_api_ = Value::makeObject(newObject(kSpiderApiClass));
}

Value BytecodeInterpreter::systemDns() {
    if (system_dns_.asObject() == nullptr) {
        system_dns_ = Value::makeObject(newObject("Lokhttp3/Dns;"));
    }
    return system_dns_;
}

Value BytecodeInterpreter::safeDns() {
    if (safe_dns_.asObject() == nullptr) {
        createBuiltinObject(*this, kCatVodDnsClass, safe_dns_);
    }
    return safe_dns_;
}

void BytecodeInterpreter::bindSpiderSiteKey(JavaObject& object) {
    if (!dex_bundle_.isAssignable(object.class_name, kCatVodSpiderClass)) return;
    const Value key = Value::makeString(spider_key_);
    object.setField("siteKey", key);
    object.setField("Lcom/github/catvod/crawler/Spider;->siteKey:Ljava/lang/String;", key);
}

void BytecodeInterpreter::bindSpiderDialog(const SpiderContext& context) {
    dialogs_ = context.dialogs;
    spider_key_ = context.site_key;
    if (!context.doh_url.empty()) {
        if (auto* dns = dynamic_cast<JavaOkDns*>(asJavaObject(safeDns()))) dns->fallback.endpoint = context.doh_url;
    }
}

Value BytecodeInterpreter::spiderDialog(const Value& spec, const Value& callback) {
    ++dialog_generation_;
    const auto handler = dialogs_ ? std::atomic_load(&dialogs_->handler) : nullptr;
    const auto* definition = dynamic_cast<const JavaJsonObject*>(asJavaObject(spec));
    const bool choice = definition && definition->value.get("androidChoice").asBool();
    const bool image = definition && definition->value.get("androidImage").asBool();
    if (!handler && (choice || image || (definition && definition->value.get("androidInput").asBool()))) {
        if (choice) recordUnpresentedChoiceDialog();
        return Value::makeObject(nullptr);
    }
    if (!handler) {
        throwException("Ljava/lang/IllegalStateException;", "Spider dialog host is unavailable");
        return {};
    }
    if (!definition) {
        throwException("Ljava/lang/IllegalArgumentException;", "Spider dialog requires a JSON object");
        return {};
    }
    const auto definition_json = materializeJson(spec);
    const auto& buttons = definition_json.get("buttons");
    const auto definition_text = toJson(definition_json);
    if (buttons.isArray() && buttons.size() > 3) {
        throwException("Ljava/lang/IllegalArgumentException;", "Spider dialog supports at most three buttons");
        return {};
    }

    std::string feedback;
    while (true) {
        std::string input;
        try {
            runBlockingIo([&] { input = (*handler)(spider_key_, definition_text, feedback); });
        } catch (const std::exception&) {
            throwException("Ljava/lang/IllegalStateException;", "Spider dialog host failed");
            return {};
        }
        if (input.empty()) return Value::makeObject(nullptr);
        if (image) return Value::makeObject(nullptr);
        JsonValue action;
        if (!JsonParser::parse(input, action) || !action.isObject() || !action.get("button").isString() ||
            !action.get("values").isObject()) {
            throwException("Ljava/lang/IllegalArgumentException;", "Spider dialog action requires button and values");
            return {};
        }
        const auto button_id = action.get("button").asString();
        const auto button = std::find_if(buttons.items().begin(), buttons.items().end(),
            [&](const JsonValue& item) { return item.get("id").asString() == button_id; });
        if (button == buttons.items().end() &&
            (buttons.size() != 0 || (button_id != "close" && !(choice && button_id == "select")))) {
            throwException("Ljava/lang/IllegalArgumentException;", "Spider dialog action has an unknown button");
            return {};
        }
        const auto result = Value::makeObject(heap_.create<JavaJsonObject>(action));
        const bool close = button == buttons.items().end() || button->get("close").asBool(true);
        const bool validate = button == buttons.items().end() ||
            !button->get("validate").isArray() || !button->get("validate").empty();
        if (asJavaObject(callback) == nullptr || !validate) {
            if (close) return result;
            feedback = "{}";
            continue;
        }

        MethodInfo call;
        call.class_name = "Lcom/github/catvod/utils/Dialog$Callback;";
        call.name = "onAction";
        call.descriptor = "(Lorg/json/JSONObject;)Lorg/json/JSONObject;";
        bool lambda = false;
        auto reply = invokeLambda(call, {callback, result}, lambda);
        if (!lambda) {
            const auto method = dex_bundle_.findMethod(classNameOf(callback), call.name, call.descriptor);
            if (method) reply = invoke(method, {callback, result});
            else throwException("Ljava/lang/AbstractMethodError;", "Spider dialog callback has no onAction");
        }
        if (execution().exception_pending || hasError()) {
            execution().pending_exception = Value();
            execution().exception_pending = false;
            clearError();
            feedback = R"({"message":"验证失败，请检查输入后重试","close":false})";
            continue;
        }
        const auto* response = dynamic_cast<const JavaJsonObject*>(asJavaObject(reply));
        if (response == nullptr) {
            if (close) return result;
            feedback = "{}";
        } else {
            const auto response_json = materializeJson(reply);
            if (response_json.get("errors").empty() && response_json.get("close").asBool(close)) return result;
            feedback = toJson(response_json);
        }
    }
}

bool BytecodeInterpreter::hasGuestCallback(JavaObject* receiver, const char* owner, const char* name,
                                          const char* descriptor) const {
    if (!receiver) return false;
    const auto& bundle = bundleForDefinition(receiver->defining_loader, receiver->class_name);
    if (!bundle.isAssignable(receiver->class_name, owner)) return false;
    const auto target = bundle.findMethod(receiver->class_name, name, descriptor);
    return target && !target.method->is_static && target.method->hasCode();
}

Value BytecodeInterpreter::invokeByName(const std::string& class_name,
                                        const std::string& method_name,
                                        const std::string& descriptor,
                                        const std::vector<Value>& args) {
    auto* receiver = args.empty() ? nullptr : asJavaObject(args.front());
    auto* loader = receiver && receiver->class_name == class_name && receiver->defining_loader
        ? receiver->defining_loader : currentClassLoader();
    const auto& bundle = bundleForDefinition(loader, class_name);
    auto target = &bundle == &dex_bundle_ ? resolveSpiderMethod(class_name, method_name, descriptor)
                                          : bundle.findMethod(class_name, method_name, descriptor);
    if (!target && &bundle == &dex_bundle_ && class_name == kCatVodSpiderClass && receiver) {
        if (const auto* dex = bundle.findDex(receiver->class_name)) {
            target = externalSpiderMethod(*dex, class_name, method_name, descriptor);
        }
    }
    if (!target && !descriptor.empty()) target = bundle.findMethod(class_name, method_name, "");
    if (target) return invoke(target, args, &bundle == &dex_bundle_ ? nullptr : loader);

    // Named calls and DEX calls must use the same stateful executor and queue objects.
    if (str::startsWith(class_name, "Ljava/util/concurrent/") ||
        (receiver && receiver->hasField("@queueCapacity"))) {
        ExecutionScope scope(*this);
        MethodInfo method;
        method.class_name = class_name;
        method.name = method_name;
        method.descriptor = descriptor;
        bool handled = false;
        const auto result = dispatchThread(method, args, handled);
        if (handled) return result;
    }
    BuiltinRegistry& registry = BuiltinRegistry::instance();
    if (const NativeHandler* handler = registry.find(class_name, method_name, descriptor)) {
        return (*handler)(*this, args, class_name, method_name);
    }

    if (method_name == "getClass" && descriptor == "()Ljava/lang/Class;" && args.size() == 1 &&
        !args.front().isNull() && classNameOf(args.front()) == class_name) {
        if (const auto* handler = registry.find("Ljava/lang/Object;", method_name, descriptor))
            return (*handler)(*this, args, class_name, method_name);
    }

    if ((class_name == "Ljava/lang/Class;" || class_name.compare(0, 19, "Ljava/lang/reflect/") == 0) && !args.empty()) {
        MethodInfo member;
        member.class_name = class_name;
        member.name = method_name;
        member.descriptor = descriptor;
        bool handled = false;
        const auto result = invokeReflection(member, args, handled);
        if (handled) return result;
    }

    // Named calls from JNI must share the interpreter's Java thread identity.
    if (class_name == "Ljava/lang/Thread;") {
        ExecutionScope scope(*this);
        MethodInfo method;
        method.class_name = class_name;
        method.name = method_name;
        method.descriptor = descriptor;
        bool handled = false;
        const auto result = dispatchThread(method, args, handled);
        if (handled) return result;
    }

    // 内置方法表沿继承链向上查找。DEX 中的类可能继承自内建集合类（ArrayList 等），
    // 自身未覆写方法时（例如 merge/h1/g 继承 ArrayList 未声明 iterator()），
    // 需要继续在父类型上找到内置实现。
    {
        std::vector<std::string> pending{class_name};
        std::unordered_set<std::string> visited;
        for (size_t i = 0; i < pending.size() && i < 64; ++i) {
            const std::string current = std::move(pending[i]);
            if (!visited.insert(current).second) continue;
            for (const auto& parent : dex_bundle_.superTypes(current)) pending.push_back(parent);
            if (current == class_name) continue;
            if (const NativeHandler* handler = registry.find(current, method_name, descriptor)) {
                return (*handler)(*this, args, current, method_name);
            }
        }
    }
    setError("未找到方法：" + class_name + "->" + method_name + descriptor);
    return Value();
}

// ============================================================================
// 帧执行
// ============================================================================

Value BytecodeInterpreter::forwardCall(ResolvedMethod target, const std::vector<Value>& args, bool managed) {
    auto& state = execution();
    struct Rooted {
        std::vector<const std::vector<Value>*>& roots;
        Rooted(std::vector<const std::vector<Value>*>& roots, const std::vector<Value>* args) : roots(roots) {
            roots.push_back(args);
        }
        ~Rooted() { roots.pop_back(); }
    } rooted(state.rooted_arguments, &args);
    state.managed_call_pending = managed;
    return invoke(target, args);
}

Value BytecodeInterpreter::runFrame(const DexFile& dex, const MethodInfo& method,
                                    const std::vector<Value>& args,
                                    JavaObject* defining_loader, bool managed, bool unresolved_static) {
    BuiltinRegistry& registry = BuiltinRegistry::instance();

    if (defining_loader == nullptr && !method.is_static && !args.empty()) {
        if (auto* receiver = asJavaObject(args.front())) defining_loader = receiver->defining_loader;
    }
    if (defining_loader == nullptr) {
        if (const auto* parent = stack().current()) defining_loader = parent->defining_loader;
    }
    if (defining_loader == nullptr && dex_bundle_.findClass(method.class_name) != nullptr) {
        defining_loader = asJavaObject(systemClassLoader());
    }

    if (method.class_name == kDexNative && method.is_static && method.name == "danmuStart" &&
        (method.descriptor == "()V" || method.descriptor == "(Z)V")) {
        TVBOX_LOGD(kLogTag, "DexNative.danmuStart: desktop no-op");
        return Value();
    }

    // dex 中不存在实现的内置类，直接走内置方法表
    if (registry.isBuiltinClass(method.class_name)) {
        bool handled = false;
        Value result = dispatchBuiltin(method, args, handled);
        if (handled) return result;
    }

    MethodCode code;
    // 同一 method_idx 可能被多个类的 class_data 声明；按声明类解析，
    // 避免全局表 last-wins 取到别的类的定义体（会表现为方法体跑错、
    // 返回类型不符，例如应返回 Map 却返回 void）。
    if (!dex.getMethodCode(method.class_name, method.method_idx, code) || !code.valid()) {
        if (method.class_name == "Lcom/github/catvod/net/OkHttp;" &&
            method.name == "client" && method.descriptor == "()Lokhttp3/OkHttpClient;") {
            return spiderHttpClient(defining_loader);
        }
        // 加固壳桥类：DexNative 与 NativeAmns 暴露同一组静态 native 方法，
        // 语义与参数一致，只是类名不同（同一厂商的不同打包版本）。
        const bool bridge_class = method.class_name == kDexNative || method.class_name == kNativeAmns;
        if (method.is_native && method.is_static && bridge_class) {
            if (method.name == "getSpider" && method.descriptor == kGetSpiderSignature) {
                return getDexNativeSpider(args);
            }
            if (method.name == "getLoader" &&
                (method.descriptor == "(Ljava/lang/Object;)Ljava/lang/Object;" ||
                 method.descriptor == "(Ljava/lang/Object;Ljava/io/InputStream;)Ljava/lang/Object;")) {
                // 内层 DEX 已由 DexBundle 的 ARM64 载荷展开并入同一 bundle，
                // 因此返回系统类加载即可让后续 loadClass/lookup 找到内层站点类。
                return systemClassLoader();
            }
            if (method.name == "proxyInvoke" &&
                (method.descriptor == "(Ljava/lang/Object;Ljava/lang/Object;)[Ljava/lang/Object;" ||
                 method.descriptor == kProxySignature)) {
                auto proxy = dex_bundle_.declaredMethod(kProxyOrigin, "proxy", kProxySignature);
                // Some companions retain the bridge caller's binary name. Resolve that
                // duplicate only inside the payload, never through the parent wrapper.
                if (!proxy) {
                    // The wrapper can delegate through an initialization helper.
                    for (int i = stack().depth(); i > 0; --i) {
                        const auto* caller = stack().frameAt(i - 1);
                        const auto* entry = caller ? caller->method : nullptr;
                        if (!entry || entry->name != "proxy" || entry->descriptor != kProxySignature ||
                            !entry->is_static || !entry->isPublic()) continue;
                        proxy = dex_bundle_.payloadMethod(entry->class_name, "proxy", kProxySignature);
                        if (proxy && !proxy.method->isPublic()) proxy = {};
                        break;
                    }
                }
                for (int i = 0; proxy && i < stack().depth(); ++i) {
                    const auto* active = stack().frameAt(i);
                    if (active && active->method == proxy.method) proxy = {};
                }
                if (proxy && proxy.method->is_static && proxy.method->hasCode() && !args.empty()) {
                    TVBOX_LOGD(kLogTag, "%s.proxyInvoke: using %s (%s)", method.class_name.c_str(), proxy.method->class_name.c_str(),
                               dex_bundle_.entryName(*proxy.dex).c_str());
                    return invoke(proxy, {args.back()});
                }
                setError(std::string(method.class_name) + ".proxyInvoke: no compatible payload proxy(Map)");
                return Value();
            }
            if (method.name == "getDanmu" && method.descriptor == "(Ljava/lang/Object;Ljava/lang/String;)V") {
                TVBOX_LOGD(kLogTag, "%s.getDanmu: desktop no-op", method.class_name.c_str());
                return Value();
            }
        }
        TVBOX_LOGD(kLogTag, "%s: no code for %s->%s%s idx=%u code_off=%u",
                   dex_bundle_.entryName(dex).c_str(), method.class_name.c_str(),
                   method.name.c_str(), method.descriptor.c_str(),
                   method.method_idx, method.code_off);
        bool handled = false;
        Value result = dispatchBuiltin(method, args, handled);
        const bool native_ctor = method.name == "<init>" && ((method.descriptor == "(I)V" && args.size() == 2) ||
                                  (method.descriptor == "()V" && args.size() == 1));
        if (!handled && method.is_native && !method.is_static && native_ctor && asJavaObject(args.front())) {
            const auto& bundle = bundleForDefinition(defining_loader, method.class_name);
            if (bundle.forwardsConstructor(dex, method)) {
                const auto& owner = dex.findClass(method.class_name)->super_name;
                auto parent = bundle.declaredMethod(owner, method.name, method.descriptor);
                if (!parent && &bundle == &dex_bundle_ && !bundle.findClass(owner)) {
                    parent = externalSpiderMethod(dex, owner, method.name, method.descriptor);
                } else if (parent && (!parent.method->hasCode() || parent.method->is_static || parent.method->isPrivate())) {
                    parent = {};
                }
                if (parent) {
                    TVBOX_LOGD(kLogTag, "JNI direct super: %s -> %s.<init>%s",
                               method.class_name.c_str(), owner.c_str(), method.descriptor.c_str());
                    return invoke(parent, args, defining_loader);
                }
            }
        }
        const size_t receiver_count = method.is_static ? 0 : 1;
        const auto end_params = method.descriptor.find(')');
        const bool object_result_type = end_params != std::string::npos && method.descriptor.compare(end_params, 2, ")L") == 0 && method.descriptor.back() == ';';
        std::string kinds;
        const bool boolean_result_type = end_params != std::string::npos && method.descriptor.substr(end_params) == ")Z";
        bool ordinary = !handled && method.is_native && method.name != "<init>" && end_params != std::string::npos &&
            method.descriptor.front() == '(' && (object_result_type || boolean_result_type || method.descriptor.compare(end_params, std::string::npos, ")V") == 0);
        for (size_t i = 1; ordinary && i < end_params; ++i) {
            const char kind = method.descriptor[i];
            if (kind == 'L') {
                i = method.descriptor.find(';', i);
                if (i >= end_params) { ordinary = false; break; }
            } else if (kind != 'Z' && kind != 'I') { ordinary = false; break; }
            kinds.push_back(kind);
        }
        ordinary = ordinary && kinds.size() <= 6 && args.size() == receiver_count + kinds.size();
        if (!handled && method.is_native && (ordinary || (!method.is_static && native_ctor))) {
            const auto& bundle = bundleForDefinition(defining_loader, method.class_name);
            const auto* declaration = dex.findClass(method.class_name);
            const auto symbol = jniLongSymbol(method);
            // Record only structural metadata at native detail serializers so
            // malformed inputs can be distinguished from JNI marshalling
            // without writing IDs, URLs, or credentials to logs.
            if (method.name == "detailContentVodPlayUrl") {
                for (size_t i = 0; i < args.size(); ++i) {
                    const auto* object = asJavaObject(args[i]);
                    if (args[i].type == ValueType::STRING) {
                        const auto& value = args[i].stringValue();
                        TVBOX_LOGD(kLogTag, "JNI detail argument=%zu type=String length=%zu plus=%zu",
                                   i, value.size(), static_cast<size_t>(std::count(value.begin(), value.end(), '+')));
                    } else if (const auto* list = dynamic_cast<const JavaList*>(object)) {
                        TVBOX_LOGD(kLogTag, "JNI detail argument=%zu type=List size=%zu", i, list->size());
                        for (size_t j = 0; j < list->size(); ++j) {
                            const auto value = list->get(j);
                            if (value.type == ValueType::STRING) {
                                const auto& text = value.stringValue();
                                TVBOX_LOGD(kLogTag, "JNI detail list_item=%zu type=String length=%zu plus=%zu",
                                           j, text.size(), static_cast<size_t>(std::count(text.begin(), text.end(), '+')));
                            } else {
                                TVBOX_LOGD(kLogTag, "JNI detail list_item=%zu type=%s", j,
                                           object ? classNameOf(value).c_str() : "null");
                            }
                        }
                    } else {
                        TVBOX_LOGD(kLogTag, "JNI detail argument=%zu type=%s", i,
                                   object ? classNameOf(args[i]).c_str() : (args[i].isNull() ? "null" : "scalar"));
                    }
                }
            }
            std::optional<int32_t> argument;
            if (native_ctor && args.size() == 2) argument = args[1].asInt();
            const auto propagateNativeException = [&]() {
                if (execution().exception_pending && stack().depth() == 0) {
                    setError("Uncaught JNI exception in " + symbol + ": " + classNameOf(execution().pending_exception));
                    execution().exception_pending = false;
                    execution().pending_exception = Value();
                }
                return Value();
            };
            try {
                for (const auto& library : bundle.arm64Libraries()) {
                    const auto image = bundle.arm64Image(library);
                    if (!image) continue;
                    // JNI references must remain live across nested DEX callbacks.
                    struct JniScope {
                        ExecutionState& state;
                        explicit JniScope(ExecutionState& s) : state(s) {
                            if (state.jni_depth >= 32) throw std::runtime_error("JNI nesting limit");
                            ++state.jni_depth;
                            ++state.gc_blockers;
                        }
                        ~JniScope() { --state.gc_blockers; --state.jni_depth; }
                    } scope(execution());
                    std::vector<Value> local_refs;
                    std::optional<Arm64InitArgs> init_args;
                    if (ordinary) {
                        init_args.emplace();
                        init_args->boolean_result = boolean_result_type;
                        if (method.is_static) init_args->static_owner = method.class_name;
                        for (size_t i = 0; i < kinds.size(); ++i) {
                            const auto& value = args[receiver_count + i];
                            if (kinds[i] == 'L') {
                                local_refs.push_back(value);
                                init_args->arguments.push_back({value.isNull() ? 0 : local_refs.size(), true});
                            } else {
                                const auto bits = kinds[i] == 'Z' ? static_cast<uint32_t>(value.asBool()) : static_cast<uint32_t>(value.asInt());
                                init_args->arguments.push_back({bits, false});
                            }
                        }
                    }
                    uint64_t object_result = 0;
                    auto appendArguments = [&](std::vector<Value>& parameters, const Arm64Arguments& values) {
                        for (const auto& value : values) {
                            if (const auto* integer = std::get_if<int32_t>(&value)) parameters.push_back(Value::makeInt(*integer));
                            else if (const auto* wide = std::get_if<int64_t>(&value)) parameters.push_back(Value::makeLong(*wide));
                            else if (const auto* number = std::get_if<double>(&value)) parameters.push_back(Value::makeDouble(*number));
                            else if (const auto* ref = std::get_if<uint64_t>(&value)) parameters.push_back(*ref ? local_refs.at(*ref - 1) : Value());
                            else if (const auto* boolean = std::get_if<bool>(&value)) parameters.push_back(Value::makeBool(*boolean));
                            else if (std::holds_alternative<Arm64ReceiverArgument>(value)) parameters.push_back(args.front());
                            else if (const auto* cls = std::get_if<Arm64ClassArgument>(&value)) parameters.push_back(classObject(cls->descriptor, defining_loader));
                            else parameters.push_back(Value::makeString(std::get<std::string>(value)));
                        }
                    };
                    // Only unwind acquisitions owned by this guest invocation on an early exit.
                    struct GuestMonitors {
                        BytecodeInterpreter& host;
                        std::vector<JavaObject*> held;
                        ~GuestMonitors() {
                            for (auto it = held.rbegin(); it != held.rend(); ++it) host.exitMonitor(*it);
                        }
                    } guest_monitors{*this, {}};
                    if (runArm64Method(*image, symbol, argument, init_args, [&](const std::string& owner, std::optional<int32_t> arg) {
                        if (!declaration || declaration->super_name != owner) throw std::runtime_error("unexpected JNI constructor owner");
                        auto parent = bundle.declaredMethod(owner, "<init>", arg ? "(I)V" : "()V");
                        // Host-provided classes have method references but no class_def in the JAR.
                        if (!parent && !bundle.findClass(owner)) {
                            for (uint32_t i = 0; i < dex.methodCount(); ++i) {
                                const auto* ref = dex.getMethod(i);
                                if (ref && ref->class_name == owner && ref->name == "<init>" &&
                                    ref->descriptor == (arg ? "(I)V" : "()V")) {
                                    parent = {&dex, ref};
                                    break;
                                }
                            }
                        }
                        if (!parent) throw std::runtime_error("missing DEX parent constructor: " + owner);
                        std::vector<Value> parent_args{args[0]};
                        if (arg) parent_args.push_back(Value::makeInt(*arg));
                        invoke(parent, parent_args, defining_loader);
                        if (callFailed()) throw std::runtime_error("JNI parent constructor failed: " + owner);
                    }, {
                        [&](const std::string& owner, uint64_t context, uint64_t extension) {
                            const auto descriptor = "(Landroid/content/Context;Ljava/lang/String;)V";
                            if (!bundle.isAssignable(method.class_name, owner) || owner == method.class_name)
                                throw std::runtime_error("unexpected JNI init owner: " + owner);
                            const std::vector<Value> parameters{args.front(), context ? local_refs.at(context - 1) : Value(),
                                extension ? local_refs.at(extension - 1) : Value()};
                            auto target = bundle.declaredMethod(owner, "init", descriptor);
                            if (!target && &bundle == &dex_bundle_)
                                target = externalSpiderMethod(dex, owner, "init", descriptor);
                            if (target) invoke(target, parameters, defining_loader);
                            else if (const auto* handler = BuiltinRegistry::instance().find(owner, "init", descriptor))
                                (*handler)(*this, parameters, owner, "init");
                            else throw std::runtime_error("missing JNI nonvirtual init: " + owner);
                            if (callFailed()) throw std::runtime_error("JNI nonvirtual init failed: " + owner);
                        },
                        [&](const std::string& owner, const std::string& name, const std::string& type, bool is_static) {
                            if (is_static && owner == "Ljava/lang/Boolean;" && type == owner && (name == "TRUE" || name == "FALSE")) {
                                boxedBoolean(name == "TRUE");
                                return owner + "->" + name + ":" + type;
                            }
                            if (is_static && owner == "Landroid/os/Build$VERSION;" && name == "SDK_INT" && type == "I") {
                                staticField(owner, name, defining_loader) = Value::makeInt(30);
                                return owner + "->" + name + ":" + type;
                            }
                            if (is_static && owner == "Ljava/util/Locale;" && type == owner &&
                                !bundle.findClass(owner) && asJavaObject(staticField(owner, name, defining_loader))) {
                                return owner + "->" + name + ":" + type;
                            }
                            const auto resolved = bundle.fieldOwner(owner, name, type, is_static);
                            if (resolved.empty()) throw std::runtime_error("missing JNI field: " + owner + "->" + name + ":" + type);
                            if (is_static) {
                                ensureClassInitialized(resolved, defining_loader);
                                if (callFailed()) throw std::runtime_error("JNI static field class initialization failed: " + resolved);
                                TVBOX_LOGD(kLogTag, "JNI static field %s->%s:%s", resolved.c_str(), name.c_str(), type.c_str());
                            }
                            return resolved + "->" + name + ":" + type;
                        },
                        [&](uint64_t receiver_id, const std::string& key, const std::optional<std::string>& text) {
                            auto* receiver = asJavaObject(receiver_id ? local_refs.at(receiver_id - 1) : args.front());
                            if (!receiver) throw std::runtime_error("missing JNI field receiver");
                            if (text && (text->find("\xc0\x80") != std::string::npos || text->find('\xed') != std::string::npos))
                                throw std::runtime_error("modified UTF-8 conversion required for JNI field " + key);
                            receiver->setField(key, text ? Value::makeString(*text) : Value());
                        },
                        [&](const std::string& owner, const std::string& name, const std::string& descriptor, const Arm64Arguments& values) -> uint64_t {
                            std::vector<Value> parameters;
                            appendArguments(parameters, values);
                            const auto target = bundle.declaredMethod(owner, name, descriptor);
                            if (target && !target.method->is_static) throw std::runtime_error("expected static JNI method: " + owner + "->" + name);
                            auto value = target ? invoke(target, parameters, defining_loader) : callMethod(owner, name, descriptor, parameters);
                            if (callFailed()) throw std::runtime_error("JNI static call failed: " + owner + "->" + name);
                            if (descriptor.back() == 'V') return 0;
                            if (descriptor.substr(descriptor.find(')') + 1) == "D") {
                                const double number = value.asDouble();
                                uint64_t bits;
                                static_assert(sizeof(bits) == sizeof(number));
                                std::memcpy(&bits, &number, sizeof(bits));
                                return bits;
                            }
                            if (descriptor.back() == 'J') return static_cast<uint64_t>(value.asLong());
                            if (descriptor.substr(descriptor.find(')') + 1) == "I") return static_cast<uint32_t>(value.asInt());
                            if (descriptor.back() == 'Z') return value.asBool() ? 1 : 0;
                            if (value.isNull()) return 0;
                            local_refs.push_back(value);
                            return local_refs.size();
                        },
                        [&](uint64_t receiver_id, const std::string& key, uint64_t ref) {
                            auto* receiver = asJavaObject(receiver_id ? local_refs.at(receiver_id - 1) : args.front());
                            if (!receiver) throw std::runtime_error("missing JNI field receiver");
                            receiver->setField(key, ref ? local_refs.at(ref - 1) : Value());
                        },
                        [&](uint64_t receiver_id, const std::string& key) {
                            auto* receiver = asJavaObject(receiver_id ? local_refs.at(receiver_id - 1) : args.front());
                            if (!receiver) throw std::runtime_error("missing JNI boolean field receiver");
                            return receiver->getField(key).asBool();
                        },
                        [&](uint64_t receiver_id, const std::string& key) -> uint64_t {
                            auto* receiver = asJavaObject(receiver_id ? local_refs.at(receiver_id - 1) : args.front());
                            if (!receiver) throw std::runtime_error("missing JNI field receiver");
                            const auto value = receiver->getField(key);
                            if (value.isNull() || value.type == ValueType::VOID) return 0;
                            local_refs.push_back(value);
                            return local_refs.size();
                        },
                        [&](const std::string& owner, const std::string& name) {
                            return staticField(owner, name, defining_loader).asBool();
                        },
                        [&](const std::string& owner, const std::string& name) {
                            return staticField(owner, name, defining_loader).asInt();
                        },
                        [&](const std::string& owner, const std::string& name) -> uint64_t {
                            const auto value = staticField(owner, name, defining_loader);
                            if (value.isNull() || value.type == ValueType::VOID) return 0;
                            local_refs.push_back(value);
                            return local_refs.size();
                        },
                        [&](const std::string& owner, const std::string& name, uint64_t ref) {
                            staticField(owner, name, defining_loader) = ref ? local_refs.at(ref - 1) : Value();
                        },
                        [&](uint64_t receiver_id, const std::string& key, bool enabled) {
                            auto* receiver = asJavaObject(receiver_id ? local_refs.at(receiver_id - 1) : args.front());
                            if (!receiver) throw std::runtime_error("missing JNI field receiver");
                            receiver->setField(key, Value::makeBool(enabled));
                        },
                        [&](uint64_t id, const std::string& owner, const std::string& name, const std::string& descriptor, const Arm64Arguments& values) -> uint64_t {
                            const auto receiver = id ? local_refs.at(id - 1) : args.front();
                            const auto runtime_type = classNameOf(receiver);
                            std::vector<Value> parameters{receiver};
                            appendArguments(parameters, values);
                            if (name == "get" && descriptor == "(I)Ljava/lang/Object;" && parameters.size() == 2) {
                                if (const auto* list = dynamic_cast<JavaList*>(asJavaObject(receiver))) {
                                    const bool entry_arg = std::any_of(args.begin() + receiver_count, args.end(),
                                        [&](const Value& value) { return asJavaObject(value) == list; });
                                    TVBOX_LOGD(kLogTag, "JNI List.get index=%d size=%zu entry_argument=%d",
                                               parameters[1].asInt(), list->items.size(), entry_arg ? 1 : 0);
                                }
                            }
                            const auto result = callMethod(runtime_type, name, descriptor, parameters);
                            if (execution().exception_pending && !hasError()) return 0;
                            if (callFailed() || result.type == ValueType::VOID)
                                throw std::runtime_error("JNI object call failed: " + owner + "->" + name + descriptor);
                            TVBOX_LOGD(kLogTag, "JNI %s->%s%s returned %s", runtime_type.c_str(), name.c_str(), descriptor.c_str(), classNameOf(result).c_str());
                            if (result.isNull()) return 0;
                            local_refs.push_back(result);
                            return local_refs.size();
                        },
                        [&](const std::string& value) -> uint64_t {
                            local_refs.push_back(Value::makeString(value));
                            return local_refs.size();
                        },
                        [&](uint64_t id, const std::string& owner, const std::string& name, const std::string& descriptor, const Arm64Arguments& values) -> int32_t {
                            const Value receiver = id ? local_refs.at(id - 1) : args.front();
                            const auto runtime_type = classNameOf(receiver);
                            if (runtime_type != owner && !dynamicInstanceOf(receiver, owner, defining_loader))
                                throw std::runtime_error("unexpected JNI scalar receiver: " + runtime_type + " for " + owner + "->" + name + descriptor);
                            std::vector<Value> parameters{receiver};
                            appendArguments(parameters, values);
                            const auto result = callMethod(runtime_type, name, descriptor, parameters);
                            if (callFailed() || result.type == ValueType::VOID)
                                throw std::runtime_error("JNI scalar call failed: " + owner + "->" + name);
                            const int32_t scalar = descriptor.back() == 'Z' ? int32_t(result.asBool()) : result.asInt();
                            TVBOX_LOGD(kLogTag, "JNI %s->%s%s returned %d", owner.c_str(), name.c_str(), descriptor.c_str(), scalar);
                            return scalar;
                        },
                        [&](uint64_t id, const std::string& owner, const std::string& name, const std::string& descriptor, const Arm64Arguments& values) {
                            const auto receiver = id ? local_refs.at(id - 1) : args.front();
                            const auto runtime_type = classNameOf(receiver);
                            if (runtime_type != owner && !dynamicInstanceOf(receiver, owner, defining_loader))
                                throw std::runtime_error("unexpected JNI void receiver: " + runtime_type);
                            MethodInfo member;
                            member.class_name = owner;
                            member.name = name;
                            member.descriptor = descriptor;
                            std::vector<Value> parameters{receiver};
                            appendArguments(parameters, values);
                            bool handled = false;
                            if (runtime_type == "Ljava/lang/Thread;" && runtime_type == owner)
                                dispatchThread(member, parameters, handled);
                            if (!handled) callMethod(runtime_type, name, member.descriptor, parameters);
                            if (callFailed()) throw std::runtime_error("JNI void call failed: " + owner + "->" + name);
                        },
                        [&](int32_t length, const std::string& component, const Arm64Arguments& initial) -> uint64_t {
                            std::vector<Value> values;
                            appendArguments(values, initial);
                            const auto value = newReflectiveArray(component, {length}, defining_loader);
                            if (execution().exception_pending) return 0;
                            auto* array = static_cast<JavaArray*>(asJavaObject(value));
                            std::fill(array->elements.begin(), array->elements.end(), values.front());
                            local_refs.push_back(value);
                            return local_refs.size();
                        },
                        [&](uint64_t id, int32_t index, const Arm64Arguments& element) {
                            auto* array = dynamic_cast<JavaArray*>(asJavaObject(local_refs.at(id - 1)));
                            if (!array || array->class_name.size() < 2 || (array->class_name[1] != 'L' && array->class_name[1] != '['))
                                throw std::runtime_error("JNI SetObjectArrayElement requires a reference array");
                            if (index < 0 || static_cast<size_t>(index) >= array->length()) {
                                throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", std::to_string(index));
                                return;
                            }
                            std::vector<Value> values;
                            appendArguments(values, element);
                            const auto component = array->class_name.substr(1);
                            if (!values.front().isNull() && !dynamicInstanceOf(values.front(), component, array->defining_loader)) {
                                throwException("Ljava/lang/ArrayStoreException;", component);
                                return;
                            }
                            array->set(index, values.front());
                        },
                        [&](uint64_t id, int32_t index) -> uint64_t {
                            auto* array = dynamic_cast<JavaArray*>(asJavaObject(local_refs.at(id - 1)));
                            if (!array || array->class_name.size() < 2 || array->class_name[0] != '[' ||
                                (array->class_name[1] != 'L' && array->class_name[1] != '['))
                                throw std::runtime_error("JNI GetObjectArrayElement requires a reference array");
                            if (index < 0 || static_cast<size_t>(index) >= array->length()) {
                                throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", std::to_string(index));
                                throw std::runtime_error("JNI array index out of bounds");
                            }
                            auto element = array->get(static_cast<size_t>(index));
                            if (element.isNull() || element.type == ValueType::VOID) return 0;
                            local_refs.push_back(element);
                            return local_refs.size();
                        },
                        [&](uint64_t id) -> uint32_t {
                            auto* array = dynamic_cast<JavaArray*>(asJavaObject(local_refs.at(id - 1)));
                            if (!array) throw std::runtime_error("JNI GetArrayLength requires an array");
                            return static_cast<uint32_t>(array->length());
                        },
                        [&](uint64_t id, int32_t offset, int32_t length) -> std::vector<int8_t> {
                            const auto* array = dynamic_cast<JavaArray*>(asJavaObject(local_refs.at(id - 1)));
                            if (!array || array->element_type != ValueType::BYTE)
                                throw std::runtime_error("JNI GetByteArrayRegion requires byte[]");
                            if (offset < 0 || length < 0 || static_cast<size_t>(offset) > array->bytes.size() ||
                                static_cast<size_t>(length) > array->bytes.size() - static_cast<size_t>(offset)) {
                                throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "GetByteArrayRegion");
                                return {};
                            }
                            const auto begin = array->bytes.begin() + offset;
                            return {begin, begin + length};
                        },
                        [&](uint64_t id, const std::string& type) {
                            return dynamicInstanceOf(id ? local_refs.at(id - 1) : args.front(), type, defining_loader);
                        },
                        [&](const std::string& type) -> uint64_t {
                            const auto* cls = bundle.findClass(type);
                            if (!cls) {
                                Value builtin;
                                if (type == "Ljava/lang/Thread;") builtin = Value::makeObject(newObject(type));
                                else createBuiltinObject(*this, type, builtin);
                                if (!asJavaObject(builtin))
                                    throw std::runtime_error("missing JNI host class: " + type);
                                local_refs.push_back(builtin);
                                return local_refs.size();
                            }
                            if (cls->isInterface() || cls->isAbstract())
                                throw std::runtime_error("JNI class cannot be allocated: " + type);
                            ensureClassInitialized(type, defining_loader);
                            if (callFailed()) throw std::runtime_error("JNI class initialization failed: " + type);
                            auto* object = newObjectForLoader(type, defining_loader);
                            if (!object) throw std::runtime_error("JNI allocation failed: " + type);
                            local_refs.push_back(Value::makeObject(object));
                            return local_refs.size();
                        },
                        [&](uint64_t ref, const std::string& type, const std::string& signature, const Arm64Arguments& values) {
                            const auto instance = local_refs.at(ref - 1);
                            if (classNameOf(instance) != type) throw std::runtime_error("JNI constructor type mismatch: " + type);
                            auto ctor = bundle.declaredMethod(type, "<init>", signature);
                            std::vector<Value> parameters{instance};
                            appendArguments(parameters, values);
                            if (ctor) {
                                invoke(ctor, parameters, defining_loader);
                            } else if (type == "Ljava/lang/Thread;") {
                                MethodInfo constructor;
                                constructor.class_name = type;
                                constructor.name = "<init>";
                                constructor.descriptor = signature;
                                bool handled = false;
                                dispatchThread(constructor, parameters, handled);
                                if (!handled) throw std::runtime_error("missing JNI Thread constructor: " + signature);
                            } else if (!bundle.findClass(type)) {
                                const auto* handler = BuiltinRegistry::instance().find(type, "<init>", signature);
                                if (!handler) throw std::runtime_error("missing JNI host constructor: " + type);
                                (*handler)(*this, parameters, type, "<init>");
                            } else {
                                throw std::runtime_error("missing JNI target constructor: " + type);
                            }
                            if (callFailed()) throw std::runtime_error("JNI object construction failed: " + type);
                        },
                        [&](const std::string& type, const std::string& message) {
                            throwException(type, message);
                        },
                        [&]() { return execution().exception_pending; },
                        [&]() -> uint64_t {
                            if (!execution().exception_pending) return 0;
                            local_refs.push_back(execution().pending_exception);
                            return local_refs.size();
                        },
                        [&]() {
                            execution().exception_pending = false;
                            execution().pending_exception = Value();
                        },
                        [&](const Arm64Arguments& values, bool enter) {
                            std::vector<Value> references;
                            appendArguments(references, values);
                            auto* object = asJavaObject(references.at(0));
                            if (!object && !references[0].isNull() && references[0].type != ValueType::VOID)
                                throw std::runtime_error("unsupported JNI monitor reference type");
                            auto& held = guest_monitors.held;
                            if (enter) {
                                if (!enterMonitor(object)) return false;
                                held.push_back(object);
                                return true;
                            }
                            const auto it = std::find(held.rbegin(), held.rend(), object);
                            if (it == held.rend()) {
                                throwException(object ? "Ljava/lang/IllegalMonitorStateException;" : "Ljava/lang/NullPointerException;",
                                               "JNI MonitorExit without matching MonitorEnter");
                                return false;
                            }
                            if (!exitMonitor(object)) return false;
                            held.erase(std::next(it).base());
                            return true;
                        },
                        [&](uint64_t id, const std::string& owner, const std::string& name,
                            const std::string& descriptor, const Arm64Arguments& values) -> uint64_t {
                            const auto receiver = id ? local_refs.at(id - 1) : args.front();
                            if (!bundle.isAssignable(classNameOf(receiver), owner))
                                throw std::runtime_error("invalid JNI nonvirtual receiver for " + owner);
                            std::vector<Value> parameters{receiver};
                            appendArguments(parameters, values);
                            // Resolve from the supplied class, never from the runtime subclass.
                            const auto target = bundle.findMethod(owner, name, descriptor);
                            Value result;
                            if (target && !target.method->is_static) result = invoke(target, parameters, defining_loader);
                            else if (const auto* handler = BuiltinRegistry::instance().find(owner, name, descriptor))
                                result = (*handler)(*this, parameters, owner, name);
                            else throw std::runtime_error("missing JNI nonvirtual method: " + owner + "->" + name + descriptor);
                            if (hasError()) throw std::runtime_error("JNI nonvirtual call failed: " + owner + "->" + name + descriptor);
                            if (execution().exception_pending || result.isNull() || result.type == ValueType::VOID) return 0;
                            local_refs.push_back(result);
                            return local_refs.size();
                        },
                        [&](const std::string& descriptor) -> uint64_t {
                            local_refs.push_back(classObject(descriptor, defining_loader));
                            return local_refs.size();
                        }
                    }, (object_result_type || boolean_result_type) ? &object_result : nullptr)) {
                        if (execution().exception_pending) return propagateNativeException();
                        TVBOX_LOGD(kLogTag, "ARM64 JNI returned for %s->%s%s%s", method.class_name.c_str(), method.name.c_str(),
                                   method.descriptor.c_str(), boolean_result_type ? (object_result ? " boolean=true" : " boolean=false") : "");
                        if (boolean_result_type) return Value::makeBool(object_result != 0);
                        if (!object_result) return Value();
                        const auto& result = local_refs.at(object_result - 1);
                        if (method.name == "detailContentVodPlayUrl" && result.type == ValueType::STRING) {
                            const auto& value = result.stringValue();
                            TVBOX_LOGD(kLogTag, "JNI detail result type=String length=%zu plus=%zu",
                                       value.size(), static_cast<size_t>(std::count(value.begin(), value.end(), '+')));
                        }
                        if (method.is_static && method.descriptor == "(Ljava/lang/String;II)Ljava/lang/String;" &&
                            !args.empty() && args.front().type == ValueType::STRING && result.type == ValueType::STRING) {
                            PlaybackRoute::observe(args.front().stringValue(), result.stringValue());
                        }
                        return result;
                    }
                }
            } catch (const std::exception& error) {
                if (callFailed()) return propagateNativeException();
                if (stack().depth() == 0) {
                    setError("未捕获 Java 异常：Ljava/lang/UnsatisfiedLinkError;: " + method.class_name + "->" + method.name + method.descriptor + ": " + error.what());
                } else {
                    throwException("Ljava/lang/UnsatisfiedLinkError;", method.class_name + "->" + method.name + method.descriptor + ": " + error.what());
                }
                return Value();
            }
        }
        if (!handled && method.is_native) {
            // 加固壳把标准密码学算法放进私有 ARM64 库；缺少该库时按算法语义兜底，
            // 而不是直接抛 UnsatisfiedLinkError。
            Value crypto = dispatchStandardCryptoNative(method, args);
            if (crypto.type != ValueType::VOID) {
                TVBOX_LOGD(kLogTag, "标准密码学 native 兜底：%s->%s%s", method.class_name.c_str(),
                           method.name.c_str(), method.descriptor.c_str());
                return crypto;
            }
        }
        if (!handled && method.is_native) {
            constexpr auto exception_type = "Ljava/lang/UnsatisfiedLinkError;";
            const auto signature = method.class_name + "->" + method.name + method.descriptor;
            if (stack().depth() == 0) {
                setError(std::string("未捕获 Java 异常：") + exception_type + ": " + signature);
            } else {
                throwException(exception_type, signature);
            }
        }
        // An external method_id carries no access flags. Use the invoke opcode, not
        // method.is_static, after giving host implementations a chance to bind it.
        if (unresolved_static && !handled && !method.is_native && !execution().exception_pending &&
            method.class_name != kCatVodSpiderClass && !registry.isBuiltinClass(method.class_name) &&
            !bundleForDefinition(defining_loader, method.class_name).findClass(method.class_name) &&
            guardsOptionalDependency(stack().current())) {
            throwException("Ljava/lang/NoClassDefFoundError;", method.class_name);
        }
        return handled ? result : Value();
    }

    // Only DEX method bodies reach this path. Host-provided bindings above have
    // their own lifecycle and do not execute platform library initializers.
    if (method.is_static) {
        const StaticInitKey init_key{&method, defining_loader};
        if (defining_loader == nullptr || initialized_static_methods_.find(init_key) == initialized_static_methods_.end()) {
            ensureClassInitialized(method.class_name, defining_loader);
            if (callFailed()) return Value();
            // Recursive calls from <clinit> are legal, but the class can still fail.
            if (defining_loader && !execution().initialization_depth) initialized_static_methods_.insert(init_key);
        }
    }

    CallFrame* frame = execution().stack.push(method, code, dex);
    if (frame == nullptr) {
        setError("调用栈溢出（上限 " + std::to_string(execution().stack.maxDepth()) + "）：" +
                 method.class_name + "->" + method.name);
        return Value();
    }
    frame->defining_loader = defining_loader;
    frame->managed_entry = managed;
    if (code.insns != nullptr && code.insns_size <= 16384) {
        auto& decoded = decoded_methods_[code.insns];
        if (!decoded) decoded = std::make_unique<CallFrame::CachedInstruction[]>(code.insns_size);
        frame->method_decoded = decoded.get();
    }

    // 参数摆放在寄存器区末尾：起点 = registers_size - ins_size
    const size_t start = (code.registers_size >= code.ins_size)
                             ? static_cast<size_t>(code.registers_size - code.ins_size)
                             : 0;

    size_t slot = start;
    size_t param_index = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        if (slot >= frame->registers.size()) break;
        frame->registers[slot] = args[i];

        bool wide = false;
        if (method.is_static || i > 0) {
            if (param_index < method.parameter_types.size()) {
                wide = isWideType(method.parameter_types[param_index]);
            }
            ++param_index;
        }
        slot += wide ? 2 : 1;
    }

    Value monitor;
    if (method.isSynchronized()) {
        monitor = method.is_static ? classObject(method.class_name, defining_loader)
                                   : args.empty() ? Value() : args.front();
        if (!enterMonitor(monitor)) {
            stack().pop();
            return execution().pending_exception;
        }
    }
    struct FrameMonitor {
        BytecodeInterpreter& interpreter;
        const Value& object;
        ~FrameMonitor() { if (object.referenceIdentity()) interpreter.exitMonitor(object); }
    } frame_monitor{*this, monitor};
    Value result = execute(*frame);

    // 未捕获的异常继续向上传播
    if (execution().exception_pending) {
        execution().stack.pop();
        return execution().pending_exception;
    }

    execution().stack.pop();
    return result;
}

void BytecodeInterpreter::initGuardHost() {
    if (!dex_bundle_.guardConfig()) return;
    constexpr char init_origin[] = "Lcom/github/catvod/spider/InitOrigin;";
    const auto setter = dex_bundle_.declaredMethod(init_origin, "setClass", "(Ljava/lang/Class;)V");
    const auto decoder = dex_bundle_.declaredMethod(kDexNative, "decrypt", "(Ljava/lang/String;)Ljava/lang/String;");
    if (!setter || !setter.method->is_static || !setter.method->isPublic() ||
        !decoder || !decoder.method->is_static || !decoder.method->is_native ||
        dex_bundle_.fieldOwner(init_origin, "i", "Ljava/lang/Class;", true) != init_origin) return;
    auto* loader = loaderForClassName(init_origin, asJavaObject(systemClassLoader()));
    if (!loader || callFailed()) return;
    if (asJavaObject(staticField(init_origin, "i", loader)) == nullptr) {
        const auto host_class = classObjectFromLoader(kDexNative, loader);
        if (!callFailed() && !host_class.isNull()) invoke(setter, {host_class}, loader);
    }
    if (callFailed()) return;

    // A guard adapter can select the desktop helper through an external boolean.
    // Match it within the method that calls the supported decoder.
    std::set<std::pair<std::string, std::string>> switches;
    // Method references are DEX-local, including calls to classes defined in a sibling DEX.
    std::unordered_map<const DexFile*, std::vector<bool>> decoder_refs;
    for (const auto& name : dex_bundle_.classNames()) {
        const auto* dex = dex_bundle_.findDex(name);
        if (!dex) continue;
        auto [entry, inserted] = decoder_refs.try_emplace(dex);
        auto& refs = entry->second;
        if (inserted) {
            for (uint32_t i = 0; i < dex->methodCount(); ++i) {
                const auto* id = dex->getMethodId(i);
                if (dex->getType(id->class_idx) != kHideUtils || dex->getString(id->name_idx) != "decrypt") continue;
                const auto* method = dex->getMethod(i);
                if (!method || method->descriptor != "(Ljava/lang/String;)Ljava/lang/String;") continue;
                if (refs.empty()) refs.resize(dex->methodCount());
                refs[i] = true;
            }
        }
        if (refs.empty()) continue;
        const auto* cls = dex->findClass(name);
        if (!cls) continue;
        for (const auto index : cls->direct_methods) {
            MethodCode code;
            if (!dex->getMethodCode(index, code)) continue;
            // Both static invoke formats store the method id in the next code unit.
            // This filter can match operand data; the decoder below verifies instruction boundaries.
            bool candidate = false;
            for (uint32_t pc = 1; pc < code.insns_size; ++pc) {
                const auto opcode = code.insns[pc - 1] & 0xff;
                if (opcode != OP_INVOKE_STATIC && opcode != OP_INVOKE_STATIC_RANGE) continue;
                const auto id = code.insns[pc];
                if (id < refs.size() && refs[id]) { candidate = true; break; }
            }
            if (!candidate) continue;
            bool uses_decoder = false;
            std::vector<uint32_t> fields;
            for (uint32_t pc = 0; pc < code.insns_size;) {
                DecodedInstruction insn;
                if (!InstructionDecoder::decode(code.insns, code.insns_size, pc, insn)) break;
                if (insn.opcode == OP_INVOKE_STATIC || insn.opcode == OP_INVOKE_STATIC_RANGE) {
                    uses_decoder |= insn.index < refs.size() && refs[insn.index];
                } else if (insn.opcode == OP_SGET_BOOLEAN) {
                    fields.push_back(insn.index);
                }
                pc += insn.width;
            }
            if (!uses_decoder) continue;
            for (const auto field_index : fields) {
                const auto owner = dex->getFieldClassName(field_index);
                const auto field_name = dex->getFieldName(field_index);
                const auto* field_class = owner == name ? nullptr : dex_bundle_.findClass(owner);
                if (!field_class) continue;
                const auto& members = field_class->static_fields;
                if (std::any_of(members.begin(), members.end(), [&](const FieldInfo& field) {
                    return field.name == field_name && field.type == "Z" &&
                           (field.access_flags & (ACC_PUBLIC | ACC_FINAL)) == ACC_PUBLIC;
                })) switches.emplace(owner, field_name);
            }
        }
    }
    for (const auto& field : switches) {
        auto* field_loader = loaderForClassName(field.first, loader);
        if (!field_loader || callFailed()) return;
        ensureClassInitialized(field.first, field_loader);
        if (callFailed()) return;
        staticField(field.first, field.second, field_loader) = Value::makeBool(true);
        TVBOX_LOGD(kLogTag, "Guard enabled host helper through %s->%s", field.first.c_str(), field.second.c_str());
    }
}

Value BytecodeInterpreter::getDexNativeSpider(const std::vector<Value>& args) {
    const auto null = Value::makeObject(nullptr);
    if (args.size() != 2 || classNameOf(args[1]) != "Ljava/lang/String;") return null;
    const std::string name = javaStringOf(args[1]);
    if (name.empty() || hasError() || execution().exception_pending) return null;
    auto* initiating_loader = currentClassLoader();
    const std::string cache_key = std::to_string(reinterpret_cast<uintptr_t>(initiating_loader)) + ':' + name;
    if (const auto cached = dex_native_spiders_.find(cache_key); cached != dex_native_spiders_.end()) {
        return cached->second;
    }

    std::string requested = name;
    std::replace(requested.begin(), requested.end(), '.', '/');
    const auto separator = requested.rfind('/');
    const size_t simple_start = separator == std::string::npos ? 0 : separator + 1;
    std::vector<std::string> candidates;
    for (const std::string suffix : {"Guard", "Amns", "DexNative"}) {
        if (requested.size() - simple_start <= suffix.size() || !str::endsWith(requested, suffix)) continue;
        std::string stripped = requested.substr(0, requested.size() - suffix.size());
        candidates.push_back(stripped);
        stripped[simple_start] = str::toLower(stripped.substr(simple_start, 1))[0];
        if (stripped != candidates.front()) candidates.push_back(stripped);
        break;
    }
    candidates.push_back(requested);
    std::string constructor_error;

    // The loaded DEX bundle represents the desktop shim's class-loader scope.
    for (const auto& candidate : candidates) {
        const std::string descriptor = "L" + candidate + ";";
        const auto* cls = dex_bundle_.findClass(descriptor);
        if (!cls || cls->isInterface() || cls->isAbstract()) continue;
        auto* defining_loader = loaderForClassName(descriptor, initiating_loader);
        if (execution().exception_pending) return null;
        if (defining_loader == nullptr) defining_loader = initiating_loader;
        if (stack().isConstructing(descriptor, defining_loader)) continue;
        const auto ctor = dex_bundle_.declaredMethod(descriptor, "<init>", "()V");
        if (!ctor) continue;
        const bool accessible = reflectionAccess(kDexNative, descriptor, ctor.method->access_flags, {});
        if (execution().exception_pending) return null;
        if (!accessible) continue;
        const auto construction_key = classStateKey(descriptor, defining_loader);
        if (!dex_native_constructing_.insert(construction_key).second) continue;
        struct Construction {
            std::unordered_set<std::string>& active;
            const std::string& key;
            ~Construction() { active.erase(key); }
        } construction{dex_native_constructing_, construction_key};

        ensureClassInitialized(descriptor, defining_loader);
        if (hasError() || execution().exception_pending) return null;
        auto* object = newObjectForLoader(descriptor, defining_loader);
        if (!object) {
            throwException("Ljava/lang/OutOfMemoryError;", "DexNative.getSpider");
            return null;
        }
        const auto spider = Value::makeObject(object);
        invoke(ctor, {spider}, defining_loader);
        if (hasError()) return null;
        if (execution().exception_pending) {
            constructor_error = descriptor + " threw " + classNameOf(execution().pending_exception);
            TVBOX_LOGD(kLogTag, "DexNative.getSpider: %s constructor threw %s", descriptor.c_str(),
                       classNameOf(execution().pending_exception).c_str());
            execution().pending_exception = Value();
            execution().exception_pending = false;
            continue;
        }

        bindSpiderSiteKey(*object);
        dex_native_spiders_.emplace(cache_key, spider);
        TVBOX_LOGD(kLogTag, "DexNative.getSpider: %s -> %s (%s)", name.c_str(),
                   descriptor.c_str(), dex_bundle_.entryName(*ctor.dex).c_str());
        return spider;
    }

    const auto descriptor = "L" + requested + ";";
    TVBOX_LOGD(kLogTag, "DexNative.getSpider: no constructible Spider in loaded DEX for %s", descriptor.c_str());
    // Preserve an optional lookup's null result. A wrapper resolving itself
    // during construction needs a useful host error instead of a later NPE.
    auto* requested_loader = loaderForClassName(descriptor, initiating_loader);
    const auto construction_key = classStateKey(descriptor,
        requested_loader != nullptr ? requested_loader : initiating_loader);
    if (!execution().exception_pending && stack().isConstructing(descriptor, requested_loader) &&
        !dex_native_constructing_.count(construction_key)) {
        if (constructor_error.empty()) {
            setError("DexNative.getSpider: no constructible Spider in loaded DEX for " + descriptor +
                     " (the unpacked Spider DEX is required)");
        } else {
            setError("DexNative.getSpider: Spider constructor failed: " + constructor_error);
        }
    }
    return null;
}

Value BytecodeInterpreter::dispatchStandardCryptoNative(const MethodInfo& method,
                                                        const std::vector<Value>& args) {
    if (!method.is_static || args.empty()) return Value();
    const auto bytesOf = [&](const Value& value, std::string& out) -> bool {
        const auto* array = dynamic_cast<const JavaArray*>(asJavaObject(value));
        if (!array || array->element_type != ValueType::BYTE) return false;
        out.assign(array->bytes.begin(), array->bytes.end());
        return true;
    };
    const auto makeBytes = [&](const std::string& raw) -> Value {
        auto* array = newArray(ValueType::BYTE, raw.size());
        if (!array) {
            throwException("Ljava/lang/OutOfMemoryError;", "crypto native result");
            return Value();
        }
        array->class_name = "[B";
        array->bytes.assign(raw.begin(), raw.end());
        return Value::makeArray(array);
    };

    if (args.size() == 1 && method.descriptor == "([B)[B") {
        std::string data;
        if (!bytesOf(args[0], data)) return Value();
        if (method.name == "md5") return makeBytes(crypto::md5Raw(data));
        if (method.name == "sha1") return makeBytes(crypto::sha1Raw(data));
        if (method.name == "sha256") return makeBytes(crypto::sha256Raw(data));
        return Value();
    }
    if (args.size() == 2 && method.descriptor == "([B[B)[B") {
        std::string data, key;
        if (!bytesOf(args[0], data) || !bytesOf(args[1], key)) return Value();
        if (method.name == "hmacSha1") return makeBytes(crypto::hmacSha1Raw(data, key));
        if (method.name == "hmacSha256") return makeBytes(crypto::hmacSha256Raw(data, key));
        if (method.name == "aesEcbEncrypt") return makeBytes(crypto::aesEcbEncrypt(data, key));
        if (method.name == "aesEcbDecrypt") return makeBytes(crypto::aesEcbDecrypt(data, key));
        return Value();
    }
    if (args.size() == 3 && method.descriptor == "([B[B[B)[B") {
        std::string data, key, iv;
        if (!bytesOf(args[0], data) || !bytesOf(args[1], key) || !bytesOf(args[2], iv))
            return Value();
        if (method.name == "aesCbcEncrypt") return makeBytes(crypto::aesCbcEncrypt(data, key, iv));
        if (method.name == "aesCbcDecrypt") return makeBytes(crypto::aesCbcDecrypt(data, key, iv));
        return Value();
    }
    return Value();
}

bool BytecodeInterpreter::jsonTargetDescriptor(const Value& type, std::string& descriptor) {
    auto* object = asJavaObject(type);
    if (object == nullptr) return false;
    const auto name = object->getField("name");
    if (name.type == ValueType::STRING && !name.stringValue().empty()) {
        descriptor = name.stringValue();
        return true;
    }
    // 自定义 ParameterizedType/TypeToken 包装：没有 name 字段时读取它持有的
    // java.lang.Class 成员（其 name 字段就是目标类型描述符）。
    std::string current = object->class_name;
    std::unordered_set<std::string> visited;
    while (!current.empty() && visited.insert(current).second) {
        const DexFile* dex = dex_bundle_.findDex(current);
        const ClassInfo* info = dex == nullptr ? nullptr : dex->findClass(current);
        if (dex != nullptr && info != nullptr) {
            for (const auto& field : info->instance_fields) {
                if (field.type != "Ljava/lang/Class;") continue;
                const auto value = object->getField(instanceFieldKey(*dex, field.field_idx));
                if (value.type != ValueType::OBJECT) continue;
                const auto* klass = dynamic_cast<JavaObject*>(static_cast<JavaObject*>(value.asObject()));
                if (klass == nullptr) continue;
                const auto klass_name = klass->getField("name");
                if (klass_name.type != ValueType::STRING || klass_name.stringValue().empty()) continue;
                descriptor = klass_name.stringValue();
                return true;
            }
            current = info->super_name;
        } else {
            const auto parents = dex_bundle_.superTypes(current);
            current = parents.empty() ? std::string() : parents.front();
        }
    }
    return false;
}

Value BytecodeInterpreter::dispatchBuiltin(const MethodInfo& method,
                                           const std::vector<Value>& args, bool& handled,
                                           const NativeHandler** used_handler) {
    if (method.class_name == "Ljava/lang/Boolean;" && method.name == "valueOf" && args.size() == 1) {
        if (method.descriptor == "(Z)Ljava/lang/Boolean;") {
            handled = true;
            return boxedBoolean(args[0].asBool());
        }
        if (method.descriptor == "(Ljava/lang/String;)Ljava/lang/Boolean;") {
            handled = true;
            return boxedBoolean(str::toLower(args[0].asString()) == "true");
        }
    }
    if (method.name == "valueOf" && args.size() == 1) {
        const char* primitive = nullptr;
        if (method.class_name == "Ljava/lang/Double;" && method.descriptor == "(D)Ljava/lang/Double;") primitive = "D";
        if (method.class_name == "Ljava/lang/Float;" && method.descriptor == "(F)Ljava/lang/Float;") primitive = "F";
        if (method.class_name == "Ljava/lang/Short;" && method.descriptor == "(S)Ljava/lang/Short;") primitive = "S";
        if (primitive) {
            handled = true;
            Value boxed;
            adaptDynamicValue(args[0], primitive, method.class_name, boxed);
            return boxed;
        }
    }
    if (method.name == "clone" && method.descriptor == "()Ljava/lang/Object;" && args.size() == 1 &&
        (method.class_name == "Ljava/lang/Object;" || str::startsWith(method.class_name, "["))) {
        handled = true;
        auto* original = asJavaObject(args.front());
        if (!original) {
            throwException("Ljava/lang/NullPointerException;", "Clone receiver is null");
            return Value();
        }
        // 数组按 Java 规范总是实现 Cloneable，不能走接口检查（数组类名不会出现在
        // Cloneable 的继承链里，dynamicInstanceOf 会误判为 false，导致 clone() 返回 null）。
        if (const auto* source = dynamic_cast<const JavaArray*>(original)) {
            auto* clone = newArray(source->element_type, source->length());
            if (clone) {
                clone->class_name = source->class_name;
                clone->defining_loader = source->defining_loader;
                clone->elements = source->elements;
                clone->bytes = source->bytes;
                return Value::makeArray(clone);
            }
            return Value::makeObject(nullptr);
        }
        if (!dynamicInstanceOf(args.front(), "Ljava/lang/Cloneable;")) {
            throwException("Ljava/lang/CloneNotSupportedException;", "Object does not implement Cloneable");
            return Value();
        }
        if (auto* clone = newObject(original->class_name)) {
            clone->defining_loader = original->defining_loader;
            clone->fields = original->fields;
            return Value::makeObject(clone);
        }
        throwException("Ljava/lang/OutOfMemoryError;", "Clone allocation failed");
        return Value();
    }
    if (dex_bundle_.guardConfig() && method.name == "decrypt" &&
        method.descriptor == "(Ljava/lang/String;)Ljava/lang/String;" && args.size() == 1 &&
        (method.class_name == kDexNative || method.class_name == kHideUtils)) {
        handled = true;
        if (args.front().isNull() || (args.front().type == ValueType::INT && args.front().asInt() == 0)) {
            return Value::makeObject(nullptr);
        }
        const auto decoded = dex_bundle_.guardConfig()->decrypt(javaStringOf(args.front()));
        TVBOX_LOGD(kLogTag, "Guard decrypt %s", decoded ? "completed" : "rejected input");
        return Value::makeString(decoded.value_or(""));
    }
    const Value threaded = dispatchThread(method, args, handled);
    if (handled) return threaded;
    const Value annotation = invokeAnnotation(method, args, handled);
    if (handled) return annotation;
    const Value reflected = invokeReflection(method, args, handled);
    if (handled) return reflected;
    const Value dynamic = invokeDynamicBuiltin(method, args, handled);
    if (handled) return dynamic;

    // GsonBuilder 的每个配置方法都是 fluent API，返回 this。宿主没有逐个实现配置项，
    // 但链式调用必须继续，否则 new GsonBuilder().setXxx(...).create() 会在 null 上崩溃。
    // 保留真实 Gson 的返回值语义，避免按站点硬编码具体 setter 名称。
    if (!method.is_static && method.class_name == "Lcom/google/gson/GsonBuilder;" &&
        method.return_type == method.class_name && !args.empty() && args.front().isReference()) {
        handled = true;
        return args.front();
    }

    BuiltinRegistry& registry = BuiltinRegistry::instance();
    if (const NativeHandler* handler =
            registry.find(method.class_name, method.name, method.descriptor)) {
        handled = true;
        if (used_handler != nullptr) *used_handler = handler;
        return (*handler)(*this, args, method.class_name, method.name);
    }

    // A DEX method reference may name the exception subtype even for inherited methods.
    // Constructors and static methods are not inherited; preserve explicit overrides above.
    if (!method.is_static && method.name != "<init>" && registry.isBuiltinClass(method.class_name)) {
        constexpr auto base = "Ljava/lang/Throwable;";
        const auto* handler = registry.find(base, method.name, method.descriptor);
        if (handler && dex_bundle_.isAssignable(method.class_name, base)) {
            handled = true;
            return (*handler)(*this, args, base, method.name);
        }
    }
    if (dex_bundle_.isAssignable(method.class_name, "Ljava/lang/ClassLoader;")) {
        if (const NativeHandler* handler =
                registry.find("Ljava/lang/ClassLoader;", method.name, method.descriptor)) {
            handled = true;
            return (*handler)(*this, args, "Ljava/lang/ClassLoader;", method.name);
        }
    }

    if (!registry.isBuiltinClass(method.class_name) || method.class_name == kCatVodDnsClass) {
        return Value();
    }

    // 未实现的内置方法：返回该类型的默认值，避免整条链路直接失败
    handled = true;
    TVBOX_LOGD(kLogTag, "未实现的内置方法：%s->%s%s", method.class_name.c_str(),
               method.name.c_str(), method.descriptor.c_str());
    return defaultValueOf(method.return_type);
}

// ============================================================================
// invoke 指令
// ============================================================================

namespace {

// 按声明参数类型从寄存器中提取实参（宽类型占两个寄存器槽位）
void collectArguments(const CallFrame& frame, const MethodInfo& method,
                      const DecodedInstruction& insn, bool is_static, std::vector<Value>& args) {
    args.clear();
    const bool is_range = (insn.format == kFmt3rc || insn.format == kFmt4rcc);
    const size_t slot_count = insn.arg_count;
    args.reserve(std::min(slot_count, method.parameter_types.size() + (is_static ? 0 : 1)));

    auto valueAt = [&](size_t slot) -> Value {
        if (slot >= slot_count) return Value();
        if (is_range) return frame.reg(static_cast<uint32_t>(insn.first_reg + slot));
        if (slot >= 5) return Value();
        return frame.reg(insn.arg_regs[slot]);
    };

    size_t slot = 0;
    if (!is_static) {
        args.push_back(valueAt(slot));
        slot += 1;
    }

    for (size_t i = 0; i < method.parameter_types.size(); ++i) {
        if (slot >= slot_count) break;
        args.push_back(typedRegister(method.parameter_types[i], valueAt(slot)));
        slot += isWideType(method.parameter_types[i]) ? 2 : 1;
    }
}

// A call at stack depth d keeps its argument vector until it returns, and everything it runs
// meanwhile executes at a deeper depth, so per-depth slots never overlap.
std::vector<Value>& argumentSlot(std::deque<std::vector<Value>>& pool, size_t depth) {
    if (pool.size() <= depth) pool.resize(depth + 1);
    return pool[depth];
}

} // namespace

Value BytecodeInterpreter::invokeAt(const DecodedInstruction& insn, InvokeKind kind,
                                    CallFrame& frame) {
    const DexFile& dex = *frame.dex;
    const MethodInfo* declared = dex.getMethod(insn.index);
    if (declared == nullptr) {
        setError("方法索引无效：" + std::to_string(insn.index));
        return Value();
    }

    auto& cached_call = invoke_cache_[insn.index % invoke_cache_.size()];
    if (cached_call.fast && cached_call.declared == declared && cached_call.kind == kind &&
        cached_call.arg_count == insn.arg_count) {
        Value fast_result;
        if (tryFastInvoke(cached_call, insn, frame, fast_result)) return fast_result;
    }

    const bool is_static = (kind == InvokeKind::Static);
    // Pool is held per execution state: Java threads keep separate stacks and pools.
    auto& pool = execution().argument_pool;
    const size_t lease_depth = static_cast<size_t>(execution().stack.depth());
    // A slot already in use at this depth (re-entrant host call) gets a private vector.
    std::vector<Value> private_args;
    const bool reuse = lease_depth >= pool.size() || pool[lease_depth].empty();
    std::vector<Value>& args = reuse ? argumentSlot(pool, lease_depth) : private_args;
    struct ClearOnExit {
        std::vector<Value>& args;
        bool active;
        size_t& blockers;
        ClearOnExit(std::vector<Value>& args, bool active, size_t& blockers)
            : args(args), active(active), blockers(blockers) { if (!active) ++blockers; }
        ~ClearOnExit() {
            if (active) args.clear();
            else --blockers;
        }
    } clear_on_exit{args, reuse, execution().gc_blockers};
    collectArguments(frame, *declared, insn, is_static, args);

    static const std::string no_receiver;
    const auto& receiver_class = is_static || args.empty() ? no_receiver : classNameOf(args.front());
    if (!is_static && !args.empty()) {
        if (receiver_class.empty()) {
            if (!args[0].isReference() && args[0].type != ValueType::VOID &&
                (args[0].type != ValueType::INT || args[0].asInt() != 0)) {
                TVBOX_LOGD(kLogTag, "Primitive receiver for %s->%s (%u)", declared->class_name.c_str(),
                           declared->name.c_str(), static_cast<unsigned>(args[0].type));
            }
            throwException("Ljava/lang/NullPointerException;",
                          "invoke on null receiver: " + declared->name);
            return Value();
        }
    }

    Value native_html_result;
    if (!is_static && tryNativeHtmlMethod(*declared, args, native_html_result)) {
        return native_html_result;
    }

    BuiltinRegistry& registry = BuiltinRegistry::instance();

    const bool virtual_call = kind == InvokeKind::Virtual || kind == InvokeKind::Interface;
    if (virtual_call) {
        bool handled = false;
        Value result = invokeLambda(*declared, args, handled);
        if (handled) return result;
    }

    auto callTarget = [&](ResolvedMethod target) -> Value {
        auto* receiver = is_static ? nullptr : asJavaObject(args.front());
        auto* initiating = receiver ? receiver->defining_loader : frame.defining_loader;
        auto* system = dex_native_loader_.asObject();
        if (initiating != nullptr && initiating == system && cached_call.resolved_loader == initiating &&
            cached_call.target.method == target.method && !execution().exception_pending) {
            execution().managed_call_pending = reuse;
            return invoke(target, args, initiating);
        }
        auto* loader = loaderForClassName(target.method->class_name, initiating);
        if (execution().exception_pending) return Value();
        if (initiating != nullptr && initiating == system && loader == initiating &&
            cached_call.target.method == target.method) {
            // loaderForClassName recorded this class in resolved_system_classes_, which only grows.
            cached_call.resolved_loader = initiating;
            if (cached_call.declared == declared && cached_call.kind == kind && !cached_call.handler) {
                prepareFastInvoke(cached_call, insn);
            }
        }
        execution().managed_call_pending = reuse;
        return invoke(target, args, loader ? loader : initiating);
    };
    // Super dispatch depends on the caller. Loader resolution remains per invocation.
    if (kind != InvokeKind::Super && cached_call.declared == declared &&
        cached_call.kind == kind && cached_call.receiver == receiver_class) {
        if (cached_call.handler) {
            return (*cached_call.handler)(*this, args,
                cached_call.static_builtin ? declared->class_name : receiver_class, declared->name);
        }
        return callTarget(cached_call.target);
    }

    if (virtual_call) {

        if (!registry.isBuiltinClass(receiver_class) && registry.isBuiltinClass(declared->class_name)) {
            const auto override = dex_bundle_.findMethod(receiver_class, declared->name, declared->descriptor);
            if (override && override.method->hasCode() &&
                override.method->class_name != declared->class_name) {
                return invoke(override, args);
            }
        }

        if (str::startsWith(declared->class_name, "Ljava/util/") &&
            dex_bundle_.findClass(receiver_class) != nullptr) {
            const auto override = dex_bundle_.findMethod(receiver_class, declared->name, declared->descriptor);
            if (override && override.method->hasCode() &&
                !BuiltinRegistry::instance().isBuiltinClass(override.method->class_name)) {
                return invoke(override, args);
            }
        }
    }

    // Executor dispatch needs the receiver's pool state, which a cached handler cannot test.
    const bool stateful_executor = virtual_call && declared->name == "execute" &&
        declared->descriptor == "(Ljava/lang/Runnable;)V" &&
        str::startsWith(declared->class_name, "Ljava/util/concurrent/");
    if (stateful_executor) {
        bool handled = false;
        auto result = dispatchThread(*declared, args, handled);
        if (handled) return result;
    }

    // 1) 内置实现优先（含"接口声明 + 内置实现"的情况）
    if (!receiver_class.empty() && registry.isBuiltinClass(receiver_class)) {
        if (const NativeHandler* handler =
                registry.find(receiver_class, declared->name, declared->descriptor)) {
            if (kind != InvokeKind::Super && !stateful_executor) {
                cached_call = {declared, kind, receiver_class, handler, {}};
            }
            return (*handler)(*this, args, receiver_class, declared->name);
        }
    }
    if (registry.isBuiltinClass(declared->class_name)) {
        if ((kind == InvokeKind::Virtual || kind == InvokeKind::Interface) && !args.empty() &&
            str::startsWith(declared->class_name, "Ljava/util/")) {
            const auto* receiver = asJavaObject(args.front());
            const char* backing = nullptr;
            if (dynamic_cast<const JavaList*>(receiver)) backing = "Ljava/util/ArrayList;";
            if (dynamic_cast<const JavaMap*>(receiver)) backing = "Ljava/util/HashMap;";
            if (backing != nullptr && registry.find(declared->class_name, declared->name, declared->descriptor) == nullptr) {
                if (const auto* handler = registry.find(backing, declared->name, declared->descriptor)) {
                    return (*handler)(*this, args, backing, declared->name);
                }
            }
        }
        bool handled = false;
        const NativeHandler* used_handler = nullptr;
        // For static calls every gate before BuiltinRegistry::find in dispatchBuiltin depends only
        // on the method, except TimeUnit and the ReflectedType accessors, which read the arguments.
        static const std::unordered_set<std::string> argument_gated_names = {
            "getGenericDeclaration", "getName", "getTypeName", "getBounds", "getRawType",
            "getGenericComponentType", "getOwnerType", "getLowerBounds", "getUpperBounds",
            "getActualTypeArguments"};
        // Classes whose gates read the arguments (reflection, annotations, threads, TimeUnit)
        // always take the full path.
        const auto& owner = declared->class_name;
        const bool argument_gated_owner =
            str::startsWith(owner, "Ljava/lang/reflect/") || str::startsWith(owner, "Ljava/lang/annotation/") ||
            str::startsWith(owner, "Ljava/lang/invoke/") || str::startsWith(owner, "Ljava/util/concurrent/") ||
            owner == "Ljava/lang/Class;" || owner == "Lsun/misc/Unsafe;" || owner == "Ljava/lang/Object;" ||
            owner == "Ljava/lang/Thread;" || str::startsWith(owner, "Ljava/lang/ThreadLocal");
        const bool cacheable = is_static && !argument_gated_owner &&
            argument_gated_names.count(declared->name) == 0 && declared->name != "annotationType";
        Value result = dispatchBuiltin(*declared, args, handled, cacheable ? &used_handler : nullptr);
        if (handled && used_handler != nullptr) {
            cached_call = {declared, kind, receiver_class, used_handler, {}};
            cached_call.static_builtin = true;
        }
        if (handled) return result;
    }

    // 2) 解析实际执行的方法
    ResolvedMethod target;
    if (kind == InvokeKind::Direct) {
        target = dex_bundle_.declaredMethod(declared->class_name, declared->name, declared->descriptor);
    } else if (kind == InvokeKind::Super) {
        const ClassInfo* caller = dex_bundle_.findClass(frame.method->class_name);
        const ClassInfo* owner = dex_bundle_.findClass(declared->class_name);
        if (owner != nullptr && owner->isInterface()) {
            target = dex_bundle_.findMethod(owner->name, declared->name, declared->descriptor);
        } else if (caller != nullptr) {
            target = dex_bundle_.findMethod(caller->super_name, declared->name, declared->descriptor);
            if (!target) {
                target = externalSpiderMethod(dex, caller->super_name, declared->name, declared->descriptor);
                if (!target && !dex_bundle_.findClass(kCatVodSpiderClass) &&
                    dex_bundle_.isAssignable(caller->super_name, kCatVodSpiderClass)) {
                    if (const auto* handler = registry.find(kCatVodSpiderClass, declared->name, declared->descriptor)) {
                        return (*handler)(*this, args, kCatVodSpiderClass, declared->name);
                    }
                }
            }
        }
        if (!target) {
            if (owner == nullptr) return runFrame(dex, *declared, args, frame.defining_loader, reuse);
            throwException("Ljava/lang/NoSuchMethodError;", declared->class_name + "->" +
                           declared->name + declared->descriptor);
            return Value();
        }
    } else {
        const auto& start = is_static ? declared->class_name : receiver_class;
        auto& targets = dispatch_targets_[declared];
        auto cached = targets.find(start);
        if (cached == targets.end()) {
            cached = targets.emplace(start, dex_bundle_.findMethod(start, declared->name, declared->descriptor)).first;
        }
        target = cached->second;
    }

    if (!target) target = dex_bundle_.declaredMethod(declared->class_name, declared->name, declared->descriptor);
    if (!target) {
        target = externalSpiderMethod(dex, declared->class_name, declared->name, declared->descriptor);
        if (target && target.method->is_static != is_static) {
            throwException("Ljava/lang/IncompatibleClassChangeError;", declared->name + declared->descriptor);
            return {};
        }
    }
    if (target) {
        if (kind != InvokeKind::Super && !registry.isBuiltinClass(declared->class_name)) {
            cached_call = {declared, kind, receiver_class, nullptr, target};
        }
        return callTarget(target);
    }
    // A DEX can legally reference an inherited host method through its own Spider type.
    if (declared->name != "<init>" &&
        dex_bundle_.isAssignable(declared->class_name, kCatVodSpiderClass)) {
        if (const auto* handler = registry.find(kCatVodSpiderClass, declared->name, declared->descriptor)) {
            return (*handler)(*this, args, kCatVodSpiderClass, declared->name);
        }
    }
    return runFrame(dex, *declared, args, frame.defining_loader, reuse, is_static);
}

// Monomorphic DEX call site with a resolved system-loader target. The checks below mirror the
// order of invokeAt -> invoke -> runFrame; any case they do not cover falls back to that path.
void BytecodeInterpreter::prepareFastInvoke(InvokeCacheEntry& entry, const DecodedInstruction& insn) {
    entry.fast = false;
    const auto& target = entry.target;
    if (!target || target.dex == nullptr || target.method == nullptr) return;
    const MethodInfo& method = *target.method;
    const bool is_static = entry.kind == InvokeKind::Static;
    if (method.is_static != is_static || entry.kind == InvokeKind::Super) return;
    if (!method.hasCode() || method.isSynchronized() || method.class_name == kDexNative) return;
    if (method.name == "yq" || method.name == "tF") return;  // native HTML entry points
    if (BuiltinRegistry::instance().isBuiltinClass(method.class_name)) return;
    MethodCode code;
    if (!target.dex->getMethodCode(method.method_idx, code) || !code.valid()) return;
    const bool is_range = insn.format == kFmt3rc || insn.format == kFmt4rcc;
    const size_t slot_count = insn.arg_count;
    if (slot_count > sizeof(entry.src_slots) || (!is_range && slot_count > 5)) return;
    if (!is_static && slot_count == 0) return;

    // Same slot walk as collectArguments followed by the register placement in runFrame.
    const size_t start = code.registers_size >= code.ins_size
        ? static_cast<size_t>(code.registers_size - code.ins_size) : 0;
    uint8_t copies = 0;
    size_t source = 0;
    size_t destination = start;
    size_t argument_index = 0;
    const size_t total = method.parameter_types.size() + (is_static ? 0 : 1);
    for (; argument_index < total; ++argument_index) {
        if (source >= slot_count) break;
        if (destination >= code.registers_size) break;
        entry.src_slots[copies] = static_cast<uint8_t>(source);
        entry.dst_slots[copies] = static_cast<uint16_t>(destination);
        ++copies;
        bool wide = false;
        if (is_static || argument_index > 0) {
            const size_t parameter = is_static ? argument_index : argument_index - 1;
            wide = isWideType(method.parameter_types[parameter]);
        }
        source += wide ? 2 : 1;
        destination += wide ? 2 : 1;
    }
    entry.copy_count = copies;
    entry.arg_count = insn.arg_count;
    entry.code = code;
    entry.decoded = nullptr;
    if (code.insns != nullptr && code.insns_size <= 16384) {
        auto& decoded = decoded_methods_[code.insns];
        if (!decoded) decoded = std::make_unique<CallFrame::CachedInstruction[]>(code.insns_size);
        entry.decoded = decoded.get();
    }
    entry.fast = true;
}

bool BytecodeInterpreter::tryFastInvoke(InvokeCacheEntry& entry, const DecodedInstruction& insn,
                                        CallFrame& caller, Value& result) {
    auto& state = execution();
    if (state.lock == nullptr || state.exception_pending) return false;
    const bool is_static = entry.kind == InvokeKind::Static;
    const bool is_range = insn.format == kFmt3rc || insn.format == kFmt4rcc;
    const auto argument = [&](unsigned slot) -> const Value& {
        return is_range ? caller.reg(static_cast<uint32_t>(insn.first_reg + slot))
                        : caller.reg(insn.arg_regs[slot]);
    };
    JavaObject* initiating = caller.defining_loader;
    if (!is_static) {
        const Value& self = argument(0);
        if (self.type != ValueType::OBJECT && self.type != ValueType::ARRAY) return false;
        auto* object = static_cast<JavaObject*>(self.data.ptr);
        // Plain DEX objects only: lambdas and builtin collections take the general path.
        if (object == nullptr || typeid(*object) != typeid(JavaObject)) return false;
        if (object->class_name != entry.receiver || !native_html_nodes_.empty()) return false;
        initiating = object->defining_loader;
    }
    if (initiating == nullptr || initiating != dex_native_loader_.asObject() ||
        entry.resolved_loader != initiating) return false;
    const MethodInfo& method = *entry.target.method;
    if (is_static && !entry.static_ready) {
        if (initialized_static_methods_.find(StaticInitKey{&method, initiating}) ==
            initialized_static_methods_.end()) return false;
        entry.static_ready = true;  // resolved_loader is fixed for this entry
    }
    if (state.stack.full()) return false;

    CallFrame* frame = state.stack.push(method, entry.code, *entry.target.dex);
    if (frame == nullptr) return false;
    frame->defining_loader = initiating;
    frame->managed_entry = true;
    frame->method_decoded = entry.decoded;
    for (uint8_t i = 0; i < entry.copy_count; ++i) {
        const auto& arg = argument(entry.src_slots[i]);
        if (!is_static && i == 0) frame->registers[entry.dst_slots[i]] = arg;
        else frame->registers[entry.dst_slots[i]] = typedRegister(method.parameter_types[is_static ? i : i - 1], arg);
    }
    result = execute(*frame);
    state.stack.pop();
    if (state.exception_pending) result = state.pending_exception;
    return true;
}

// ============================================================================
// 指令主循环
// ============================================================================

// 二元运算辅助宏（仅在本文件内使用）
#define TVB_INT_BIN(EXPR)                                              \
    do {                                                               \
        const int32_t x__ = frame.reg(insn.b).asInt();                 \
        const int32_t y__ = frame.reg(insn.c).asInt();                 \
        frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(EXPR))); \
    } while (0)

#define TVB_LONG_BIN(EXPR)                                             \
    do {                                                               \
        const int64_t x__ = frame.reg(insn.b).asLong();                \
        const int64_t y__ = frame.reg(insn.c).asLong();                \
        frame.setReg(insn.a, Value::makeLong(static_cast<int64_t>(EXPR))); \
    } while (0)

#define TVB_INT_BIN2(EXPR)                                             \
    do {                                                               \
        const int32_t x__ = frame.reg(insn.a).asInt();                 \
        const int32_t y__ = frame.reg(insn.b).asInt();                 \
        frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(EXPR))); \
    } while (0)

#define TVB_LONG_BIN2(EXPR)                                            \
    do {                                                               \
        const int64_t x__ = frame.reg(insn.a).asLong();                \
        const int64_t y__ = frame.reg(insn.b).asLong();                \
        frame.setReg(insn.a, Value::makeLong(static_cast<int64_t>(EXPR))); \
    } while (0)

Value BytecodeInterpreter::execute(CallFrame& frame) {
#ifdef TVBOX_TRACE_SPIDER_RECEIVERS
    const auto& method = *frame.method;
    if (!method.is_static && frame.code.ins_size && frame.code.ins_size <= frame.code.registers_size &&
        (method.name == "init" || method.name == "homeContent" || method.name == "categoryContent")) {
        const auto* receiver = asJavaObject(frame.reg(frame.code.registers_size - frame.code.ins_size));
        if (receiver && dex_bundle_.isAssignable(receiver->class_name, kCatVodSpiderClass)) {
            const Value site_key = receiver->getField("Lcom/github/catvod/crawler/Spider;->siteKey:Ljava/lang/String;");
            const bool has_site_key = site_key.type == ValueType::STRING && !site_key.asString().empty();
            TVBOX_LOGD(kLogTag, "catalog receiver id=%llu type=%s owner=%s method=%s%s depth=%u site_key_present=%d",
                       static_cast<unsigned long long>(receiver->diagnostic_id), receiver->class_name.c_str(),
                       method.class_name.c_str(), method.name.c_str(), method.descriptor.c_str(),
                       static_cast<unsigned>(stack().depth()), has_site_key ? 1 : 0);
        }
    }
#endif
    auto& state = execution();
    const bool worker = worker_interpreter_ == this;
    const DexFile& dex = *frame.dex;
    const uint16_t* insns = frame.code.insns;
    const uint32_t insns_size = frame.code.insns_size;

    // 运行时异常统一通过这里抛出，交给本帧的 try 块或向上传播
    auto raise = [this, &state](const char* class_name, const std::string& message) {
        state.pending_exception = makeExceptionValue(class_name, message);
        state.exception_pending = true;
    };

    CallFrame::CachedInstruction* const decoded_table = frame.method_decoded;
    for (;;) {
        if (worker && stopping_threads_) {
            TVBOX_LOGD(kLogTag, "Java worker stopped at %s->%s%s pc=%u", frame.method->class_name.c_str(),
                       frame.method->name.c_str(), frame.method->descriptor.c_str(), frame.pc);
            return Value();
        }
        // Budget, CPU sampling and yielding run every 64 instructions; see executionCheckpoint.
        if (state.exception_pending) {
            if (handleException(frame)) {
                continue;
            }
            Value exception = state.pending_exception;
            std::string exception_message;
            if (JavaObject* object = asJavaObject(exception)) {
                const Value detail = object->getField("detailMessage");
                if (detail.type == ValueType::STRING && !detail.isNull()) {
                    exception_message = detail.asString();
                }
            }
            std::string exception_log_detail = exception_message;
            std::transform(exception_log_detail.begin(), exception_log_detail.end(),
                           exception_log_detail.begin(), [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            const bool sensitive_exception =
                exception_log_detail.find("://") != std::string::npos ||
                exception_log_detail.find("token") != std::string::npos ||
                exception_log_detail.find("cookie") != std::string::npos ||
                exception_log_detail.find("password") != std::string::npos ||
                exception_log_detail.find("secret") != std::string::npos ||
                exception_log_detail.find("sign") != std::string::npos ||
                exception_message.find("令牌") != std::string::npos ||
                exception_message.find("密码") != std::string::npos ||
                exception_message.find("签名") != std::string::npos;
            if (sensitive_exception) {
                exception_log_detail = "<redacted>";
            } else {
                std::replace_if(exception_log_detail.begin(), exception_log_detail.end(),
                                [](unsigned char c) {
                                    return c < 0x20 || c == '"' || c == '\\';
                                }, ' ');
                if (exception_log_detail.size() > 160) {
                    exception_log_detail.resize(160);
                    exception_log_detail += "...";
                }
            }
            TVBOX_LOGD(kLogTag, "%s: %s->%s%s propagated %s at %u detail=%s",
                       dex_bundle_.entryName(dex).c_str(), frame.method->class_name.c_str(),
                       frame.method->name.c_str(), frame.method->descriptor.c_str(),
                       classNameOf(exception).c_str(), frame.pc == 0 ? 0 : frame.pc - 1,
                       exception_log_detail.empty() ? "-" : exception_log_detail.c_str());
            // A top-level <clinit> still has an initialization boundary to unwind.
            if (state.stack.depth() == 1 && !state.initialization_depth) reportUncaughtException();
            return exception;
        }

        if (frame.pc >= insns_size) {
            // 走到代码末尾（正常编译产物会以 return 结束）
            return Value();
        }

        if (++state.instruction_count >= state.check_at && !executionCheckpoint(frame)) return Value();
        const DecodedInstruction* decoded = nullptr;
        if (decoded_table != nullptr) {
            auto& slot = decoded_table[frame.pc];
            if (slot.code == nullptr) {
                if (InstructionDecoder::decode(insns, insns_size, frame.pc, slot.instruction)) {
                    slot.code = insns;
                    decoded = &slot.instruction;
                }
            } else {
                decoded = &slot.instruction;
            }
        } else {
            decoded = frame.instruction();
        }
        if (!decoded) {
            setError(dex_bundle_.entryName(dex) + "：非法指令 @ " + std::to_string(frame.pc) +
                     "（" + frame.method->class_name + "->" + frame.method->name + frame.method->descriptor + "）");
            return Value();
        }
        const auto& insn = *decoded;
        frame.pc = insn.pc + insn.width;

        switch (insn.opcode) {
            // ---------------- 空操作 / 伪指令 ----------------
            case OP_NOP: {
                // switch / fill-array-data 的负载以特殊 nop 开头，需要整体跳过
                if (insn.pc < insns_size) {
                    const uint8_t ident = static_cast<uint8_t>((insns[insn.pc] >> 8) & 0xFF);
                    if (ident == 0x01 && insn.pc + 1 < insns_size) {
                        frame.pc = insn.pc + 4 + static_cast<uint32_t>(insns[insn.pc + 1]) * 2;
                    } else if (ident == 0x02 && insn.pc + 1 < insns_size) {
                        frame.pc = insn.pc + 2 + static_cast<uint32_t>(insns[insn.pc + 1]) * 4;
                    } else if (ident == 0x03 && insn.pc + 3 < insns_size) {
                        const uint32_t width = insns[insn.pc + 1];
                        const uint32_t count = static_cast<uint32_t>(insns[insn.pc + 2]) |
                                               (static_cast<uint32_t>(insns[insn.pc + 3]) << 16);
                        frame.pc = insn.pc + 4 + (width * count + 1) / 2;
                    }
                }
                break;
            }

            // ---------------- 数据传送 ----------------
            case OP_MOVE:
            case OP_MOVE_FROM16:
            case OP_MOVE_16:
            case OP_MOVE_WIDE:
            case OP_MOVE_WIDE_FROM16:
            case OP_MOVE_WIDE_16:
            case OP_MOVE_OBJECT:
            case OP_MOVE_OBJECT_FROM16:
            case OP_MOVE_OBJECT_16:
                frame.setReg(insn.a, frame.reg(insn.b));
                break;

            case OP_MOVE_RESULT:
            case OP_MOVE_RESULT_WIDE:
            case OP_MOVE_RESULT_OBJECT:
                frame.setReg(insn.a, frame.has_result ? frame.result : Value());
                frame.has_result = false;
                break;

            case OP_MOVE_EXCEPTION:
                frame.setReg(insn.a, frame.has_exception ? frame.exception : Value());
                frame.has_exception = false;
                break;

            // ---------------- 返回 ----------------
            case OP_RETURN_VOID:
                return Value();

            case OP_RETURN:
            case OP_RETURN_WIDE:
                return typedRegister(frame.method->return_type, frame.reg(insn.a));

            case OP_RETURN_OBJECT: {
                const Value& result = frame.reg(insn.a);
                if (result.type == ValueType::INT && result.asInt() == 0) {
                    return Value::makeObject(nullptr);
                }
                return result;
            }

            // ---------------- 常量 ----------------
            case OP_CONST_4:
            case OP_CONST_16:
            case OP_CONST:
            case OP_CONST_HIGH16:
                frame.setReg(insn.a, Value::makeInt(insn.literal));
                break;

            case OP_CONST_WIDE_16:
            case OP_CONST_WIDE_32:
                frame.setReg(insn.a, Value::makeLong(insn.literal));
                break;

            case OP_CONST_WIDE:
            case OP_CONST_WIDE_HIGH16:
                frame.setReg(insn.a, Value::makeLong(insn.wide_literal));
                break;

            case OP_CONST_STRING:
            case OP_CONST_STRING_JUMBO:
                frame.setReg(insn.a, internString(Value::makeString(dex.getString(insn.index))));
                break;

            case OP_CONST_CLASS: {
                frame.setReg(insn.a, classObject(dex.getType(insn.index)));
                break;
            }

            // ---------------- 监视器 ----------------
            case OP_MONITOR_ENTER:
                enterMonitor(frame.reg(insn.a));
                break;
            case OP_MONITOR_EXIT:
                exitMonitor(frame.reg(insn.a));
                break;

            // ---------------- 类型 ----------------
            case OP_CHECK_CAST: {
                const std::string& target = dex.getType(insn.index);
                const Value& value = frame.reg(insn.a);
                if (!value.isReference() || target.empty()) break;

                const std::string& actual = classNameOf(value);
                // Same type outside the DEX: dynamicInstanceOf reaches isAssignable(actual, actual).
                if (hostCastIdentity(actual, target)) break;
                if (!actual.empty() && !dynamicInstanceOf(value, target, frame.defining_loader)) {
                    TVBOX_LOGD(kLogTag, "check-cast mismatch: %s -> %s in %s->%s%s at %u",
                               actual.c_str(), target.c_str(), frame.method->class_name.c_str(),
                               frame.method->name.c_str(), frame.method->descriptor.c_str(), frame.pc);
                    raise("Ljava/lang/ClassCastException;", actual + " cannot be cast to " + target);
                    continue;
                }
                break;
            }

            case OP_INSTANCE_OF: {
                const std::string target = dex.getType(insn.index);
                const Value& value = frame.reg(insn.b);

                frame.setReg(insn.a, Value::makeBool(dynamicInstanceOf(value, target)));
                break;
            }

            case OP_ARRAY_LENGTH: {
                auto* array = dynamic_cast<JavaArray*>(
                    static_cast<JavaObject*>(frame.reg(insn.b).asObject()));
                if (array == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "array-length 作用于 null");
                    continue;
                }
                frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(array->length())));
                break;
            }

            // ---------------- 对象创建 ----------------
            case OP_NEW_INSTANCE: {
                const std::string& class_name = dex.getType(insn.index);
                JavaObject* defining_loader = nullptr;
                if (ready_host_types_.find(&class_name) == ready_host_types_.end()) {
                    defining_loader = loaderForClassName(class_name, frame.defining_loader);
                    if (state.exception_pending) continue;
                    const bool dex_class = dex_bundle_.findClass(class_name) != nullptr;
                    if (defining_loader == nullptr && dex_class) {
                        defining_loader = frame.defining_loader;
                    }
                    ensureClassInitialized(class_name, defining_loader);
                    if (state.exception_pending) continue;
                    // Non-DEX classes resolve to no loader and keep their initialized state.
                    if (!dex_class && defining_loader == nullptr && !hasError() &&
                        initialized_classes_.count(class_name) != 0) {
                        ready_host_types_.insert(&class_name);
                    }
                }

                Value object;
                if (!createBuiltinObject(*this, class_name, object)) {
                    object = Value::makeObject(newObjectForLoader(class_name, defining_loader));
                } else if (auto* instance = asJavaObject(object)) {
                    instance->defining_loader = defining_loader;
                }
                frame.setReg(insn.a, object);
                break;
            }

            case OP_NEW_ARRAY: {
                const std::string& descriptor = dex.getType(insn.index);
                const int32_t length = frame.reg(insn.b).asInt();
                if (length < 0) {
                    raise("Ljava/lang/NegativeArraySizeException;",
                          "长度为负：" + std::to_string(length));
                    continue;
                }
                if (static_cast<size_t>(length) > JavaArray::maxLength(arrayElementType(descriptor))) {
                    TVBOX_LOGD(kLogTag, "%s: %s->%s array length %d exceeded the limit at %u",
                               dex_bundle_.entryName(dex).c_str(), frame.method->class_name.c_str(),
                               frame.method->name.c_str(), length, insn.pc);
                    raise("Ljava/lang/OutOfMemoryError;", "DEX array exceeds host allocation limit");
                    continue;
                }
                auto* array = heap_.createArray(arrayElementType(descriptor), static_cast<size_t>(length), descriptor);
                if (array == nullptr) {
                    raise("Ljava/lang/OutOfMemoryError;", "数组分配失败");
                    continue;
                }
                const auto component_offset = descriptor.find_first_not_of('[');
                if (component_offset != std::string::npos && component_offset + 1 == descriptor.size()) {
                    // Primitive component: no DEX class, so loaderForClassName would return null.
                    array->defining_loader = nullptr;
                } else {
                    const auto component = component_offset == std::string::npos
                        ? std::string() : descriptor.substr(component_offset);
                    array->defining_loader = loaderForClassName(component, frame.defining_loader);
                    if (state.exception_pending) continue;
                }
                frame.setReg(insn.a, Value::makeArray(array));
                break;
            }

            case OP_FILLED_NEW_ARRAY:
            case OP_FILLED_NEW_ARRAY_RANGE: {
                const std::string descriptor = dex.getType(insn.index);

                std::vector<Value> elements;
                if (insn.format == kFmt3rc) {
                    for (uint8_t i = 0; i < insn.arg_count; ++i) {
                        elements.push_back(frame.reg(insn.first_reg + i));
                    }
                } else {
                    for (uint8_t i = 0; i < insn.arg_count && i < 5; ++i) {
                        elements.push_back(frame.reg(insn.arg_regs[i]));
                    }
                }

                auto* array = heap_.createArray(valueTypeOf(descriptor.empty() ? descriptor : descriptor.substr(1)),
                                                elements.size());
                if (array == nullptr) {
                    raise("Ljava/lang/OutOfMemoryError;", "数组分配失败");
                    continue;
                }
                array->class_name = descriptor;
                const auto component_offset = descriptor.find_first_not_of('[');
                const auto component = component_offset == std::string::npos
                    ? std::string() : descriptor.substr(component_offset);
                array->defining_loader = loaderForClassName(component, frame.defining_loader);
                if (state.exception_pending) continue;
                for (size_t i = 0; i < elements.size(); ++i) {
                    array->set(i, descriptor.size() > 1 &&
                        (descriptor[1] == 'L' || descriptor[1] == '[')
                        ? normalizeReference(elements[i]) : elements[i]);
                }

                frame.result = Value::makeArray(array);
                frame.has_result = true;
                break;
            }

            case OP_FILL_ARRAY_DATA: {
                const uint32_t payload = insn.pc + static_cast<uint32_t>(insn.literal);
                if (payload + 3 >= insns_size) {
                    setError("fill-array-data 负载越界");
                    return Value();
                }
                const uint32_t element_width = insns[payload + 1];
                const uint32_t count = static_cast<uint32_t>(insns[payload + 2]) |
                                       (static_cast<uint32_t>(insns[payload + 3]) << 16);

                auto* array = dynamic_cast<JavaArray*>(
                    static_cast<JavaObject*>(frame.reg(insn.a).asObject()));
                if (array == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "fill-array-data 作用于 null");
                    continue;
                }

                const uint8_t* bytes = reinterpret_cast<const uint8_t*>(insns + payload + 4);
                for (uint32_t i = 0; i < count && i < array->length(); ++i) {
                    const uint8_t* item = bytes + i * element_width;
                    switch (element_width) {
                        case 1:
                            array->set(i, Value::makeInt(static_cast<int8_t>(item[0])));
                            break;
                        case 2:
                            array->set(i, Value::makeInt(static_cast<int16_t>(readU2(item))));
                            break;
                        case 4:
                            array->set(i, Value::makeInt(static_cast<int32_t>(readU4(item))));
                            break;
                        case 8: {
                            const uint64_t low = readU4(item);
                            const uint64_t high = readU4(item + 4);
                            array->set(i, Value::makeLong(static_cast<int64_t>(low | (high << 32))));
                            break;
                        }
                        default:
                            break;
                    }
                }
                break;
            }

            case OP_THROW:
                state.pending_exception = frame.reg(insn.a);
                state.exception_pending = true;
                continue;

            // ---------------- 跳转 ----------------
            case OP_GOTO:
            case OP_GOTO_16:
            case OP_GOTO_32:
                frame.pc = insn.pc + static_cast<uint32_t>(insn.literal);
                break;

            case OP_PACKED_SWITCH: {
                const int32_t key = frame.reg(insn.a).asInt();
                const uint32_t payload = insn.pc + static_cast<uint32_t>(insn.literal);
                if (payload + 3 >= insns_size) {
                    setError("packed-switch 负载越界");
                    return Value();
                }
                const uint32_t size = insns[payload + 1];
                const int32_t first_key = static_cast<int32_t>(
                    static_cast<uint32_t>(insns[payload + 2]) |
                    (static_cast<uint32_t>(insns[payload + 3]) << 16));

                const int64_t offset = static_cast<int64_t>(key) - first_key;
                if (offset >= 0 && static_cast<uint32_t>(offset) < size) {
                    const uint32_t pos = payload + 4 + static_cast<uint32_t>(offset) * 2;
                    if (pos + 1 < insns_size) {
                        const int32_t target = static_cast<int32_t>(
                            static_cast<uint32_t>(insns[pos]) |
                            (static_cast<uint32_t>(insns[pos + 1]) << 16));
                        frame.pc = insn.pc + static_cast<uint32_t>(target);
                    }
                }
                break;
            }

            case OP_SPARSE_SWITCH: {
                const int32_t key = frame.reg(insn.a).asInt();
                const uint32_t payload = insn.pc + static_cast<uint32_t>(insn.literal);
                if (payload + 3 >= insns_size) {
                    setError("sparse-switch 负载越界");
                    return Value();
                }
                const uint32_t size = insns[payload + 1];

                for (uint32_t i = 0; i < size; ++i) {
                    const uint32_t key_pos = payload + 2 + i * 2;
                    if (key_pos + 1 >= insns_size) break;

                    const int32_t candidate = static_cast<int32_t>(
                        static_cast<uint32_t>(insns[key_pos]) |
                        (static_cast<uint32_t>(insns[key_pos + 1]) << 16));
                    if (candidate != key) continue;

                    const uint32_t target_pos = payload + 2 + size * 2 + i * 2;
                    if (target_pos + 1 >= insns_size) break;

                    const int32_t target = static_cast<int32_t>(
                        static_cast<uint32_t>(insns[target_pos]) |
                        (static_cast<uint32_t>(insns[target_pos + 1]) << 16));
                    frame.pc = insn.pc + static_cast<uint32_t>(target);
                    break;
                }
                break;
            }

            // ---------------- 比较 ----------------
            case OP_CMPL_FLOAT:
            case OP_CMPG_FLOAT: {
                const float x = dexFloat(frame.reg(insn.b));
                const float y = dexFloat(frame.reg(insn.c));
                int32_t result;
                if (std::isnan(x) || std::isnan(y)) {
                    result = (insn.opcode == OP_CMPG_FLOAT) ? 1 : -1;
                } else {
                    result = (x < y) ? -1 : (x > y ? 1 : 0);
                }
                frame.setReg(insn.a, Value::makeInt(result));
                break;
            }

            case OP_CMPL_DOUBLE:
            case OP_CMPG_DOUBLE: {
                const double x = dexDouble(frame.reg(insn.b));
                const double y = dexDouble(frame.reg(insn.c));
                int32_t result;
                if (std::isnan(x) || std::isnan(y)) {
                    result = (insn.opcode == OP_CMPG_DOUBLE) ? 1 : -1;
                } else {
                    result = (x < y) ? -1 : (x > y ? 1 : 0);
                }
                frame.setReg(insn.a, Value::makeInt(result));
                break;
            }

            case OP_CMP_LONG: {
                const int64_t x = frame.reg(insn.b).asLong();
                const int64_t y = frame.reg(insn.c).asLong();
                frame.setReg(insn.a, Value::makeInt(x < y ? -1 : (x > y ? 1 : 0)));
                break;
            }

            // ---------------- 条件跳转 ----------------
            case OP_IF_EQ:
            case OP_IF_NE: {
                const Value& x = frame.reg(insn.a);
                const Value& y = frame.reg(insn.b);
                const bool equal = (x.isReference() || y.isReference())
                                       ? referencesEqual(x, y)
                                       : (x.asLong() == y.asLong());
                const bool taken = (insn.opcode == OP_IF_EQ) ? equal : !equal;
                if (taken) frame.pc = insn.pc + static_cast<uint32_t>(insn.literal);
                break;
            }

            case OP_IF_LT:
            case OP_IF_GE:
            case OP_IF_GT:
            case OP_IF_LE: {
                const int32_t x = frame.reg(insn.a).asInt();
                const int32_t y = frame.reg(insn.b).asInt();
                bool taken = false;
                switch (insn.opcode) {
                    case OP_IF_LT: taken = x < y; break;
                    case OP_IF_GE: taken = x >= y; break;
                    case OP_IF_GT: taken = x > y; break;
                    default: taken = x <= y; break;
                }
                if (taken) frame.pc = insn.pc + static_cast<uint32_t>(insn.literal);
                break;
            }

            case OP_IF_EQZ:
            case OP_IF_NEZ:
            case OP_IF_LTZ:
            case OP_IF_GEZ:
            case OP_IF_GTZ:
            case OP_IF_LEZ: {
                const Value& value = frame.reg(insn.a);
                int32_t number = 0;
                bool is_zero = false;

                if (value.isReference()) {
                    is_zero = value.isNull();
                    number = is_zero ? 0 : 1;
                } else {
                    number = value.asInt();
                    is_zero = (number == 0);
                }

                bool taken = false;
                switch (insn.opcode) {
                    case OP_IF_EQZ: taken = is_zero; break;
                    case OP_IF_NEZ: taken = !is_zero; break;
                    case OP_IF_LTZ: taken = number < 0; break;
                    case OP_IF_GEZ: taken = number >= 0; break;
                    case OP_IF_GTZ: taken = number > 0; break;
                    default: taken = number <= 0; break;
                }
                if (taken) frame.pc = insn.pc + static_cast<uint32_t>(insn.literal);
                break;
            }

            // ---------------- 数组读写 ----------------
            case OP_AGET:
            case OP_AGET_WIDE:
            case OP_AGET_OBJECT:
            case OP_AGET_BOOLEAN:
            case OP_AGET_BYTE:
            case OP_AGET_CHAR:
            case OP_AGET_SHORT: {
                auto* array = dynamic_cast<JavaArray*>(
                    static_cast<JavaObject*>(frame.reg(insn.b).asObject()));
                if (array == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "数组读取作用于 null");
                    continue;
                }
                const int32_t index = frame.reg(insn.c).asInt();
                if (index < 0 || static_cast<size_t>(index) >= array->length()) {
                    raise("Ljava/lang/ArrayIndexOutOfBoundsException;",
                          "索引 " + std::to_string(index) + "，长度 " +
                              std::to_string(array->length()));
                    continue;
                }

                Value value = array->get(static_cast<size_t>(index));
                switch (insn.opcode) {
                    case OP_AGET_BOOLEAN:
                        value = Value::makeBool(value.asBool());
                        break;
                    case OP_AGET_BYTE:
                        value = Value::makeInt(static_cast<int8_t>(value.asInt()));
                        break;
                    case OP_AGET_CHAR: {
                        const auto character = static_cast<uint16_t>(value.asInt());
                        value.type = ValueType::CHAR;
                        value.data.c = character;
                        break;
                    }
                    case OP_AGET_SHORT:
                        value = Value::makeInt(static_cast<int16_t>(value.asInt()));
                        break;
                    default:
                        break;
                }
                frame.setReg(insn.a, value);
                break;
            }

            case OP_APUT:
            case OP_APUT_WIDE:
            case OP_APUT_OBJECT:
            case OP_APUT_BOOLEAN:
            case OP_APUT_BYTE:
            case OP_APUT_CHAR:
            case OP_APUT_SHORT: {
                auto* array = dynamic_cast<JavaArray*>(
                    static_cast<JavaObject*>(frame.reg(insn.b).asObject()));
                if (array == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "数组写入作用于 null");
                    continue;
                }
                const int32_t index = frame.reg(insn.c).asInt();
                if (index < 0 || static_cast<size_t>(index) >= array->length()) {
                    raise("Ljava/lang/ArrayIndexOutOfBoundsException;",
                          "索引 " + std::to_string(index) + "，长度 " +
                              std::to_string(array->length()));
                    continue;
                }
                const auto& value = frame.reg(insn.a);
                array->set(static_cast<size_t>(index), insn.opcode == OP_APUT_OBJECT
                    ? normalizeReference(value) : value);
                break;
            }

            // ---------------- 实例字段 ----------------
            case OP_IGET:
            case OP_IGET_WIDE:
            case OP_IGET_OBJECT:
            case OP_IGET_BOOLEAN:
            case OP_IGET_BYTE:
            case OP_IGET_CHAR:
            case OP_IGET_SHORT: {
                auto* object = asJavaObject(frame.reg(insn.b));
                if (object == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "读取字段时对象为 null");
                    continue;
                }
                const auto* field = dex.getFieldId(insn.index);
                const auto& type = dex.getType(field ? field->type_idx : NO_INDEX);
                const auto& key = instanceFieldKey(dex, insn.index);
                frame.setReg(insn.a, normalizeValue(type, object->getField(key)));
                break;
            }

            case OP_IPUT:
            case OP_IPUT_WIDE:
            case OP_IPUT_OBJECT:
            case OP_IPUT_BOOLEAN:
            case OP_IPUT_BYTE:
            case OP_IPUT_CHAR:
            case OP_IPUT_SHORT: {
                auto* object = asJavaObject(frame.reg(insn.b));
                if (object == nullptr) {
                    raise("Ljava/lang/NullPointerException;", "写入字段时对象为 null");
                    continue;
                }
                object->setField(instanceFieldKey(dex, insn.index), frame.reg(insn.a));
                break;
            }

            // ---------------- 静态字段 ----------------
            case OP_SGET:
            case OP_SGET_WIDE:
            case OP_SGET_OBJECT:
            case OP_SGET_BOOLEAN:
            case OP_SGET_BYTE:
            case OP_SGET_CHAR:
            case OP_SGET_SHORT: {
                const auto* field = dex.getFieldId(insn.index);
                auto& cached = system_static_reads_[insn.index % system_static_reads_.size()];
                if (field && cached.field == field && frame.defining_loader == dex_native_loader_.asObject()) {
                    frame.setReg(insn.a, normalizeValue(dex.getType(field->type_idx), *cached.slot));
                    break;
                }
                std::string class_name = dex.getFieldClassName(insn.index);
                const std::string name = dex.getFieldName(insn.index);
                const std::string type = dex.getFieldType(insn.index);
                if (class_name == "Lokhttp3/Dns;" && name == "SYSTEM" && type == "Lokhttp3/Dns;") {
                    frame.setReg(insn.a, systemDns());
                    break;
                }
                if (class_name == "Ljava/lang/System;" && type == "Ljava/io/PrintStream;" &&
                    (name == "out" || name == "err")) {
                    auto& stream = staticField(class_name, name);
                    if (stream.type == ValueType::VOID) stream = Value::makeObject(newObject(type));
                    frame.setReg(insn.a, stream);
                    break;
                }
                if (class_name == "Landroid/os/Build$VERSION;") {
                    if (name == "SDK_INT" && type == "I") {
                        frame.setReg(insn.a, Value::makeInt(30));
                        break;
                    }
                    if (type == "Ljava/lang/String;") {
                        static const std::unordered_map<std::string, std::string> version_values = {
                            {"SDK", "30"}, {"RELEASE", "11"}, {"CODENAME", "REL"}, {"INCREMENTAL", "1"}
                        };
                        const auto value = version_values.find(name);
                        if (value != version_values.end()) {
                            frame.setReg(insn.a, Value::makeString(value->second));
                            break;
                        }
                    }
                }
                if (class_name == "Landroid/os/Build$VERSION_CODES;" && type == "I") {
                    static const std::unordered_map<std::string, int32_t> version_codes = {
                        {"LOLLIPOP", 21}, {"M", 23}, {"N", 24}, {"O", 26},
                        {"P", 28}, {"Q", 29}, {"R", 30}
                    };
                    const auto value = version_codes.find(name);
                    if (value != version_codes.end()) {
                        frame.setReg(insn.a, Value::makeInt(value->second));
                        break;
                    }
                }
                if (class_name == "Landroid/os/Build;" && !dex_bundle_.findClass(class_name) &&
                    (type == "Ljava/lang/String;" || type == "[Ljava/lang/String;")) {
                    const auto& value = staticField(class_name, name);
                    if ((value.type == ValueType::STRING && type.front() == 'L') ||
                        (value.type == ValueType::ARRAY && type.front() == '[')) {
                        frame.setReg(insn.a, value);
                        break;
                    }
                }
                if (class_name == "Ljava/util/Collections;" && name == "EMPTY_LIST" && type == "Ljava/util/List;") {
                    frame.setReg(insn.a, emptyList());
                    break;
                }
                if (class_name == "Ljava/util/Collections;" && name == "EMPTY_MAP" && type == "Ljava/util/Map;") {
                    frame.setReg(insn.a, emptyMap());
                    break;
                }
                if (class_name == "Ljava/lang/Boolean;" && type == class_name && (name == "TRUE" || name == "FALSE")) {
                    frame.setReg(insn.a, boxedBoolean(name == "TRUE"));
                    break;
                }
                if (class_name == "Ljava/nio/ByteOrder;" && type == class_name &&
                    (name == "BIG_ENDIAN" || name == "LITTLE_ENDIAN")) {
                    frame.setReg(insn.a, byteOrder(name == "LITTLE_ENDIAN"));
                    break;
                }
                if (class_name == "Ljava/nio/charset/StandardCharsets;" && type == "Ljava/nio/charset/Charset;") {
                    static const std::unordered_map<std::string, std::string> names = {
                        {"UTF_8", "UTF-8"}, {"US_ASCII", "US-ASCII"}, {"ISO_8859_1", "ISO-8859-1"},
                        {"UTF_16", "UTF-16"}, {"UTF_16LE", "UTF-16LE"}, {"UTF_16BE", "UTF-16BE"}
                    };
                    if (const auto found = names.find(name); found != names.end()) {
                        auto& charset = staticField(class_name, name);
                        if (charset.type == ValueType::VOID) {
                            auto* object = newObject(type);
                            object->setField("name", Value::makeString(found->second));
                            charset = Value::makeObject(object);
                        }
                        frame.setReg(insn.a, charset);
                        break;
                    }
                }
                if (class_name == "Ljava/util/logging/Level;" && type == class_name) {
                    static const std::pair<const char*, int> levels[] = {
                        {"OFF", std::numeric_limits<int>::max()}, {"SEVERE", 1000},
                        {"WARNING", 900}, {"INFO", 800}, {"CONFIG", 700},
                        {"FINE", 500}, {"FINER", 400}, {"FINEST", 300},
                        {"ALL", std::numeric_limits<int>::min()},
                    };
                    const auto level = std::find_if(std::begin(levels), std::end(levels),
                        [&name](const auto& item) { return name == item.first; });
                    if (level != std::end(levels)) {
                        auto& value = staticField(class_name, name);
                        if (value.type == ValueType::VOID) {
                            auto* object = newObject(type);
                            object->setField("name", Value::makeString(name));
                            object->setField("value", Value::makeInt(level->second));
                            value = Value::makeObject(object);
                        }
                        frame.setReg(insn.a, value);
                        break;
                    }
                }
                if (class_name == "Ljava/util/concurrent/TimeUnit;" && type == class_name) {
                    frame.setReg(insn.a, timeUnit(name));
                    break;
                }
                if (type == class_name && (class_name == "Landroid/graphics/Bitmap$Config;" ||
                                           class_name == "Landroid/widget/ImageView$ScaleType;") &&
                    dex_bundle_.findClass(class_name) == nullptr) {
                    auto& value = staticField(class_name, name);
                    if (value.type == ValueType::VOID) value = Value::makeObject(newObject(type));
                    frame.setReg(insn.a, value);
                    break;
                }
                if (name == "TYPE" && type == "Ljava/lang/Class;") {
                    const Value primitive = primitiveClass(class_name);
                    if (primitive.type != ValueType::VOID) {
                        frame.setReg(insn.a, primitive);
                        break;
                    }
                }
                class_name = staticFieldOwner(class_name, name, type);

                auto* field_loader = loaderForClassName(class_name, frame.defining_loader);
                if (state.exception_pending) continue;
                if (field_loader == nullptr) field_loader = frame.defining_loader;
                ensureClassInitialized(class_name, field_loader);
                if (state.exception_pending) continue;
                const auto& slot = staticField(class_name, name, field_loader);
                if (field && field_loader && field_loader == frame.defining_loader &&
                    field_loader == dex_native_loader_.asObject() &&
                    initialized_system_classes_.count(dex_bundle_.findClass(class_name))) {
                    // Map references survive rehashes. Reads must still observe every subsequent write.
                    cached = {field, &slot};
                }
                frame.setReg(insn.a, normalizeValue(type, slot));
                break;
            }

            case OP_SPUT:
            case OP_SPUT_WIDE:
            case OP_SPUT_OBJECT:
            case OP_SPUT_BOOLEAN:
            case OP_SPUT_BYTE:
            case OP_SPUT_CHAR:
            case OP_SPUT_SHORT: {
                std::string class_name = dex.getFieldClassName(insn.index);
                const std::string name = dex.getFieldName(insn.index);
                const std::string type = dex.getFieldType(insn.index);
                class_name = staticFieldOwner(class_name, name, type);

                auto* field_loader = loaderForClassName(class_name, frame.defining_loader);
                if (state.exception_pending) continue;
                if (field_loader == nullptr) field_loader = frame.defining_loader;
                ensureClassInitialized(class_name, field_loader);
                if (state.exception_pending) continue;
                staticField(class_name, name, field_loader) = frame.reg(insn.a);
                break;
            }

            // ---------------- 方法调用 ----------------
            case OP_CONST_METHOD_HANDLE: {
                const Value handle = makeMethodHandle(dex, insn.index);
                if (handle.isNull()) {
                    dynamicError(frame, insn, "Invalid method-handle index");
                    return Value();
                }
                frame.setReg(insn.a, handle);
                break;
            }

            case OP_CONST_METHOD_TYPE: {
                MethodPrototype prototype;
                if (!dex.getPrototype(insn.index, prototype)) {
                    dynamicError(frame, insn, "Invalid method-type index");
                    return Value();
                }
                frame.setReg(insn.a, makeMethodType(std::move(prototype)));
                break;
            }

            case OP_INVOKE_CUSTOM:
            case OP_INVOKE_CUSTOM_RANGE:
            case OP_INVOKE_POLYMORPHIC:
            case OP_INVOKE_POLYMORPHIC_RANGE: {
                const bool custom = insn.opcode == OP_INVOKE_CUSTOM || insn.opcode == OP_INVOKE_CUSTOM_RANGE;
                Value result = custom ? invokeCustom(insn, frame) : invokePolymorphic(insn, frame);
                if (state.exception_pending) continue;
                if (hasError()) return Value();
                frame.result = std::move(result);
                frame.has_result = true;
                break;
            }

            case OP_INVOKE_VIRTUAL:
            case OP_INVOKE_VIRTUAL_RANGE: {
                Value result = invokeAt(insn, InvokeKind::Virtual, frame);
                if (state.exception_pending) continue;
                frame.result = result;
                frame.has_result = true;
                break;
            }

            case OP_INVOKE_INTERFACE:
            case OP_INVOKE_INTERFACE_RANGE: {
                Value result = invokeAt(insn, InvokeKind::Interface, frame);
                if (state.exception_pending) continue;
                frame.result = result;
                frame.has_result = true;
                break;
            }

            case OP_INVOKE_SUPER:
            case OP_INVOKE_SUPER_RANGE: {
                Value result = invokeAt(insn, InvokeKind::Super, frame);
                if (state.exception_pending) continue;
                frame.result = result;
                frame.has_result = true;
                break;
            }

            case OP_INVOKE_DIRECT:
            case OP_INVOKE_DIRECT_RANGE: {
                Value result = invokeAt(insn, InvokeKind::Direct, frame);
                if (state.exception_pending) continue;
                frame.result = result;
                frame.has_result = true;
                break;
            }

            case OP_INVOKE_STATIC:
            case OP_INVOKE_STATIC_RANGE: {
                Value result = invokeAt(insn, InvokeKind::Static, frame);
                if (state.exception_pending) continue;
                frame.result = result;
                frame.has_result = true;
                break;
            }

            // ---------------- 一元运算与类型转换 ----------------
            case OP_NEG_INT:
                frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(
                                        0u - static_cast<uint32_t>(frame.reg(insn.b).asInt()))));
                break;
            case OP_NOT_INT:
                frame.setReg(insn.a, Value::makeInt(~frame.reg(insn.b).asInt()));
                break;
            case OP_NEG_LONG:
                frame.setReg(insn.a, Value::makeLong(
                                        static_cast<int64_t>(0ull - static_cast<uint64_t>(
                                                                         frame.reg(insn.b).asLong()))));
                break;
            case OP_NOT_LONG:
                frame.setReg(insn.a, Value::makeLong(~frame.reg(insn.b).asLong()));
                break;
            case OP_NEG_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(-dexFloat(frame.reg(insn.b))));
                break;
            case OP_NEG_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(-dexDouble(frame.reg(insn.b))));
                break;

            case OP_INT_TO_LONG:
                frame.setReg(insn.a, Value::makeLong(frame.reg(insn.b).asInt()));
                break;
            case OP_INT_TO_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(static_cast<float>(frame.reg(insn.b).asInt())));
                break;
            case OP_INT_TO_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(frame.reg(insn.b).asInt()));
                break;
            case OP_LONG_TO_INT:
                frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(frame.reg(insn.b).asLong())));
                break;
            case OP_LONG_TO_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(static_cast<float>(frame.reg(insn.b).asLong())));
                break;
            case OP_LONG_TO_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(static_cast<double>(frame.reg(insn.b).asLong())));
                break;
            case OP_FLOAT_TO_INT:
                frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(dexFloat(frame.reg(insn.b)))));
                break;
            case OP_FLOAT_TO_LONG:
                frame.setReg(insn.a, Value::makeLong(static_cast<int64_t>(dexFloat(frame.reg(insn.b)))));
                break;
            case OP_FLOAT_TO_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(dexFloat(frame.reg(insn.b))));
                break;
            case OP_DOUBLE_TO_INT:
                frame.setReg(insn.a, Value::makeInt(static_cast<int32_t>(dexDouble(frame.reg(insn.b)))));
                break;
            case OP_DOUBLE_TO_LONG:
                frame.setReg(insn.a, Value::makeLong(static_cast<int64_t>(dexDouble(frame.reg(insn.b)))));
                break;
            case OP_DOUBLE_TO_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(static_cast<float>(dexDouble(frame.reg(insn.b)))));
                break;
            case OP_INT_TO_BYTE:
                frame.setReg(insn.a, Value::makeInt(static_cast<int8_t>(frame.reg(insn.b).asInt())));
                break;
            case OP_INT_TO_CHAR: {
                Value value = Value(ValueType::CHAR);
                value.data.c = static_cast<uint16_t>(frame.reg(insn.b).asInt());
                frame.setReg(insn.a, value);
                break;
            }
            case OP_INT_TO_SHORT:
                frame.setReg(insn.a, Value::makeInt(static_cast<int16_t>(frame.reg(insn.b).asInt())));
                break;

            // ---------------- 二元运算（23x） ----------------
            case OP_ADD_INT: TVB_INT_BIN(x__ + y__); break;
            case OP_SUB_INT: TVB_INT_BIN(x__ - y__); break;
            case OP_MUL_INT: TVB_INT_BIN(x__ * y__); break;

            case OP_DIV_INT:
            case OP_REM_INT: {
                const int32_t x = frame.reg(insn.b).asInt();
                const int32_t y = frame.reg(insn.c).asInt();
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeInt(insn.opcode == OP_DIV_INT ? x / y : x % y));
                break;
            }

            case OP_AND_INT: TVB_INT_BIN(x__ & y__); break;
            case OP_OR_INT:  TVB_INT_BIN(x__ | y__); break;
            case OP_XOR_INT: TVB_INT_BIN(x__ ^ y__); break;
            case OP_SHL_INT: TVB_INT_BIN(x__ << (y__ & 31)); break;
            case OP_SHR_INT: TVB_INT_BIN(x__ >> (y__ & 31)); break;
            case OP_USHR_INT:
                TVB_INT_BIN(static_cast<int32_t>(static_cast<uint32_t>(x__) >> (y__ & 31)));
                break;

            case OP_ADD_LONG: TVB_LONG_BIN(x__ + y__); break;
            case OP_SUB_LONG: TVB_LONG_BIN(x__ - y__); break;
            case OP_MUL_LONG: TVB_LONG_BIN(x__ * y__); break;

            case OP_DIV_LONG:
            case OP_REM_LONG: {
                const int64_t x = frame.reg(insn.b).asLong();
                const int64_t y = frame.reg(insn.c).asLong();
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "长整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeLong(insn.opcode == OP_DIV_LONG ? x / y : x % y));
                break;
            }

            case OP_AND_LONG: TVB_LONG_BIN(x__ & y__); break;
            case OP_OR_LONG:  TVB_LONG_BIN(x__ | y__); break;
            case OP_XOR_LONG: TVB_LONG_BIN(x__ ^ y__); break;
            case OP_SHL_LONG:
                frame.setReg(insn.a, Value::makeLong(frame.reg(insn.b).asLong()
                                                     << (frame.reg(insn.c).asInt() & 63)));
                break;
            case OP_SHR_LONG:
                frame.setReg(insn.a, Value::makeLong(frame.reg(insn.b).asLong()
                                                     >> (frame.reg(insn.c).asInt() & 63)));
                break;
            case OP_USHR_LONG:
                frame.setReg(insn.a,
                             Value::makeLong(static_cast<int64_t>(
                                 static_cast<uint64_t>(frame.reg(insn.b).asLong()) >>
                                 (frame.reg(insn.c).asInt() & 63))));
                break;

            case OP_ADD_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.b)) +
                                                     dexFloat(frame.reg(insn.c))));
                break;
            case OP_SUB_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.b)) -
                                                     dexFloat(frame.reg(insn.c))));
                break;
            case OP_MUL_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.b)) *
                                                     dexFloat(frame.reg(insn.c))));
                break;
            case OP_DIV_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.b)) /
                                                     dexFloat(frame.reg(insn.c))));
                break;
            case OP_REM_FLOAT:
                frame.setReg(insn.a, Value::makeFloat(std::fmod(dexFloat(frame.reg(insn.b)),
                                                                dexFloat(frame.reg(insn.c)))));
                break;

            case OP_ADD_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.b)) +
                                                      dexDouble(frame.reg(insn.c))));
                break;
            case OP_SUB_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.b)) -
                                                      dexDouble(frame.reg(insn.c))));
                break;
            case OP_MUL_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.b)) *
                                                      dexDouble(frame.reg(insn.c))));
                break;
            case OP_DIV_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.b)) /
                                                      dexDouble(frame.reg(insn.c))));
                break;
            case OP_REM_DOUBLE:
                frame.setReg(insn.a, Value::makeDouble(std::fmod(dexDouble(frame.reg(insn.b)),
                                                                dexDouble(frame.reg(insn.c)))));
                break;

            // ---------------- 二元运算（2addr） ----------------
            case OP_ADD_INT_2ADDR: TVB_INT_BIN2(x__ + y__); break;
            case OP_SUB_INT_2ADDR: TVB_INT_BIN2(x__ - y__); break;
            case OP_MUL_INT_2ADDR: TVB_INT_BIN2(x__ * y__); break;

            case OP_DIV_INT_2ADDR:
            case OP_REM_INT_2ADDR: {
                const int32_t x = frame.reg(insn.a).asInt();
                const int32_t y = frame.reg(insn.b).asInt();
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeInt(
                                        insn.opcode == OP_DIV_INT_2ADDR ? x / y : x % y));
                break;
            }

            case OP_AND_INT_2ADDR: TVB_INT_BIN2(x__ & y__); break;
            case OP_OR_INT_2ADDR:  TVB_INT_BIN2(x__ | y__); break;
            case OP_XOR_INT_2ADDR: TVB_INT_BIN2(x__ ^ y__); break;
            case OP_SHL_INT_2ADDR: TVB_INT_BIN2(x__ << (y__ & 31)); break;
            case OP_SHR_INT_2ADDR: TVB_INT_BIN2(x__ >> (y__ & 31)); break;
            case OP_USHR_INT_2ADDR:
                TVB_INT_BIN2(static_cast<int32_t>(static_cast<uint32_t>(x__) >> (y__ & 31)));
                break;

            case OP_ADD_LONG_2ADDR: TVB_LONG_BIN2(x__ + y__); break;
            case OP_SUB_LONG_2ADDR: TVB_LONG_BIN2(x__ - y__); break;
            case OP_MUL_LONG_2ADDR: TVB_LONG_BIN2(x__ * y__); break;

            case OP_DIV_LONG_2ADDR:
            case OP_REM_LONG_2ADDR: {
                const int64_t x = frame.reg(insn.a).asLong();
                const int64_t y = frame.reg(insn.b).asLong();
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "长整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeLong(
                                        insn.opcode == OP_DIV_LONG_2ADDR ? x / y : x % y));
                break;
            }

            case OP_AND_LONG_2ADDR: TVB_LONG_BIN2(x__ & y__); break;
            case OP_OR_LONG_2ADDR:  TVB_LONG_BIN2(x__ | y__); break;
            case OP_XOR_LONG_2ADDR: TVB_LONG_BIN2(x__ ^ y__); break;
            case OP_SHL_LONG_2ADDR: TVB_LONG_BIN2(x__ << (y__ & 63)); break;
            case OP_SHR_LONG_2ADDR: TVB_LONG_BIN2(x__ >> (y__ & 63)); break;
            case OP_USHR_LONG_2ADDR:
                TVB_LONG_BIN2(static_cast<int64_t>(static_cast<uint64_t>(x__) >> (y__ & 63)));
                break;

            case OP_ADD_FLOAT_2ADDR:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.a)) +
                                                     dexFloat(frame.reg(insn.b))));
                break;
            case OP_SUB_FLOAT_2ADDR:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.a)) -
                                                     dexFloat(frame.reg(insn.b))));
                break;
            case OP_MUL_FLOAT_2ADDR:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.a)) *
                                                     dexFloat(frame.reg(insn.b))));
                break;
            case OP_DIV_FLOAT_2ADDR:
                frame.setReg(insn.a, Value::makeFloat(dexFloat(frame.reg(insn.a)) /
                                                     dexFloat(frame.reg(insn.b))));
                break;
            case OP_REM_FLOAT_2ADDR:
                frame.setReg(insn.a, Value::makeFloat(std::fmod(dexFloat(frame.reg(insn.a)),
                                                                dexFloat(frame.reg(insn.b)))));
                break;

            case OP_ADD_DOUBLE_2ADDR:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.a)) +
                                                      dexDouble(frame.reg(insn.b))));
                break;
            case OP_SUB_DOUBLE_2ADDR:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.a)) -
                                                      dexDouble(frame.reg(insn.b))));
                break;
            case OP_MUL_DOUBLE_2ADDR:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.a)) *
                                                      dexDouble(frame.reg(insn.b))));
                break;
            case OP_DIV_DOUBLE_2ADDR:
                frame.setReg(insn.a, Value::makeDouble(dexDouble(frame.reg(insn.a)) /
                                                      dexDouble(frame.reg(insn.b))));
                break;
            case OP_REM_DOUBLE_2ADDR:
                frame.setReg(insn.a, Value::makeDouble(std::fmod(dexDouble(frame.reg(insn.a)),
                                                                dexDouble(frame.reg(insn.b)))));
                break;

            // ---------------- 字面量运算 ----------------
            case OP_ADD_INT_LIT16:
            case OP_MUL_INT_LIT16:
            case OP_AND_INT_LIT16:
            case OP_OR_INT_LIT16:
            case OP_XOR_INT_LIT16: {
                const int32_t x = frame.reg(insn.b).asInt();
                const int32_t value = insn.literal;
                int32_t result = 0;
                switch (insn.opcode) {
                    case OP_ADD_INT_LIT16: result = x + value; break;
                    case OP_MUL_INT_LIT16: result = x * value; break;
                    case OP_AND_INT_LIT16: result = x & value; break;
                    case OP_OR_INT_LIT16:  result = x | value; break;
                    default:              result = x ^ value; break;
                }
                frame.setReg(insn.a, Value::makeInt(result));
                break;
            }

            case OP_RSUB_INT:
                frame.setReg(insn.a, Value::makeInt(insn.literal - frame.reg(insn.b).asInt()));
                break;

            case OP_DIV_INT_LIT16:
            case OP_REM_INT_LIT16: {
                const int32_t x = frame.reg(insn.b).asInt();
                const int32_t y = insn.literal;
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeInt(insn.opcode == OP_DIV_INT_LIT16 ? x / y
                                                                                   : x % y));
                break;
            }

            case OP_ADD_INT_LIT8:
            case OP_MUL_INT_LIT8:
            case OP_AND_INT_LIT8:
            case OP_OR_INT_LIT8:
            case OP_XOR_INT_LIT8: {
                const int32_t x = frame.reg(insn.b).asInt();
                const int32_t value = insn.literal;
                int32_t result = 0;
                switch (insn.opcode) {
                    case OP_ADD_INT_LIT8: result = x + value; break;
                    case OP_MUL_INT_LIT8: result = x * value; break;
                    case OP_AND_INT_LIT8: result = x & value; break;
                    case OP_OR_INT_LIT8:  result = x | value; break;
                    default:              result = x ^ value; break;
                }
                frame.setReg(insn.a, Value::makeInt(result));
                break;
            }

            case OP_RSUB_INT_LIT8:
                frame.setReg(insn.a, Value::makeInt(insn.literal - frame.reg(insn.b).asInt()));
                break;

            case OP_DIV_INT_LIT8:
            case OP_REM_INT_LIT8: {
                const int32_t x = frame.reg(insn.b).asInt();
                const int32_t y = insn.literal;
                if (y == 0) {
                    raise("Ljava/lang/ArithmeticException;", "整数除零");
                    continue;
                }
                frame.setReg(insn.a, Value::makeInt(insn.opcode == OP_DIV_INT_LIT8 ? x / y : x % y));
                break;
            }

            case OP_SHL_INT_LIT8:
                frame.setReg(insn.a, Value::makeInt(frame.reg(insn.b).asInt()
                                                    << (insn.literal & 31)));
                break;
            case OP_SHR_INT_LIT8:
                frame.setReg(insn.a, Value::makeInt(frame.reg(insn.b).asInt()
                                                    >> (insn.literal & 31)));
                break;
            case OP_USHR_INT_LIT8:
                frame.setReg(insn.a,
                             Value::makeInt(static_cast<int32_t>(
                                 static_cast<uint32_t>(frame.reg(insn.b).asInt()) >>
                                 (insn.literal & 31))));
                break;

            default:
                setError(dex_bundle_.entryName(dex) + "：未实现的指令：" +
                         InstructionDecoder::opcodeName(insn.opcode) + " @ " +
                         std::to_string(insn.pc) + "（" + frame.method->class_name + "->" +
                         frame.method->name + frame.method->descriptor + "）");
                return Value();
        }
    }
}

#undef TVB_INT_BIN
#undef TVB_LONG_BIN
#undef TVB_INT_BIN2
#undef TVB_LONG_BIN2

// ============================================================================
// 异常处理
// ============================================================================

void BytecodeInterpreter::reportUncaughtException() {
    const auto& exception = execution().pending_exception;
    std::string message = "未捕获 Java 异常：" + classNameOf(exception);
    if (const auto* object = asJavaObject(exception)) {
        const auto detail = object->getField("detailMessage");
        if (detail.type == ValueType::STRING && !detail.isNull() && !detail.asString().empty()) {
            message += ": " + detail.asString();
        }
        // Keep the original failure type across calls without logging private cause messages.
        for (int depth = 0; depth < 4 && object &&
             (object->class_name == "Ljava/lang/NoClassDefFoundError;" ||
              object->class_name == "Ljava/lang/ExceptionInInitializerError;"); ++depth) {
            object = asJavaObject(object->getField("cause"));
            if (object) message += " caused by " + object->class_name;
        }
    }
    setError(message);
    clearPendingException();
}

bool BytecodeInterpreter::exceptionMatches(const Value& exception,
                                           const std::string& catch_type,
                                           JavaObject* defining_loader) {
    if (catch_type.empty()) return true;
    const std::string exception_class = classNameOf(exception);
    if (dex_bundle_.findClass(exception_class) == nullptr &&
        dex_bundle_.findClass(catch_type) == nullptr &&
        dex_bundle_.isAssignable(exception_class, catch_type)) {
        return true;
    }
    const Value pending_exception = execution().pending_exception;
    const bool had_pending_exception = execution().exception_pending;
    execution().pending_exception = Value();
    execution().exception_pending = false;
    const bool matches = dynamicInstanceOf(exception, catch_type, defining_loader);
    execution().pending_exception = pending_exception;
    execution().exception_pending = had_pending_exception;
    if (matches) return true;
    const auto* exception_object = asJavaObject(exception);
    if (exception_object != nullptr && exception_object->defining_loader != nullptr &&
        dex_bundle_.findClass(exception_class) != nullptr && dex_bundle_.findClass(catch_type) != nullptr &&
        dex_bundle_.isAssignable(exception_class, catch_type)) {
        const Value current_exception = execution().pending_exception;
        const bool current_exception_pending = execution().exception_pending;
        execution().pending_exception = Value();
        execution().exception_pending = false;
        auto* catch_loader = loaderForClassName(catch_type, defining_loader);
        const bool loader_resolution_failed = execution().exception_pending;
        execution().pending_exception = current_exception;
        execution().exception_pending = current_exception_pending;
        if (!loader_resolution_failed && catch_loader == exception_object->defining_loader) return true;
    }
    TVBOX_LOGD(kLogTag,
               "exception type mismatch: actual=%s catch=%s defining_loader=%p actual_loader=%p",
               exception_class.c_str(), catch_type.c_str(), static_cast<void*>(defining_loader),
               static_cast<void*>(exception_object != nullptr ? exception_object->defining_loader : nullptr));
    if (exception_class == "Ljava/io/FileNotFoundException;" &&
        catch_type == "Ljava/io/IOException;") return true;

    // Preserve the fallback for platform exceptions with incomplete type metadata.
    // Error and its subclasses must skip catch(Exception).
    if (catch_type == "Ljava/lang/Object;" || catch_type == "Ljava/lang/Throwable;" ||
        (catch_type == "Ljava/lang/Exception;" &&
         !dex_bundle_.isAssignable(exception_class, "Ljava/lang/Error;"))) {
        return true;
    }
    return false;
}

bool BytecodeInterpreter::handleException(CallFrame& frame) {
    uint32_t handler_pc = 0;
    const uint32_t throw_pc = frame.pc == 0 ? 0 : frame.pc - 1;
    auto matches = [&](const std::string& type) {
        return exceptionMatches(execution().pending_exception, type, frame.defining_loader);
    };
    if (!findCatchHandler(frame, throw_pc, handler_pc, matches)) {
        return false;
    }

    const auto* exception = asJavaObject(execution().pending_exception);
    if (exception != nullptr) {
        const Value detail = exception->getField("detailMessage");
        const std::string message = detail.type == ValueType::STRING && !detail.isNull()
            ? safeExceptionDetail(detail.asString()) : std::string();
        TVBOX_LOGD(kLogTag, "%s: %s->%s caught %s at %u detail=%s", dex_bundle_.entryName(*frame.dex).c_str(),
                   frame.method->class_name.c_str(), frame.method->name.c_str(),
                   exception->class_name.c_str(), throw_pc, message.empty() ? "-" : message.c_str());
        const uint32_t first_candidate = throw_pc > 4 ? throw_pc - 4 : 0;
        for (uint32_t candidate = first_candidate; candidate <= throw_pc; ++candidate) {
            DecodedInstruction fault;
            if (!InstructionDecoder::decode(frame.code.insns, frame.code.insns_size, candidate, fault) ||
                fault.pc + fault.width != throw_pc + 1 || !InstructionDecoder::isInvoke(fault.opcode)) continue;
            const MethodInfo* target = frame.dex->getMethod(fault.index);
            if (target != nullptr) {
                TVBOX_LOGD(kLogTag, "caught DEX invoke %s->%s%s at %u",
                           target->class_name.c_str(), target->name.c_str(), target->descriptor.c_str(), throw_pc);
            }
            break;
        }
    }
    frame.exception = execution().pending_exception;
    frame.has_exception = true;

    execution().exception_pending = false;
    execution().pending_exception = Value();
    frame.pc = handler_pc;
    return true;
}

// ============================================================================
// 辅助
// ============================================================================

const std::string& BytecodeInterpreter::classNameOf(const Value& value) const {
    static const std::string string_class = "Ljava/lang/String;";
    static const std::string empty;
    switch (value.type) {
        case ValueType::STRING:
            return string_class;
        case ValueType::OBJECT:
        case ValueType::ARRAY: {
            auto* object = static_cast<JavaObject*>(value.asObject());
            return object != nullptr ? object->class_name : empty;
        }
        default:
            return empty;
    }
}

JavaObject* BytecodeInterpreter::asJavaObject(const Value& value) const {
    if (value.type != ValueType::OBJECT && value.type != ValueType::ARRAY) {
        return nullptr;
    }
    return static_cast<JavaObject*>(value.asObject());
}

Value BytecodeInterpreter::internString(const Value& value) {
    if (!value.referenceIdentity()) {
        throwException("Ljava/lang/NullPointerException;", "String.intern");
        return {};
    }
    if (value.type == ValueType::STRING) return interned_strings_.try_emplace(value.stringValue(), value).first->second;
    return interned_strings_.try_emplace(value.asString(), value).first->second;
}

Value BytecodeInterpreter::classObject(const std::string& descriptor) {
    return classObjectFromLoader(descriptor, currentClassLoader());
}

Value BytecodeInterpreter::classObjectFromLoader(const std::string& descriptor,
                                                 JavaObject* initiating_loader) {
    const bool is_array = !descriptor.empty() && descriptor.front() == '[';
    const auto component_offset = is_array ? descriptor.find_first_not_of('[') : 0;
    const auto component = is_array && component_offset != std::string::npos
        ? descriptor.substr(component_offset) : descriptor;
    if (dex_bundle_.findClass(component) != nullptr) {
        auto* defining_loader = loaderForClassName(component, initiating_loader);
        if (execution().exception_pending) return Value();
        if (defining_loader == nullptr && !execution().exception_pending) {
            defining_loader = initiating_loader;
        }
        return classObjectForLoader(descriptor, Value::makeObject(defining_loader));
    }

    const auto old = bootstrap_class_objects_.find(descriptor);
    if (old != bootstrap_class_objects_.end()) return old->second;
    auto* object = newObject("Ljava/lang/Class;");
    if (!object) return Value::makeObject(nullptr);
    object->setField("name", Value::makeString(descriptor));
    const auto value = Value::makeObject(object);
    bootstrap_class_objects_.emplace(descriptor, value);
    return value;
}

Value BytecodeInterpreter::classObjectForLoader(const std::string& descriptor, const Value& loader) {
    auto* loader_object = asJavaObject(loader);
    Value defining_loader = loader;
    if (loader_object == nullptr) {
        if (dex_bundle_.findClass(descriptor) == nullptr) return classObject(descriptor);
        defining_loader = systemClassLoader();
        loader_object = asJavaObject(defining_loader);
    }

    auto& loader_classes = class_objects_[loader_object];
    const auto old = loader_classes.find(descriptor);
    if (old != loader_classes.end()) return old->second;

    auto* object = newObject("Ljava/lang/Class;");
    if (object == nullptr) return Value::makeObject(nullptr);
    object->setField("name", Value::makeString(descriptor));
    object->setField("classLoader", defining_loader);
    const auto value = Value::makeObject(object);
    loader_classes.emplace(descriptor, value);
    TVBOX_LOGD(kLogTag, "define %s with loader=%p", descriptor.c_str(),
               static_cast<void*>(loader_object));

    if (descriptor.size() >= 2 && descriptor.front() == 'L' && descriptor.back() == ';') {
        std::string binary_name = descriptor.substr(1, descriptor.size() - 2);
        std::replace(binary_name.begin(), binary_name.end(), '/', '.');
        loaded_classes_[loader_object][binary_name] = value;
    }
    return value;
}

Value BytecodeInterpreter::classObject(const std::string& descriptor, JavaObject* defining_loader) {
    const bool is_array = !descriptor.empty() && descriptor.front() == '[';
    const auto component_offset = is_array ? descriptor.find_first_not_of('[') : 0;
    const auto component = is_array && component_offset != std::string::npos
        ? descriptor.substr(component_offset) : descriptor;
    if (dex_bundle_.findClass(component) == nullptr) return classObject(descriptor);
    return classObjectForLoader(descriptor, Value::makeObject(defining_loader));
}

JavaObject* BytecodeInterpreter::loaderForClassName(const std::string& descriptor,
                                                    JavaObject* initiating_loader) {
    const bool is_array = !descriptor.empty() && descriptor.front() == '[';
    const auto component_offset = is_array ? descriptor.find_first_not_of('[') : 0;
    const std::string array_component = is_array && component_offset != std::string::npos
        ? descriptor.substr(component_offset) : std::string();
    const auto& component = array_component.empty() ? descriptor : array_component;
    if (initiating_loader == nullptr) initiating_loader = currentClassLoader();
    const auto* definition = bundleForDefinition(initiating_loader, component).findClass(component);
    if (definition == nullptr) return nullptr;
    if (initiating_loader == nullptr) return nullptr;
    const bool system = initiating_loader == dex_native_loader_.asObject();
    if (system && !execution().exception_pending &&
        resolved_system_classes_.find(definition) != resolved_system_classes_.end()) return initiating_loader;

    std::string binary_name = component.substr(1, component.size() - 2);
    std::replace(binary_name.begin(), binary_name.end(), '/', '.');
    const auto klass = loadClass(Value::makeObject(initiating_loader), Value::makeString(binary_name), false);
    if (execution().exception_pending || klass.isNull() || klass.type == ValueType::VOID) return nullptr;
    const auto* class_object = asJavaObject(klass);
    auto* loader = loaderForClassObject(class_object);
    if (system && loader == initiating_loader) resolved_system_classes_.insert(definition);
    return loader;
}

JavaObject* BytecodeInterpreter::currentClassLoader() {
    if (const auto* frame = stack().current()) {
        if (frame->defining_loader != nullptr) return frame->defining_loader;
    }
    return asJavaObject(systemClassLoader());
}

const DexBundle& BytecodeInterpreter::bundleForDefinition(JavaObject* loader, const std::string& descriptor) const {
    if (loader && loader != dex_native_loader_.asObject()) {
        if (const auto* child = childLoaderBundle(loader); child && child->findClass(descriptor)) return *child;
    }
    return dex_bundle_;
}

JavaObject* BytecodeInterpreter::loaderForClassObject(const JavaObject* klass) const {
    if (klass == nullptr) return nullptr;
    return asJavaObject(klass->getField("classLoader"));
}

std::string BytecodeInterpreter::classStateKey(const std::string& class_name,
                                               JavaObject* defining_loader) {
    if (defining_loader == nullptr) {
        if (const auto* frame = stack().current()) defining_loader = frame->defining_loader;
    }
    if (defining_loader == nullptr) {
        defining_loader = currentClassLoader();
    }
    if (!bundleForDefinition(defining_loader, class_name).findClass(class_name)) return class_name;
    return std::to_string(reinterpret_cast<uintptr_t>(defining_loader)) + ':' + class_name;
}

Value& BytecodeInterpreter::staticField(const std::string& class_name,
                                        const std::string& field_name,
                                        JavaObject* defining_loader) {
    if (defining_loader == nullptr && dex_bundle_.findClass(class_name) != nullptr) {
        defining_loader = currentClassLoader();
    }
    const std::string key = classStateKey(class_name, defining_loader) + "->" + field_name;
    auto it = static_fields_.find(key);
    if (it == static_fields_.end()) {
        // Android Build belongs to the guest profile, not to the Windows CPU.
        // Share the same array objects across sget, reflection and host snapshots.
        if (class_name == "Landroid/os/Build;" && !dex_bundle_.findClass(class_name)) {
            static const std::unordered_map<std::string, std::string> build_values = {
                {"MANUFACTURER", "fongmi"}, {"BRAND", "fongmi"}, {"MODEL", "xiugou-tv"},
                {"DEVICE", "desktop"}, {"PRODUCT", "fongmi_desktop"}, {"HARDWARE", "desktop"},
                {"FINGERPRINT", "fongmi/desktop/desktop:11/1:user/release-keys"},
                {"ID", "RP1A.200720.009"}, {"CPU_ABI", "arm64-v8a"},
                {"CPU_ABI2", "armeabi-v7a"}, {"BOARD", "desktop"},
                {"DISPLAY", "RP1A.200720.009"}, {"HOST", "desktop"},
                {"TAGS", "release-keys"}, {"TYPE", "user"}, {"USER", "desktop"},
                {"BOOTLOADER", "unknown"}, {"RADIO", "unknown"},
                {"SERIAL", "fongmi-desktop-0001"}
            };
            if (const auto found = build_values.find(field_name); found != build_values.end())
                return static_fields_.emplace(key, Value::makeString(found->second)).first->second;
            const bool all = field_name == "SUPPORTED_ABIS";
            const bool wide = field_name == "SUPPORTED_64_BIT_ABIS";
            if (all || wide || field_name == "SUPPORTED_32_BIT_ABIS") {
                auto* abis = newArray(ValueType::OBJECT, all ? 2 : 1);
                if (abis) {
                    abis->class_name = "[Ljava/lang/String;";
                    abis->set(0, Value::makeString(build_values.at((all || wide) ? "CPU_ABI" : "CPU_ABI2")));
                    if (all) abis->set(1, Value::makeString(build_values.at("CPU_ABI2")));
                    return static_fields_.emplace(key, Value::makeArray(abis)).first->second;
                }
            }
        }
        if (class_name == "Ljava/util/Locale;" && !bundleForDefinition(defining_loader, class_name).findClass(class_name)) {
            // Java's regional aliases share identity across sget and JNI reads.
            if (field_name == "CHINA" || field_name == "PRC")
                return staticField(class_name, "SIMPLIFIED_CHINESE", defining_loader);
            if (field_name == "TAIWAN")
                return staticField(class_name, "TRADITIONAL_CHINESE", defining_loader);
            return static_fields_.emplace(key, localeConstant(*this, field_name)).first->second;
        }
        if (class_name == "Ljava/net/Proxy;" && field_name == "NO_PROXY") {
            const auto direct = staticField("Ljava/net/Proxy$Type;", "DIRECT");
            auto* proxy = newObject(class_name);
            if (proxy) {
                proxy->setField("type", direct);
                proxy->setField("address", Value::makeObject(nullptr));
            }
            return static_fields_.emplace(key, Value::makeObject(proxy)).first->second;
        }
        it = static_fields_.emplace(key, Value()).first;
        if (class_name.rfind("Lcom/google/zxing/", 0) == 0 && !dex_bundle_.findClass(class_name)) {
            it->second = zxingConstant(*this, class_name, field_name);
        } else if (class_name == "Ljava/net/Proxy$Type;" &&
            (field_name == "DIRECT" || field_name == "HTTP" || field_name == "SOCKS")) {
            auto* type = newObject(class_name);
            if (type) {
                type->setField("name", Value::makeString(field_name));
                type->setField("ordinal", Value::makeInt(field_name == "DIRECT" ? 0 : field_name == "HTTP" ? 1 : 2));
                it->second = Value::makeObject(type);
            }
        } else if (class_name == kCatVodSpiderClass && field_name == "empty" && !dex_bundle_.findClass(class_name)) {
            it->second = Value::makeObject(newObject("Lorg/json/JSONObject;"));
        } else if (class_name == "Lorg/json/JSONObject;" && field_name == "NULL") {
            it->second = Value::makeObject(newObject(kJsonNullClass));
        } else if (class_name == "Ljava/math/BigInteger;" &&
            (field_name == "ZERO" || field_name == "ONE" || field_name == "TWO" || field_name == "TEN")) {
            const int64_t number = field_name == "ZERO" ? 0 : field_name == "ONE" ? 1 : field_name == "TWO" ? 2 : 10;
            it->second = callMethod(class_name, "valueOf", "(J)Ljava/math/BigInteger;", {Value::makeLong(number)});
        } else if (class_name == "Ljava/math/BigDecimal;" &&
                   (field_name == "ZERO" || field_name == "ONE" || field_name == "TEN")) {
            const int64_t number = field_name == "ZERO" ? 0 : field_name == "ONE" ? 1 : 10;
            it->second = callMethod(class_name, "valueOf", "(J)Ljava/math/BigDecimal;", {Value::makeLong(number)});
        } else if (class_name == "Ljava/math/RoundingMode;") {
            constexpr std::string_view modes[] = {"UP", "DOWN", "CEILING", "FLOOR", "HALF_UP", "HALF_DOWN",
                                                  "HALF_EVEN", "UNNECESSARY"};
            for (size_t i = 0; i < std::size(modes); ++i) {
                if (modes[i] != field_name) continue;
                auto* mode = newObject(class_name);
                if (mode) {
                    mode->setField("ordinal", Value::makeInt(static_cast<int>(i)));
                    mode->setField("name", Value::makeString(field_name));
                    it->second = Value::makeObject(mode);
                }
                break;
            }
        } else if (class_name == "Lokhttp3/MultipartBody;" &&
                   (field_name == "MIXED" || field_name == "ALTERNATIVE" || field_name == "DIGEST" ||
                    field_name == "PARALLEL" || field_name == "FORM")) {
            auto* media = newObject("Lokhttp3/MediaType;");
            media->setField("text", Value::makeString(field_name == "FORM" ? "multipart/form-data"
                : "multipart/" + str::toLower(field_name)));
            it->second = Value::makeObject(media);
        }
    }
    return it->second;
}

Value BytecodeInterpreter::defaultCharset() {
    // Android always uses UTF-8. Share the interpreter's StandardCharsets.UTF_8 object.
    auto& cached = staticField("Ljava/nio/charset/StandardCharsets;", "UTF_8");
    if (cached.type == ValueType::VOID) {
        auto* charset = newObject("Ljava/nio/charset/Charset;");
        charset->setField("name", Value::makeString("UTF-8"));
        cached = Value::makeObject(charset);
    }
    return cached;
}

Value BytecodeInterpreter::jsonNull() {
    return staticField("Lorg/json/JSONObject;", "NULL");
}

Value BytecodeInterpreter::emptyList() {
    auto& cached = staticField("Ljava/util/Collections;", "EMPTY_LIST");
    if (cached.type == ValueType::VOID) {
        auto* backing = newArray(ValueType::OBJECT, 0);
        auto* list = heap_.create<JavaList>(*backing);
        list->setField("java.util.Collections.readOnly", Value::makeBool(true));
        cached = Value::makeObject(list);
    }
    return cached;
}

Value BytecodeInterpreter::emptyMap() {
    auto& cached = staticField("Ljava/util/Collections;", "EMPTY_MAP");
    if (cached.type == ValueType::VOID) {
        auto* map = newMap();
        map->class_name = "Ljava/util/Collections$EmptyMap;";
        cached = Value::makeObject(map);
    }
    return cached;
}

Value BytecodeInterpreter::systemClassLoader() {
    if (dex_native_loader_.isNull() || dex_native_loader_.type == ValueType::VOID) {
        dex_native_loader_ = Value::makeObject(newObject("Ldalvik/system/DexClassLoader;"));
    }
    return dex_native_loader_;
}

std::vector<Value> BytecodeInterpreter::resourceLoaders(const Value& loader, const std::string& name) {
    auto* root = asJavaObject(systemClassLoader());
    std::vector<JavaObject*> chain;
    std::unordered_set<JavaObject*> visited;
    for (auto* current = asJavaObject(loader); current && visited.insert(current).second;
         current = asJavaObject(current->getField("parent"))) {
        chain.push_back(current);
    }
    std::vector<Value> owners;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const auto* bundle = *it == root ? &dex_bundle_ : childLoaderBundle(*it);
        if (bundle && bundle->hasResource(name)) owners.push_back(Value::makeObject(*it));
    }
    return owners;
}

Value BytecodeInterpreter::openLoaderResource(const Value& loader, const std::string& name, bool local) {
    if (!local) {
        const auto owners = resourceLoaders(loader, name);
        if (owners.empty()) return Value::makeObject(nullptr);
        return openLoaderResource(owners.front(), name, true);
    }
    auto* owner = asJavaObject(loader);
    std::vector<uint8_t> bytes;
    if (!owner || !(owner == asJavaObject(systemClassLoader()) ? dex_bundle_.readResource(name, bytes)
                                                               : readChildLoaderResource(*owner, name, bytes))) {
        return Value::makeObject(nullptr);
    }
    return makeBufferedInputStream(*this, std::string(bytes.begin(), bytes.end()));
}

void BytecodeInterpreter::resolveClass(const Value& klass) {
    const auto* class_object = asJavaObject(klass);
    if (class_object == nullptr || class_object->class_name != "Ljava/lang/Class;") {
        throwException("Ljava/lang/IllegalArgumentException;", "ClassLoader.resolveClass requires Class");
        return;
    }
    std::string root = class_object->getField("name").asString();
    if (root.empty()) {
        throwException("Ljava/lang/LinkageError;", "Class has no runtime name");
        return;
    }
    while (!root.empty() && root.front() == '[') root.erase(root.begin());
    if (root.size() == 1 && std::string("VZBCSIJFD").find(root.front()) != std::string::npos) return;
    if (root.empty() || root.front() != 'L' || root.back() != ';') {
        throwException("Ljava/lang/LinkageError;", "Invalid class descriptor: " + root);
        return;
    }

    std::unordered_set<std::string> resolved;
    std::unordered_set<std::string> active;
    const Value defining_loader = class_object->getField("classLoader");
    std::function<bool(const std::string&)> resolve = [&](const std::string& descriptor) {
        if (resolved.count(descriptor) != 0) return true;
        if (!active.insert(descriptor).second) {
            throwException("Ljava/lang/ClassCircularityError;", descriptor);
            return false;
        }
        const auto* info = dex_bundle_.findClass(descriptor);
        if (info == nullptr) {
            if (descriptor == kCatVodSpiderClass || BuiltinRegistry::instance().isBuiltinClass(descriptor)) {
                active.erase(descriptor);
                resolved.insert(descriptor);
                return true;
            }
            throwException("Ljava/lang/NoClassDefFoundError;", descriptor);
            active.erase(descriptor);
            return false;
        }

        std::string binary_name = descriptor.substr(1, descriptor.size() - 2);
        std::replace(binary_name.begin(), binary_name.end(), '/', '.');
        const auto loaded = loadClass(defining_loader, Value::makeString(binary_name), false);
        if (execution().exception_pending || loaded.isNull() || loaded.type == ValueType::VOID) {
            const auto error_class = classNameOf(execution().pending_exception);
            if (error_class == "Ljava/lang/ClassNotFoundException;" ||
                dex_bundle_.isAssignable(error_class, "Ljava/lang/ClassNotFoundException;")) {
                execution().pending_exception = Value();
                execution().exception_pending = false;
                throwException("Ljava/lang/NoClassDefFoundError;", descriptor);
            }
            active.erase(descriptor);
            return false;
        }
        if (asJavaObject(loaded) == nullptr) {
            active.erase(descriptor);
            throwException("Ljava/lang/LinkageError;", "loadClass returned a non-Class value: " + descriptor);
            return false;
        }
        if ((!info->super_name.empty() && !resolve(info->super_name)) ||
            std::any_of(info->interfaces.begin(), info->interfaces.end(),
                        [&](const std::string& interface_name) { return !resolve(interface_name); })) {
            active.erase(descriptor);
            return false;
        }
        active.erase(descriptor);
        resolved.insert(descriptor);
        return true;
    };
    resolve(root);
}

Value BytecodeInterpreter::findLoadedClass(const Value& loader, const Value& name) {
    if (loader.isNull() || loader.type == ValueType::VOID) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.findLoadedClass receiver");
        return Value();
    }
    if (name.isNull() || name.type == ValueType::VOID ||
        (name.type == ValueType::INT && name.asInt() == 0)) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.findLoadedClass name");
        return Value();
    }
    auto* loader_object = asJavaObject(loader);
    if (loader_object == nullptr) return Value::makeObject(nullptr);
    const auto found_loader = loaded_classes_.find(loader_object);
    if (found_loader == loaded_classes_.end()) return Value::makeObject(nullptr);
    const auto name_text = javaStringOf(name);
    const auto found_class = found_loader->second.find(name_text);
    return found_class == found_loader->second.end() ? Value::makeObject(nullptr) : found_class->second;
}

Value BytecodeInterpreter::findClass(const Value& loader, const Value& name_value) {
    if (loader.isNull() || loader.type == ValueType::VOID ||
        (loader.type == ValueType::INT && loader.asInt() == 0)) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.findClass receiver");
        return Value();
    }
    if (name_value.isNull() || name_value.type == ValueType::VOID ||
        (name_value.type == ValueType::INT && name_value.asInt() == 0)) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.findClass name");
        return Value();
    }
    const auto name = javaStringOf(name_value);
    if (!isBinaryClassName(name)) {
        throwException("Ljava/lang/ClassNotFoundException;", name);
        return Value();
    }
    std::string descriptor = "L" + name + ";";
    std::replace(descriptor.begin(), descriptor.end(), '.', '/');
    const auto* child = childLoaderBundle(asJavaObject(loader));
    if ((child ? child->findClass(descriptor) : dex_bundle_.findClass(descriptor)) == nullptr) {
        throwException("Ljava/lang/ClassNotFoundException;", name);
        return Value();
    }

    return classObjectForLoader(descriptor, loader);
}

Value BytecodeInterpreter::loadClass(const Value& loader, const Value& name_value, bool resolve) {
    if (loader.isNull() || loader.type == ValueType::VOID ||
        (loader.type == ValueType::INT && loader.asInt() == 0)) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.loadClass receiver");
        return Value();
    }
    if (name_value.isNull() || name_value.type == ValueType::VOID ||
        (name_value.type == ValueType::INT && name_value.asInt() == 0)) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.loadClass name");
        return Value();
    }
    const std::string name = javaStringOf(name_value);
    if (!isBinaryClassName(name)) {
        if (name.find('/') != std::string::npos) {
            throwException("Ljava/lang/NoClassDefFoundError;", "IllegalName: " + name);
        } else {
            throwException("Ljava/lang/ClassNotFoundException;", name);
        }
        return Value();
    }

    const auto resolve_if_requested = [&](const Value& klass) {
        if (!resolve) return true;
        invokeByName("Ljava/lang/ClassLoader;", "resolveClass", "(Ljava/lang/Class;)V",
                     {loader, klass});
        return !execution().exception_pending;
    };

    auto cached = findLoadedClass(loader, name_value);
    if (execution().exception_pending) return Value();
    if (!cached.isNull() && cached.type != ValueType::VOID) {
        return resolve_if_requested(cached) ? cached : Value();
    }

    auto* loader_object = asJavaObject(loader);
    if (loader_object == nullptr) {
        throwException("Ljava/lang/NullPointerException;", "ClassLoader.loadClass receiver");
        return Value();
    }
    const Value parent = loader_object->getField("parent");
    if (!parent.isNull() && parent.type != ValueType::VOID && parent.asObject() != loader.asObject()) {
        const auto parent_override = dex_bundle_.findMethod(
            classNameOf(parent), "loadClass", "(Ljava/lang/String;Z)Ljava/lang/Class;");
        const auto delegated = parent_override && parent_override.method->hasCode()
            ? invoke(parent_override, {parent, name_value, Value::makeBool(false)})
            : loadClass(parent, name_value, false);
        if (!execution().exception_pending && !delegated.isNull() && delegated.type != ValueType::VOID) {
            return resolve_if_requested(delegated) ? delegated : Value();
        }
        if (execution().exception_pending) {
            const auto exception_class = classNameOf(execution().pending_exception);
            if (exception_class != "Ljava/lang/ClassNotFoundException;" &&
                !dex_bundle_.isAssignable(exception_class, "Ljava/lang/ClassNotFoundException;")) {
                return Value();
            }
            execution().pending_exception = Value();
            execution().exception_pending = false;
        }
    }

    std::string descriptor = "L" + name + ";";
    std::replace(descriptor.begin(), descriptor.end(), '.', '/');
    if (dex_bundle_.findClass(descriptor) == nullptr &&
        (descriptor == kCatVodSpiderClass || BuiltinRegistry::instance().isBuiltinClass(descriptor))) {
        const auto parent_class = classObject(descriptor);
        return resolve_if_requested(parent_class) ? parent_class : Value();
    }

    const auto find_implementation = dex_bundle_.findMethod(
        classNameOf(loader), "findClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    Value result = find_implementation && find_implementation.method->hasCode()
        ? invoke(find_implementation, {loader, name_value})
        : Value();
    const std::string loader_class = classNameOf(loader);
    const bool dex_loader = loader_class == "Ldalvik/system/DexClassLoader;" ||
        dex_bundle_.isAssignable(loader_class, "Ldalvik/system/DexClassLoader;");
    if ((!find_implementation || !find_implementation.method->hasCode()) && dex_loader) {
        result = findClass(loader, name_value);
    }
    if (execution().exception_pending) return Value();
    if (result.isNull() || result.type == ValueType::VOID) {
        throwException("Ljava/lang/ClassNotFoundException;", name);
        return Value();
    }
    loaded_classes_[loader_object][name] = result;
    return resolve_if_requested(result) ? result : Value();
}

void BytecodeInterpreter::ensureClassInitialized(const std::string& class_name,
                                                 JavaObject* defining_loader) {
    ExecutionScope scope(*this);
    if (class_name.empty()) return;
    if (!defining_loader) defining_loader = currentClassLoader();
    const auto* definition = bundleForDefinition(defining_loader, class_name).findClass(class_name);
    if (definition != nullptr && defining_loader != nullptr) {
        if (defining_loader == dex_native_loader_.asObject() && initialized_system_classes_.count(definition)) return;
        auto* resolved_loader = loaderForClassName(class_name, defining_loader);
        if (execution().exception_pending) return;
        if (resolved_loader != nullptr) defining_loader = resolved_loader;
    }
    const auto key = classStateKey(class_name, defining_loader);
    if (initialized_classes_.find(key) != initialized_classes_.end()) return;
    auto& state = execution();
    const bool host_entry = state.stack.empty() && !state.initialization_depth;
    if (auto failed = failed_initializations_.find(key); failed != failed_initializations_.end()) {
        throwException("Ljava/lang/NoClassDefFoundError;", "Could not initialize class " + class_name);
        if (auto* error = asJavaObject(state.pending_exception)) error->setField("cause", failed->second);
        if (host_entry) reportUncaughtException();
        return;
    }
    const auto& defining_bundle = bundleForDefinition(defining_loader, class_name);
    const DexFile* dex = defining_bundle.findDex(class_name);
    const ClassInfo* cls = dex ? dex->findClass(class_name) : nullptr;
    if (!cls) {
        initialized_classes_.insert(key);
        return;
    }
    if (!initializing_classes_.insert(key).second) return;
    struct Initialization {
        size_t& depth;
        std::unordered_set<std::string>& active;
        const std::string& key;
        ~Initialization() { active.erase(key); --depth; }
    } initialization{state.initialization_depth, initializing_classes_, key};
    ++state.initialization_depth;

    if (!cls->isInterface()) ensureClassInitialized(cls->super_name, defining_loader);
    if (!callFailed()) {
        for (const auto& field : dex->staticValues(*cls)) {
            staticField(class_name, field.first, defining_loader) =
                constantValue(*dex, field.second, defining_loader);
            if (callFailed()) break;
        }
    }
    if (!callFailed()) {
        if (auto clinit = defining_bundle.declaredMethod(class_name, "<clinit>", "()V")) {
            invoke(clinit, {}, defining_loader);
            // JLS 12.4.2: wrap only this initializer's non-Error throwables, not a
            // superclass failure. Keep the actual throwable for getException/getCause.
            // Spider.init historically exposes the original exception to its own
            // recovery handlers. Preserve that contract on the calling thread only;
            // failed classes still cannot be accessed again as initialized classes.
            const bool spider_bootstrap = spider_init_scope_ && !application_hook_scope_ &&
                                          worker_interpreter_ != this;
            if (state.exception_pending && !spider_bootstrap &&
                !defining_bundle.isAssignable(classNameOf(state.pending_exception), "Ljava/lang/Error;")) {
                const Value cause = state.pending_exception;
                throwException("Ljava/lang/ExceptionInInitializerError;", "");
                if (auto* error = asJavaObject(state.pending_exception)) {
                    error->setField("detailMessage", Value::makeObject(nullptr));
                    error->setField("cause", cause);
                }
            }
        }
    }
    if (state.exception_pending) {
        failed_initializations_.emplace(key, state.pending_exception);
        if (host_entry) reportUncaughtException();
        return;
    }
    if (hasError()) return; // A host execution limit is not a Java initialization failure.
    initialized_classes_.insert(key);
    if (defining_loader == dex_native_loader_.asObject() && resolved_system_classes_.count(definition)) {
        initialized_system_classes_.insert(definition);
    }
}

std::vector<JavaJsonField> BytecodeInterpreter::jsonFields(const std::string& descriptor) const {
    std::vector<JavaJsonField> fields;
    std::unordered_set<std::string> seen;
    for (std::string owner = descriptor; seen.insert(owner).second;) {
        const auto* dex = dex_bundle_.findDex(owner);
        const auto* cls = dex == nullptr ? nullptr : dex->findClass(owner);
        if (cls == nullptr) break;
        for (const auto& field : cls->instance_fields) {
            if (field.access_flags & (ACC_TRANSIENT | ACC_SYNTHETIC)) continue;
            auto name = dex->fieldAnnotationString(*cls, field.field_idx,
                "Lcom/google/gson/annotations/SerializedName;", "value");
            if (name.empty()) name = field.name;
            auto generic = dex->fieldAnnotationString(*cls, field.field_idx,
                "Ldalvik/annotation/Signature;", "value");
            fields.push_back({std::move(name), owner + "->" + field.name + ':' + field.type,
                              field.type, std::move(generic)});
        }
        owner = cls->super_name;
    }
    return fields;
}

std::string BytecodeInterpreter::genericSuperclass(const std::string& descriptor) const {
    const auto* dex = dex_bundle_.findDex(descriptor);
    const auto* cls = dex == nullptr ? nullptr : dex->findClass(descriptor);
    return cls == nullptr ? std::string() :
        dex->classAnnotationString(*cls, "Ldalvik/annotation/Signature;", "value");
}

// ============================================================================
// InterpreterHost 实现
// ============================================================================

JavaObject* BytecodeInterpreter::newObject(const std::string& class_name) {
    JavaObject* loader = nullptr;
    if (dex_bundle_.findClass(class_name) != nullptr) {
        auto* initiating_loader = currentClassLoader();
        loader = loaderForClassName(class_name, initiating_loader);
        if (execution().exception_pending) return nullptr;
        if (loader == nullptr) loader = initiating_loader;
    }
    return newObjectForLoader(class_name, loader);
}

JavaObject* BytecodeInterpreter::newJsonObject(const std::string& descriptor) {
    if (!dex_bundle_.findClass(descriptor)) return newObject(descriptor);
    auto* initiating = currentClassLoader();
    auto* loader = loaderForClassName(descriptor, initiating);
    if (callFailed()) return nullptr;
    if (!loader) loader = initiating;
    ensureClassInitialized(descriptor, loader);
    if (callFailed()) return nullptr;
    auto* object = newObjectForLoader(descriptor, loader);
    // Gson uses a declared no-argument constructor even when private. If none exists,
    // allocation must not call a parent constructor or guess arguments.
    const auto ctor = dex_bundle_.declaredMethod(descriptor, "<init>", "()V");
    if (object && ctor) invoke(ctor, {Value::makeObject(object)}, loader);
    return callFailed() ? nullptr : object;
}

JavaArray* BytecodeInterpreter::newTypedArray(const std::string& descriptor, size_t size) {
    if (descriptor.empty() || descriptor.front() != '[' || size > kMaxDexArrayLength) {
        throwException("Ljava/lang/IllegalArgumentException;", "Invalid typed array");
        return nullptr;
    }
    auto array = newReflectiveArray(descriptor.substr(1), {static_cast<int32_t>(size)}, currentClassLoader());
    return callFailed() ? nullptr : static_cast<JavaArray*>(array.asObject());
}

JavaObject* BytecodeInterpreter::newObjectForLoader(const std::string& class_name,
                                                    JavaObject* defining_loader) {
    const auto* cls = dex_bundle_.findClass(class_name);
    if (cls != nullptr) {
        for (const char* parent : {"Ljava/util/ArrayList;", "Ljava/util/LinkedList;", "Ljava/util/Stack;",
                                   "Ljava/util/LinkedHashMap;", "Ljava/util/HashMap;", "Ljava/util/TreeMap;"}) {
            if (!dex_bundle_.isAssignable(cls->super_name, parent)) continue;
            Value backed;
            if (createBuiltinObject(*this, parent, backed)) {
                auto* object = asJavaObject(backed);
                object->class_name = class_name;
                object->defining_loader = defining_loader;
                return object;
            }
        }
    }
    auto* object = heap_.createInstance(class_name);
    if (object != nullptr) object->defining_loader = defining_loader;
    return object;
}

Value BytecodeInterpreter::boxedByte(int8_t value) {
    auto*& boxed = byte_boxes_[static_cast<uint8_t>(value)];
    if (boxed == nullptr) {
        boxed = newObject("Ljava/lang/Byte;");
        if (boxed == nullptr) return Value::makeObject(nullptr);
        boxed->setField("value", Value::makeInt(value));
    }
    return Value::makeObject(boxed);
}

JavaList* BytecodeInterpreter::newList() {
    return heap_.createList();
}

JavaMap* BytecodeInterpreter::newMap() {
    return heap_.createMap();
}

JavaArray* BytecodeInterpreter::newArray(ValueType type, size_t size) {
    return heap_.createArray(type, size);
}

Value BytecodeInterpreter::newReflectiveArray(const std::string& component,
                                              const std::vector<int32_t>& dimensions,
                                              JavaObject* defining_loader) {
    const size_t component_rank = component.find_first_not_of('[');
    if (dimensions.empty() || component_rank == std::string::npos || component == "V" ||
        component_rank + dimensions.size() > 255) {
        throwException("Ljava/lang/IllegalArgumentException;", "Invalid array component or dimensions");
        return Value();
    }
    for (const int32_t size : dimensions) {
        if (size < 0) {
            throwException("Ljava/lang/NegativeArraySizeException;", "Negative reflective array length");
            return Value();
        }
    }
    size_t count = 1;
    size_t budget = kMaxDexArrayLength;
    for (const int32_t size : dimensions) {
        const size_t units = static_cast<size_t>(size) + 1;
        if (count > budget / units) {
            throwException("Ljava/lang/OutOfMemoryError;", "Reflective array exceeds host allocation limit");
            return Value();
        }
        budget -= count * units;
        count *= static_cast<size_t>(size);
    }

    const std::string descriptor = std::string(dimensions.size(), '[') + component;
    const auto allocate = [&](const auto& self, size_t depth) -> Value {
        auto* array = newArray(valueTypeOf(descriptor.substr(depth + 1)), dimensions[depth]);
        if (!array) {
            throwException("Ljava/lang/OutOfMemoryError;", "Reflective array allocation failed");
            return Value();
        }
        array->class_name = descriptor.substr(depth);
        const auto component_offset = component.find_first_not_of('[');
        const auto component_type = component_offset == std::string::npos
            ? std::string() : component.substr(component_offset);
        array->defining_loader = loaderForClassName(component_type, defining_loader);
        if (depth + 1 < dimensions.size()) {
            for (auto& element : array->elements) {
                element = self(self, depth + 1);
                if (execution().exception_pending) return Value();
            }
        }
        return Value::makeArray(array);
    };
    return allocate(allocate, 0);
}

JavaStringBuilder* BytecodeInterpreter::newStringBuilder(const std::string& initial) {
    return heap_.createStringBuilder(initial);
}

Value BytecodeInterpreter::boxedBoolean(bool value) {
    constexpr auto type = "Ljava/lang/Boolean;";
    auto& cached = staticField(type, value ? "TRUE" : "FALSE");
    if (cached.type == ValueType::VOID) {
        auto* boxed = newObject(type);
        boxed->setField("value", Value::makeBool(value));
        cached = Value::makeObject(boxed);
    }
    return cached;
}

Value BytecodeInterpreter::callMethod(const std::string& class_name,
                                      const std::string& method_name,
                                      const std::string& descriptor,
                                      const std::vector<Value>& args) {
    return invokeByName(class_name, method_name, descriptor, args);
}

void BytecodeInterpreter::closeResource(const Value& resource) {
    ExecutionScope scope(*this);
    const std::vector<Value> args{resource};
    if (!callFailed()) {
        callMethod(classNameOf(resource), "close", "()V", args);
        return;
    }
    auto& state = execution();
    // Keep the first failure rooted while dispatching close to a possibly interpreted stream.
    struct SavedFailure {
        ExecutionState& state;
        std::vector<Value> exception;
        std::string error;
        bool pending;
        explicit SavedFailure(ExecutionState& state)
            : state(state), exception{state.pending_exception}, error(state.last_error),
              pending(state.exception_pending) {
            state.rooted_arguments.push_back(&exception);
            state.pending_exception = Value();
            state.exception_pending = false;
            state.last_error.clear();
        }
        ~SavedFailure() {
            state.pending_exception = std::move(exception.front());
            state.exception_pending = pending;
            state.last_error = std::move(error);
            state.rooted_arguments.pop_back();
        }
    } saved(state);
    callMethod(classNameOf(resource), "close", "()V", args);
}

bool BytecodeInterpreter::callObjectOverride(const char* name, const char* descriptor,
                                            const std::vector<Value>& args, Value& result) {
    const auto target = dex_bundle_.findMethod(classNameOf(args.front()), name, descriptor);
    if (!target || !target.method->hasCode() || target.method->is_static) return false;
    result = forwardCall(target, args, false);
    return true;
}

bool BytecodeInterpreter::removeEldestMapEntry(JavaMap& map, const Value& entry) {
    const auto target = dex_bundle_.findMethod(map.class_name, "removeEldestEntry", "(Ljava/util/Map$Entry;)Z");
    return target && target.method->hasCode() && !target.method->is_static &&
        invoke(target, {Value::makeObject(&map), entry}).asBool() && !callFailed();
}

Value BytecodeInterpreter::callInterfaceMethod(const std::string& owner, const std::string& name,
                                               const std::string& descriptor, const std::vector<Value>& args) {
    if (args.empty() || !dynamicInstanceOf(args.front(), owner)) {
        throwException("Ljava/lang/IncompatibleClassChangeError;", owner + "->" + name);
        return {};
    }
    MethodInfo method;
    method.class_name = owner;
    method.name = name;
    method.descriptor = descriptor;
    bool handled = false;
    auto result = invokeLambda(method, args, handled);
    if (handled) return result;

    const auto receiver = classNameOf(args.front());
    if (const auto* handler = BuiltinRegistry::instance().find(receiver, name, descriptor)) {
        return (*handler)(*this, args, receiver, name);
    }
    const auto target = dex_bundle_.findMethod(receiver, name, descriptor);
    if (target && target.method->hasCode() && !target.method->is_static) return invoke(target, args);
    const auto* backing = asJavaObject(args.front());
    if (str::startsWith(owner, "Ljava/util/") &&
        (dynamic_cast<const JavaList*>(backing) || dynamic_cast<const JavaMap*>(backing))) {
        if (const auto* handler = BuiltinRegistry::instance().find(owner, name, descriptor)) {
            return (*handler)(*this, args, owner, name);
        }
    }
    throwException("Ljava/lang/AbstractMethodError;", owner + "->" + name);
    return {};
}

} // namespace tvbox
