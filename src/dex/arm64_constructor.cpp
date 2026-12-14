#include "dex/arm64_elf.h"
#include "dex/arm64_constructor.h"
#include "dex/dex_utils.h"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>


#include <stdexcept>
#include <string>
#include <string_view>
#include "dex/jni_cpu.h"
using namespace tvbox::jni64;
using namespace tvbox;
namespace {
constexpr uint64_t entry_receiver = 1, first_string = 16, first_class = 0x100000000ULL,
                   first_object = 0x400000000ULL, first_instance_method = 0x500000000ULL;
constexpr uint64_t table = env + 0x1000,
                   gates = env + 0x2000, imports = env + 0x4000,
                   stop = env + 0xf000;
} // namespace
Arm64Arguments::value_type tvbox::decodeArm64Reference(uint64_t handle, bool is_static,
    const std::vector<std::string>& classes, const std::vector<std::string>& strings) {
  if (!handle) return uint64_t{0};
  if (handle == entry_receiver && !is_static) return Arm64ReceiverArgument{};
  if (handle > first_object && handle < first_instance_method) return handle - first_object;
  if (handle >= first_class && handle - first_class < classes.size())
    return Arm64ClassArgument{classes[handle - first_class]};
  if (handle >= first_string && handle - first_string < strings.size())
    return strings[handle - first_string];
  throw std::runtime_error("invalid JNI argument reference: " + std::to_string(handle));
}

uint64_t tvbox::arm64ReceiverId(uint64_t handle, bool is_static) {
  if (handle == entry_receiver && !is_static) return 0;
  if (handle > first_object && handle < first_instance_method) return handle - first_object;
  throw std::runtime_error("invalid JNI object receiver");
}

bool tvbox::runArm64Method(const Arm64Elf& elf, const std::string& symbol, std::optional<int32_t> argument, std::optional<Arm64InitArgs> init,
    const std::function<void(const std::string&, std::optional<int32_t>)>& callParent, const Arm64InstanceFields& fields, uint64_t* object_result) {
    uint64_t start = 0;
    for (size_t i = 0; i < elf.symbols().size(); ++i) {
      const auto& sym = elf.symbols()[i];
      if (sym.section && (sym.info & 15) == 2 && elf.name(i) == symbol && elf.file_offset(sym.value, 4, 1)) {
        start = base + sym.value;
        break;
      }
    }
    if (!start) return false;
    Cpu c(elf);
    for (const auto &r : elf.relocations()) {
      uint64_t value = 0;
      if (r.type == 1027)
        value = base + r.addend;
      else if (r.type == 257 || r.type == 1025 || r.type == 1026) {
        const auto &s = elf.symbols().at(r.symbol);
        value =
            (s.section ? base + s.value : imports + 4 * r.symbol) + r.addend;
      } else
        throw std::runtime_error("relocation " + std::to_string(r.type));
      c.word(base + r.target, value);
    }
    c.word(env, table);
    for (int i = 0; i < 235; i++)
      c.word(table + 8 * i, gates + 4 * i);
    uint64_t heap = env + 0x11000;
    constexpr uint64_t guest_heap_limit = env + (4u << 20) - 16;
    std::map<uint64_t, uint64_t> allocations;
    auto allocate_aligned = [&](uint64_t size, uint64_t alignment) {
      if (alignment < 16) alignment = 16;
      if ((alignment & (alignment - 1)) != 0)
        throw std::runtime_error("invalid guest allocation alignment");
      const auto required = std::max<uint64_t>(1, size);
      const auto ptr = (heap + alignment - 1) & ~(alignment - 1);
      if (ptr > guest_heap_limit || required > guest_heap_limit - ptr)
        throw std::runtime_error("guest heap limit");
      heap = ptr + ((required + 15) & ~15ULL);
      allocations.emplace(ptr, size);
      return ptr;
    };
    auto allocate = [&](uint64_t size) { return allocate_aligned(size, 16); };

    constexpr uint64_t first_field = 0x200000000ULL;
    const bool is_static = init && !init->static_owner.empty();
    auto set_arguments = [&] {
      c.set(X1, is_static ? first_class : entry_receiver);
      if (init) {
        constexpr int regs[] = {X2, X3, X4, X5, X6, X7};
        if (init->arguments.size() > 6) throw std::runtime_error("JNI stack arguments not supported");
        for (size_t i = 0; i < init->arguments.size(); ++i) {
          const auto& arg = init->arguments[i];
          c.set(regs[i], arg.reference && arg.value ? first_object + arg.value : arg.value);
        }
      } else {
        c.set(X2, argument.value_or(0));
      }
    };
    c.set(TPIDR_EL0, env + 0x10000);
    c.set(SP, env + 0x1fff0);
    c.set(LR, stop);
    c.set(X0, env);
    c.set(X1, 1);
    set_arguments();
    auto ctor = start;
    std::vector<uint64_t> calls;
    if (elf.init())
      calls.push_back(base + *elf.init());
    for (auto slot : elf.init_array()) {
      uint64_t addr;
      c.read(base + slot.va, &addr, 8);
      if (addr)
        calls.push_back(addr);
    }
    calls.push_back(ctor);
    size_t next = 0;
    start = calls[next++];
    struct InstanceMethod { std::string owner, name, descriptor; };
    std::vector<InstanceMethod> instance_methods;
    std::vector<std::string> classes;
    if (is_static) classes.push_back(init->static_owner);
    struct FieldRef { std::string key, type, lookup_owner, name; bool is_static; };
    std::vector<FieldRef> field_refs;
    struct StaticMethod { uint64_t owner; std::string name, descriptor; };
    std::vector<StaticMethod> static_methods;
    constexpr uint64_t first_static_method = 0x300000000ULL;
    struct OnceFrame { uint64_t control, return_address; };
    std::vector<OnceFrame> initializers;
    struct ThreadKey { uint64_t destructor = 0, value = 0; };
    std::vector<ThreadKey> thread_keys;
    // This private guest thread and its address space live for one invocation.
    struct ThreadDestructor { uint64_t function, object; };
    std::vector<ThreadDestructor> destructors;
    // Opaque JNI local references. Preserve modified UTF-8 bytes until conversion to a Java value.
    std::vector<std::string> local_strings;
    constexpr uint64_t once_return = stop + 4;
    auto referenceArgument = [&](uint64_t handle) -> Arm64Arguments::value_type {
      return decodeArm64Reference(handle, is_static, classes, local_strings);
    };
    auto readArguments = [&](const std::string& descriptor, int argument_register = X3) {
      Arm64Arguments values;
      for (size_t i = 1; descriptor.at(i) != ')'; ++i) {
        const auto address = c.reg(argument_register) + values.size() * sizeof(uint64_t);
        if (descriptor[i] == 'I') {
          int32_t value;
          c.read(address, &value, sizeof(value));
          values.emplace_back(value);
        } else if (descriptor[i] == 'B') {
          int8_t value;
          c.read(address, &value, sizeof(value));
          values.emplace_back(static_cast<int32_t>(value));
        } else if (descriptor[i] == 'J') {
          int64_t value;
          c.read(address, &value, sizeof(value));
          values.emplace_back(value);
        } else if (descriptor[i] == 'D') {
          double value;
          c.read(address, &value, sizeof(value));
          values.emplace_back(value);
        } else if (descriptor[i] == 'Z') {
          uint8_t value;
          c.read(address, &value, sizeof(value));
          values.emplace_back(value != 0);
        } else if (descriptor[i] == 'L' || descriptor[i] == '[') {
          while (descriptor.at(i) == '[') ++i;
          if (descriptor.at(i) == 'L') {
            i = descriptor.find(';', i);
            if (i == std::string::npos) throw std::runtime_error("invalid JNI descriptor: " + descriptor);
          } else if (std::string_view("ZBCSIJFD").find(descriptor[i]) == std::string_view::npos) {
            throw std::runtime_error("invalid JNI array descriptor: " + descriptor);
          }
          uint64_t handle;
          c.read(address, &handle, sizeof(handle));
          values.push_back(referenceArgument(handle));
        } else {
          throw std::runtime_error("unsupported JNI argument: " + descriptor);
        }
      }
      return values;
    };
    bool captured_result = false;
    bool forwarded = false;
    // Stop at each guest JNI/import boundary and enforce an instruction budget.
    constexpr int kMaxGuestSteps = 800000;
    for (int n = 0; n < kMaxGuestSteps; n++) {
      if (start & 3) throw std::runtime_error("unaligned JNI address");
      if (start == once_return) {
        if (initializers.empty()) throw std::runtime_error("unexpected initializer return");
        const auto frame = initializers.back();
        initializers.pop_back();
        const uint32_t done = 2;
        c.write(frame.control, &done, sizeof(done));
        c.set(X0, 0);
        c.set(LR, frame.return_address);
        start = frame.return_address;
        continue;
      }
      if (start == stop && next < calls.size()) {
        start = calls[next++];
        c.set(LR, stop);
        c.set(X0, env);
        c.set(X1, 1);
        set_arguments();
        continue;
      }
      if (start == stop) {
        if (!init && !forwarded)
          throw std::runtime_error("no constructor callback");
        if (object_result && !captured_result) {
          const auto handle = c.reg(X0);
          if (init && init->boolean_result) {
            *object_result = static_cast<uint8_t>(handle) != 0;
          } else if (handle >= first_string && handle - first_string < local_strings.size()) {
            const auto& bytes = local_strings.at(handle - first_string);
            *object_result = fields.retainString(Mutf8::decode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
          } else {
            if (handle && handle <= first_object) throw std::runtime_error("unsupported JNI return reference");
            *object_result = handle ? handle - first_object : 0;
          }
          captured_result = true;
        }
        if (!destructors.empty()) {
          const auto callback = destructors.back();
          destructors.pop_back();
          c.set(X0, callback.object);
          c.set(LR, stop);
          start = callback.function;
          continue;
        }
        return true;
      }
      uint64_t ret = 0;
      bool bridge = true;
      if (start >= gates && start < gates + 4 * 235) {
        auto index = (start - gates) / 4;
        auto obj = c.reg(X1);
        try {
          switch (index) {
          case 25:
          case 21:
            ret = obj;
            break;
          case 23:
            break;
          case 14: { // ThrowNew
            const auto message = c.reg(X2);
            const auto bytes = message ? c.text(message) : std::string{};
            fields.throwNew(classes.at(obj - first_class), Mutf8::decode(
                reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
            break;
          }
          case 15: { // ExceptionOccurred
            const auto id = fields.exceptionOccurred();
            ret = id ? first_object + id : 0;
            break;
          }
          case 17: // ExceptionClear
            fields.exceptionClear();
            break;
          case 217: // MonitorEnter
          case 218: // MonitorExit
            ret = fields.monitor({referenceArgument(obj)}, index == 217) ? 0 : static_cast<uint32_t>(-1);
            break;
          case 228: // ExceptionCheck
            ret = fields.exceptionCheck();
            break;
          case 6:
            classes.push_back("L" + c.text(obj) + ";");
            ret = first_class + classes.size() - 1;
            break;
          case 33: // GetMethodID
          case 113: { // GetStaticMethodID
            const auto& owner = classes.at(obj - first_class);
            const auto name = c.text(c.reg(X2));
            const auto descriptor = c.text(c.reg(X3));
            const auto end = descriptor.find(')');
            if (name.empty() || end == std::string::npos || descriptor.front() != '(' || end + 1 >= descriptor.size())
              throw std::runtime_error("invalid JNI method signature");
            if (index == 33) {
              instance_methods.push_back({owner, name, descriptor});
              ret = first_instance_method + instance_methods.size() - 1;
            } else {
              static_methods.push_back({obj, name, descriptor});
              ret = first_static_method + static_methods.size() - 1;
            }
            break;
          }
          case 172: { // NewObjectArray
            const auto& component = classes.at(c.reg(X2) - first_class);
            const auto id = fields.newObjectArray(static_cast<int32_t>(obj), component, {referenceArgument(c.reg(X3))});
            ret = id ? first_object + id : 0;
            break;
          }
          case 174: // SetObjectArrayElement
            if (obj <= first_object) throw std::runtime_error("invalid JNI object array reference");
            fields.setObjectArrayElement(obj - first_object, static_cast<int32_t>(c.reg(X2)), {referenceArgument(c.reg(X3))});
            break;
          case 173: { // GetObjectArrayElement
            if (obj <= first_object) throw std::runtime_error("invalid JNI object array reference");
            const auto id = fields.objectArrayElement(obj - first_object, static_cast<int32_t>(c.reg(X2)));
            ret = id ? first_object + id : 0;
            break;
          }
          case 200: { // GetByteArrayRegion
            if (obj <= first_object) throw std::runtime_error("invalid JNI byte array reference");
            const auto bytes = fields.byteArrayRegion(obj - first_object, static_cast<int32_t>(c.reg(X2)),
                                                       static_cast<int32_t>(c.reg(X3)));
            if (!bytes.empty()) c.write(c.reg(X4), bytes.data(), bytes.size());
            break;
          }
          case 171: // GetArrayLength
            if (obj <= first_object) throw std::runtime_error("invalid JNI array reference");
            ret = fields.arrayLength(obj - first_object);
            break;
          case 32: { // IsInstanceOf
            const auto& target = classes.at(c.reg(X2) - first_class);
            if (!obj) ret = 1;
            else if ((obj == 1 && !is_static) || obj > first_object)
              ret = fields.isInstance(obj == 1 ? 0 : obj - first_object, target);
            else throw std::runtime_error("unsupported JNI instance reference for " + target);
            break;
          }
          case 27: // AllocObject
            ret = first_object + fields.allocObject(classes.at(obj - first_class));
            break;
          case 131: // CallStaticIntMethodA
          case 134: // CallStaticLongMethodA
          case 119: // CallStaticBooleanMethodA
          case 140: // CallStaticDoubleMethodA
          case 143: // CallStaticVoidMethodA
          case 116: { // CallStaticObjectMethodA
            const auto& callee = static_methods.at(c.reg(X2) - first_static_method);
            const auto result_type = callee.descriptor.substr(callee.descriptor.find(')') + 1);
            const bool object_result = !result_type.empty() && (result_type.front() == 'L' || result_type.front() == '[');
            if (callee.owner != obj || (index == 116 && !object_result) ||
                (index == 131 && result_type != "I") || (index == 134 && result_type != "J") || (index == 119 && result_type != "Z") ||
                (index == 140 && result_type != "D") || (index == 143 && result_type != "V"))
              throw std::runtime_error("unexpected static JNI target: " + callee.name + callee.descriptor);
            const auto result = fields.callStatic(classes.at(obj - first_class), callee.name, callee.descriptor, readArguments(callee.descriptor));
            if (index == 140) c.setDouble(result);
            else ret = object_result && result ? first_object + result : result;
            break;
          }
          case 36: { // CallObjectMethodA
            const auto method_id = c.reg(X2);
            if (method_id < first_instance_method || method_id - first_instance_method >= instance_methods.size())
              throw std::runtime_error("unknown JNI instance method ID " + std::to_string(method_id));
            const auto& callee = instance_methods.at(method_id - first_instance_method);
            const bool class_receiver = obj >= first_class && obj - first_class < classes.size();
            if ((callee.descriptor.find(")L") == std::string::npos && callee.descriptor.find(")[") == std::string::npos) ||
                (!class_receiver && obj != 1 && obj <= first_object))
              throw std::runtime_error("unsupported JNI object call: " + callee.owner + "->" + callee.name + callee.descriptor);
            try {
              const uint64_t receiver = class_receiver
                  ? fields.retainClassObject(classes.at(obj - first_class))
                  : arm64ReceiverId(obj, is_static);
              const auto values = readArguments(callee.descriptor);
              const auto ref = fields.callObject(receiver, callee.owner, callee.name, callee.descriptor, values);
              ret = ref ? first_object + ref : 0;
            } catch (const std::out_of_range&) {
              throw std::runtime_error("invalid JNI reference in " + callee.owner + "->" + callee.name + callee.descriptor);
            }
            break;
          }
          case 51: // CallIntMethodA
          case 39: { // CallBooleanMethodA
            const auto& callee = instance_methods.at(c.reg(X2) - first_instance_method);
            if (obj >= first_string && obj - first_string < local_strings.size()) {
              const auto& bytes = local_strings.at(obj - first_string);
              obj = first_object + fields.retainString(Mutf8::decode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
            }
            if (callee.descriptor.back() != (index == 39 ? 'Z' : 'I') || (obj != 1 && obj <= first_object))
              throw std::runtime_error("unsupported JNI scalar call: " + callee.owner + "->" + callee.name + callee.descriptor);
            ret = static_cast<uint32_t>(fields.callScalar(arm64ReceiverId(obj, is_static), callee.owner,
                callee.name, callee.descriptor, readArguments(callee.descriptor)));
            break;
          }
          case 66: { // CallNonvirtualObjectMethodA: env, receiver, class, method, jvalue[]
            const auto& owner = classes.at(c.reg(X2) - first_class);
            const auto& callee = instance_methods.at(c.reg(X3) - first_instance_method);
            if (owner != callee.owner || (callee.descriptor.find(")L") == std::string::npos &&
                                          callee.descriptor.find(")[") == std::string::npos))
              throw std::runtime_error("unexpected JNI nonvirtual target: " + owner + "->" + callee.name + callee.descriptor);
            const auto values = readArguments(callee.descriptor, X4);
            const auto id = fields.callNonvirtualObject(arm64ReceiverId(obj, is_static), owner, callee.name, callee.descriptor, values);
            ret = id ? first_object + id : 0;
            break;
          }
          case 93: { // CallNonvirtualVoidMethodA
            const auto& [method_owner, method, sig] = instance_methods.at(c.reg(X3) - first_instance_method);
            if (!init || is_static || obj != 1 || method != "init" || sig != "(Landroid/content/Context;Ljava/lang/String;)V" ||
                classes.at(c.reg(X2) - first_class) != method_owner)
              throw std::runtime_error("unsupported JNI nonvirtual call: " + method_owner + "->" + method + sig);
            uint64_t values[2];
            c.read(c.reg(X4), values, sizeof(values));
            for (auto& value : values) {
              if (value && value <= first_object) throw std::runtime_error("unexpected nonvirtual argument reference");
              if (value) value -= first_object;
            }
            fields.nonvirtualInit(method_owner, values[0], values[1]);
            break;
          }
          case 144: // GetStaticFieldID
          case 94: { // GetFieldID
            const auto& owner = classes.at(obj - first_class);
            const auto name = c.text(c.reg(X2));
            const auto type = c.text(c.reg(X3));
            if (name.empty() || type.empty()) throw std::runtime_error("invalid JNI field signature");
            field_refs.push_back({fields.resolve(owner, name, type, index == 144), type, owner, name, index == 144});
            ret = first_field + field_refs.size() - 1;
            break;
          }
          case 146: { // GetStaticBooleanField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            if (!field.is_static || field.type != "Z" || field.lookup_owner != classes.at(obj - first_class))
              throw std::runtime_error("invalid JNI static boolean field: " + field.key);
            ret = fields.getStaticBoolean(field.key.substr(0, field.key.find("->")), field.name);
            break;
          }
          case 150: { // GetStaticIntField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            if (!field.is_static || field.type != "I" || field.lookup_owner != classes.at(obj - first_class))
              throw std::runtime_error("invalid JNI static int field: " + field.key);
            ret = static_cast<uint32_t>(fields.getStaticInt(field.key.substr(0, field.key.find("->")), field.name));
            break;
          }
          case 145: // GetStaticObjectField
          case 154: { // SetStaticObjectField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            const auto& owner = classes.at(obj - first_class);
            const auto ref = c.reg(X3);
            if (!field.is_static || field.lookup_owner != owner || (field.type.front() != 'L' && field.type.front() != '['))
              throw std::runtime_error("invalid JNI static reference field: " + field.key);
            const auto declaring_class = field.key.substr(0, field.key.find("->"));
            if (index == 145) {
              const auto value = fields.getStaticReference(declaring_class, field.name);
              ret = value ? first_object + value : 0;
            } else {
              if (ref && ref <= first_object) throw std::runtime_error("unsupported JNI static field reference: " + field.key);
              fields.setStaticReference(declaring_class, field.name, ref ? ref - first_object : 0);
            }
            break;
          }
          case 96:   // GetBooleanField
          case 105: { // SetBooleanField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            if (field.is_static || field.type != "Z")
              throw std::runtime_error("invalid JNI boolean field: " + field.key);
            const auto receiver = arm64ReceiverId(obj, is_static);
            if (index == 96) ret = fields.getBoolean(receiver, field.key);
            else fields.setBoolean(receiver, field.key, static_cast<uint8_t>(c.reg(X3)) != 0);
            break;
          }
          case 95: { // GetObjectField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            if (field.is_static || (obj != 1 && obj <= first_object) || (field.type.front() != 'L' && field.type.front() != '['))
              throw std::runtime_error("invalid JNI reference field: " + field.key);
            const auto id = fields.getReference(arm64ReceiverId(obj, is_static), field.key);
            ret = id ? first_object + id : 0;
            break;
          }
          case 104: { // SetObjectField
            const auto& field = field_refs.at(c.reg(X2) - first_field);
            const auto ref = c.reg(X3);
            if (field.is_static || (obj != 1 && obj <= first_object) || (obj == 1 && is_static) ||
                (field.type.front() != 'L' && field.type.front() != '['))
              throw std::runtime_error("invalid JNI object field: " + field.key);
            const auto receiver = arm64ReceiverId(obj, is_static);
            if (!ref || ref > first_object) {
              fields.setReference(receiver, field.key, ref ? ref - first_object : 0);
            } else {
              fields.setString(receiver, field.key, local_strings.at(ref - first_string));
            }
            break;
          }
          case 167: // NewStringUTF
            local_strings.push_back(c.text(obj, 8 * 1024 * 1024));
            ret = first_string + local_strings.size() - 1;
            break;
          case 168: // GetStringUTFLength
            ret = local_strings.at(obj - first_string).size();
            break;
          case 63: {
            const auto method_id = c.reg(X2);
            if (method_id < first_instance_method || method_id - first_instance_method >= instance_methods.size())
              throw std::runtime_error("unknown JNI CallVoidMethodA method ID " + std::to_string(method_id) +
                  " (registered=" + std::to_string(instance_methods.size()) + ")");
            const auto& [method_owner, method, sig] = instance_methods.at(method_id - first_instance_method);
            const char* call_stage = "readArguments";
            try {
              if (method != "<init>" && !sig.empty() && sig.back() == 'V' && (obj == 1 || obj > first_object)) {
                const auto values = readArguments(sig);
                call_stage = "callVoid callback";
                fields.callVoid(arm64ReceiverId(obj, is_static), method_owner, method, sig, values);
                break;
              }
              if (method != "<init>" || sig.empty() || sig.back() != 'V')
                throw std::runtime_error("unsupported JNI void call: " + method_owner + "->" + method + sig);
              const auto values = readArguments(sig);
              if (!init && obj == 1 && !forwarded && (sig == "(I)V" || sig == "()V")) {
                std::optional<int32_t> value;
                if (!values.empty()) value = std::get<int32_t>(values.front());
                call_stage = "callParent callback";
                callParent(method_owner, value);
                forwarded = true;
              } else if (obj > first_object) {
                call_stage = "constructObject callback";
                fields.constructObject(obj - first_object, method_owner, sig, values);
              } else {
                throw std::runtime_error("unexpected JNI constructor receiver");
              }
            } catch (const std::out_of_range& error) {
              throw std::runtime_error("JNI CallVoidMethodA failed for " + method_owner + "->" + method + sig +
                  " (stage=" + call_stage + ", receiver=" + std::to_string(obj) + ", args=" + std::to_string(c.reg(X3)) +
                  "): " + error.what());
            }
            break;
          }
          default:
            throw std::runtime_error("JNI slot " + std::to_string(index));
          }
        } catch (const std::out_of_range& error) {
          throw std::runtime_error("JNI slot " + std::to_string(index) + " index out of range: " + error.what());
        }
      } else if (start >= imports && start < stop) {
        auto symbol = elf.name((start - imports) / 4);
        if (symbol == "__cxa_thread_atexit_impl") {
          const auto function = c.reg(X0);
          if ((function & 3) || function < base || !elf.file_offset(function - base, 4, 1))
            throw std::runtime_error("invalid thread destructor");
          destructors.push_back({function, c.reg(X1)});
        } else if (symbol == "pthread_once") {
          const auto control = c.reg(X0);
          uint32_t state;
          c.read(control, &state, sizeof(state));
          if (state == 0) {
            const auto init = c.reg(X1);
            if ((init & 3) || init < base || !elf.file_offset(init - base, 4, 1))
              throw std::runtime_error("invalid pthread_once initializer");
            state = 1;
            c.write(control, &state, sizeof(state));
            initializers.push_back({control, c.reg(LR)});
            c.set(LR, once_return);
            start = init;
            continue;
          }
          if (state != 2) throw std::runtime_error("pthread_once control busy or invalid");
        } else if (symbol == "pthread_key_create") {
          if (thread_keys.size() >= 128) {
            ret = 11; // EAGAIN on Android.
          } else {
            const uint32_t key = static_cast<uint32_t>(thread_keys.size());
            c.write(c.reg(X0), &key, sizeof(key));
            thread_keys.push_back({c.reg(X1), 0});
          }
        } else if (symbol == "pthread_getspecific" || symbol == "pthread_setspecific") {
          const auto key = static_cast<uint32_t>(c.reg(X0));
          if (symbol == "pthread_getspecific") {
            ret = key < thread_keys.size() ? thread_keys[key].value : 0;
          } else if (key < thread_keys.size()) {
            thread_keys[key].value = c.reg(X1);
          } else {
            ret = 22; // EINVAL on Android.
          }
        } else if (symbol == "pthread_key_delete") {
          const auto key = static_cast<uint32_t>(c.reg(X0));
          if (key < thread_keys.size()) {
            thread_keys[key].value = 0;
            thread_keys[key].destructor = 0;
          } else {
            ret = 22; // EINVAL on Android.
          }
        } else if (symbol == "posix_memalign") {
          const auto alignment = c.reg(X1);
          if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0 ||
              alignment % sizeof(void*) != 0) {
            ret = 22; // EINVAL.
          } else {
            const auto ptr = allocate_aligned(c.reg(X2), alignment);
            c.word(c.reg(X0), ptr);
          }
        } else if (symbol == "memset" || symbol == "memcpy" || symbol == "memmove") {
          const uint64_t dest = c.reg(X0), src = c.reg(X1);
          const uint64_t size = c.reg(X2);
          if (size > 64u * 1024 * 1024) throw std::runtime_error("guest memory operation too large");
          if (size) {
            std::vector<uint8_t> buffer(size, symbol == "memset" ? static_cast<uint8_t>(src) : 0);
            if (symbol != "memset") c.read(src, buffer.data(), size);
            c.write(dest, buffer.data(), size);
          }
          ret = dest;
        } else if (symbol == "memcmp" || symbol == "strncmp") {
          const uint64_t left = c.reg(X0), right = c.reg(X1), limit = c.reg(X2);
          if (limit > 64u * 1024 * 1024)
            throw std::runtime_error("guest comparison too large");
          int comparison = 0;
          for (uint64_t i = 0; i < limit; ++i) {
            uint8_t a = 0, b = 0;
            c.read(left + i, &a, 1);
            c.read(right + i, &b, 1);
            if (a != b) { comparison = static_cast<int>(a) - static_cast<int>(b); break; }
            if (symbol == "strncmp" && a == 0) break;
          }
          ret = static_cast<uint64_t>(static_cast<int64_t>(comparison));
        } else if (symbol == "strcmp") {
          const auto left = c.text(c.reg(X0), 8 * 1024 * 1024);
          const auto right = c.text(c.reg(X1), 8 * 1024 * 1024);
          const auto mismatch = std::mismatch(left.begin(), left.end(), right.begin(), right.end());
          const int comparison = mismatch.first == left.end()
              ? (mismatch.second == right.end() ? 0 : -static_cast<unsigned char>(*mismatch.second))
              : (mismatch.second == right.end() ? static_cast<unsigned char>(*mismatch.first)
                                                : static_cast<unsigned char>(*mismatch.first) - static_cast<unsigned char>(*mismatch.second));
          ret = static_cast<uint64_t>(static_cast<int64_t>(comparison));
        } else if (symbol == "memchr") {
          const auto address = c.reg(X0);
          const auto needle = static_cast<uint8_t>(c.reg(X1));
          const auto size = c.reg(X2);
          if (size > 64u * 1024 * 1024)
            throw std::runtime_error("guest memory scan too large");
          ret = 0;
          for (uint64_t i = 0; i < size; ++i) {
            uint8_t value = 0;
            c.read(address + i, &value, 1);
            if (value == needle) { ret = address + i; break; }
          }
        } else if (symbol == "malloc") {
          ret = allocate(c.reg(X0));
        } else if (symbol == "realloc") {
          const auto ptr = c.reg(X0), size = c.reg(X1);
          if (!ptr) {
            ret = allocate(size);
          } else {
            const auto old_size = allocations.at(ptr);
            if (!size) {
              allocations.erase(ptr);
              ret = 0;
            } else if (size <= old_size) {
              allocations.at(ptr) = size;
              ret = ptr;
            } else {
              ret = allocate(size);
              if (old_size) {
                std::vector<uint8_t> contents(old_size);
                c.read(ptr, contents.data(), old_size);
                c.write(ret, contents.data(), old_size);
              }
              allocations.erase(ptr);
            }
          }
        } else if (symbol == "free") {
          allocations.erase(c.reg(X0));
        } else if (symbol == "__system_property_get") {
          char empty = 0;
          c.write(c.reg(X1), &empty, 1);
          ret = 0;
        } else if (symbol == "getauxval") {
          auto key = c.reg(X0);
          if (key == 16 || key == 26)
            ret = 0;
          else if (key == 6)
            ret = 4096;
          else
            throw std::runtime_error("auxv key " + std::to_string(key));
        } else if (symbol == "strlen") {
          ret = c.text(c.reg(X0), 8 * 1024 * 1024).size();
        } else if (symbol == "snprintf") {
          const auto dest = c.reg(X0), capacity = c.reg(X1);
          const auto format = c.text(c.reg(X2), 65536);
          size_t argument_index = 3;
          auto next_argument = [&]() -> uint64_t {
            if (argument_index < 8) return c.reg(static_cast<unsigned>(argument_index++));
            uint64_t value = 0;
            c.read(c.reg(SP) + (argument_index++ - 8) * sizeof(uint64_t), &value, sizeof(value));
            return value;
          };
          std::string rendered;
          rendered.reserve(std::min<size_t>(format.size() * 2, 65536));
          for (size_t i = 0; i < format.size(); ++i) {
            if (format[i] != '%') { rendered.push_back(format[i]); continue; }
            if (++i == format.size()) throw std::runtime_error("incomplete guest printf format");
            if (format[i] == '%') { rendered.push_back('%'); continue; }
            bool left_align = false, zero_pad = false;
            while (i < format.size() && (format[i] == '-' || format[i] == '0' || format[i] == '+' ||
                                         format[i] == ' ' || format[i] == '#')) {
              left_align |= format[i] == '-';
              zero_pad |= format[i] == '0';
              ++i;
            }
            size_t width = 0;
            while (i < format.size() && std::isdigit(static_cast<unsigned char>(format[i]))) {
              width = std::min<size_t>(4096, width * 10 + static_cast<size_t>(format[i++] - '0'));
            }
            size_t precision = std::string::npos;
            if (i < format.size() && format[i] == '.') {
              precision = 0;
              while (++i < format.size() && std::isdigit(static_cast<unsigned char>(format[i])))
                precision = std::min<size_t>(4096, precision * 10 + static_cast<size_t>(format[i] - '0'));
            }
            while (i < format.size() && (format[i] == 'l' || format[i] == 'z' || format[i] == 'h' ||
                                         format[i] == 'j' || format[i] == 't')) ++i;
            if (i >= format.size()) throw std::runtime_error("incomplete guest printf conversion");
            const char conversion = format[i];
            const uint64_t value = next_argument();
            std::string part;
            if (conversion == 's') {
              part = value ? c.text(value, 65536) : "(null)";
              if (precision != std::string::npos && part.size() > precision) part.resize(precision);
            } else if (conversion == 'c') {
              part.push_back(static_cast<char>(value));
            } else if (conversion == 'd' || conversion == 'i') {
              part = std::to_string(static_cast<int64_t>(value));
            } else if (conversion == 'u' || conversion == 'x' || conversion == 'X' || conversion == 'o' || conversion == 'p') {
              char buffer[32]{};
              const int base_value = conversion == 'o' ? 8 : (conversion == 'x' || conversion == 'X' || conversion == 'p') ? 16 : 10;
              const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value, base_value);
              if (converted.ec != std::errc{}) throw std::runtime_error("guest printf integer conversion failed");
              part.assign(buffer, converted.ptr);
              if (conversion == 'X') std::transform(part.begin(), part.end(), part.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
              if (conversion == 'p') part.insert(0, "0x");
            } else {
              throw std::runtime_error(std::string("unsupported guest printf conversion: %") + conversion);
            }
            if (part.size() < width) {
              const auto padding = std::string(width - part.size(), zero_pad && !left_align ? '0' : ' ');
              if (left_align) part += padding; else part.insert(0, padding);
            }
            if (rendered.size() > (1u << 20) - part.size()) throw std::runtime_error("guest printf output too large");
            rendered += part;
          }
          if (capacity && dest) {
            const size_t count = static_cast<size_t>(std::min<uint64_t>(rendered.size(), capacity - 1));
            if (count) c.write(dest, rendered.data(), count);
            const char terminator = 0;
            c.write(dest + count, &terminator, 1);
          }
          ret = rendered.size();
        } else if (symbol == "getpid") {
          ret = 1; // Stable synthetic PID within the isolated guest.
        } else if (symbol == "syscall") {
          ret = 0; // Host syscalls are never issued by the guest.
        } else if (symbol == "__android_log_print" || symbol == "syslog" || symbol == "vfprintf" ||
                   symbol == "fprintf" || symbol == "fwrite" || symbol == "fputc" || symbol == "fflush" ||
                   symbol == "openlog" || symbol == "closelog" || symbol == "__cxa_finalize" ||
                   symbol == "android_set_abort_message" || symbol == "dl_iterate_phdr" || symbol == "vasprintf") {
          // Logging and stdio are host-side concerns. Consume no guest handles
          // and never write guest-provided messages to process output.
          if (symbol == "vasprintf") {
            const char empty = 0;
            const auto string = allocate(1);
            c.write(string, &empty, 1);
            c.word(c.reg(X0), string);
          }
          ret = symbol == "fwrite" ? c.reg(X2) : symbol == "fputc" ? c.reg(X0) : 0;
        } else if (symbol == "pthread_mutex_lock" || symbol == "pthread_mutex_unlock" ||
                   symbol == "pthread_rwlock_rdlock" || symbol == "pthread_rwlock_wrlock" ||
                   symbol == "pthread_rwlock_unlock" || symbol == "pthread_cond_broadcast" ||
                   symbol == "pthread_cond_wait") {
          // A native invocation runs on a private guest thread. These guest
          // synchronization objects cannot contend with host or sibling calls.
          ret = 0;
        } else if (symbol == "__stack_chk_fail" || symbol == "abort" || symbol == "__assert2") {
          throw std::runtime_error("guest native library aborted");
        } else if (symbol != "__cxa_atexit")
          throw std::runtime_error("import " + std::string(symbol));
      } else
        bridge = false;
      if (bridge) {
        c.set(X0, ret);
        start = c.reg(LR);
        continue;
      }
      start = c.step(start);
    }
    throw std::runtime_error("instruction budget");
}
