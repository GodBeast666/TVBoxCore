#include "arm64_loader_io.h"
#include <algorithm>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include "arm64_elf.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <stdexcept>
#include <unicorn/unicorn.h>
namespace tvbox {
namespace {
using U = uint64_t;
using Bytes = std::vector<uint8_t>;
constexpr U base = 0x10000000, gates = 0x20000000, imp = gates + 0x1000,
            vmget = gates + 0x2000, stop = gates + 0x3000;
constexpr U ram = 0x30000000, capacity = 128ull << 20, env = ram, vm = ram + 8,
            heap = ram + 0x200000;
void need(bool ok, const std::string &why) {
  if (!ok)
    throw std::runtime_error(why);
}
void ck(uc_err err) { need(err == UC_ERR_OK, uc_strerror(err)); }
struct Object {
  std::string type, text;
  U addr = 0, size = 0;
};
struct Machine {
  Arm64Elf elf;
  const Bytes &input;
  const Arm64LoaderIO &opt;
  Arm64LoaderResult result;
  std::unique_ptr<uc_engine, decltype(&uc_close)> engine{nullptr, uc_close};
  uc_engine *u;
  U next = heap, app, parent, stream, bridge = 0, entry = 0, pending = 0;
  std::vector<Object> objects{{}};
  std::map<std::string, U> classes;
  std::map<std::string, Bytes> files;
  std::map<U, std::string> descriptors;
  U nextfd = 3;
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(60);
  U reg(int id) {
    U v;
    ck(uc_reg_read(u, id, &v));
    return v;
  }
  void set(int id, U v) { ck(uc_reg_write(u, id, &v)); }
  U x(int i) { return reg(UC_ARM64_REG_X0 + i); }
  void wr(U a, const void *p, U n) {
    if (n)
      ck(uc_mem_write(u, a, p, n));
  }
  void rd(U a, void *p, U n) {
    if (n)
      ck(uc_mem_read(u, a, p, n));
  }
  U word(U a) {
    U v;
    rd(a, &v, 8);
    return v;
  }
  void put(U a, U v) { wr(a, &v, 8); }
  U alloc(U n) {
    need(n <= ram + capacity - next && ram + capacity - next - n >= 16,
         "guest heap exhausted");
    U a = next;
    next += (n + 16) & ~U(15);
    return a;
  }
  std::string text(U a) {
    std::string s;
    for (int i = 0; i < 4096; ++i) {
      char c;
      rd(a + i, &c, 1);
      if (!c)
        return s;
      s += c;
    }
    throw std::runtime_error("unterminated guest string");
  }
  U str(const std::string &s) {
    U a = alloc(s.size() + 1);
    wr(a, s.c_str(), s.size() + 1);
    return a;
  }
  U obj(std::string type, std::string val = {}, U addr = 0, U size = 0) {
    need(objects.size() < 100000, "JNI handle limit");
    objects.push_back({type, val, addr, size});
    return objects.size() - 1;
  }
  Object &get(U id) {
    need(id && id < objects.size(),
         "invalid JNI reference " + std::to_string(id));
    return objects[id];
  }
  U klass(const std::string &s) {
    auto &id = classes[s];
    if (!id)
      id = obj("class", s);
    return id;
  }
  std::exception_ptr fault;
  size_t svc_count = 0;
  uint64_t image_end = 0;
  // Inline `svc #0` from the guest (anti-debug / exit_group style): answer
  // benignly and skip the instruction instead of aborting the whole load.
  static void onInterrupt(uc_engine *cpu, uint32_t, void *context) {
    auto &m = *static_cast<Machine *>(context);
    uint64_t zero = 0;
    uint64_t pc = 0;
    uc_reg_read(cpu, UC_ARM64_REG_PC, &pc);
    uc_reg_write(cpu, UC_ARM64_REG_X0, &zero);
    pc += 4;
    uc_reg_write(cpu, UC_ARM64_REG_PC, &pc);
    ++m.svc_count;
    if (m.svc_count <= 8) {
      uint64_t nr = 0;
      uc_reg_read(cpu, UC_ARM64_REG_X8, &nr);
      std::fprintf(stderr, "[arm64] benign svc nr=%llu pc=%llx\n",
                   (unsigned long long)nr, (unsigned long long)(pc - 4));
    }
  }

  static void gate(uc_engine *cpu, uint64_t pc, uint32_t,
                   void *context) noexcept {
    auto &m = *static_cast<Machine *>(context);
    try {
      U value;
      if (pc == vmget) {
        need(m.x(0) == vm, "unexpected VM");
        m.put(m.x(1), env);
        value = 0;
      } else if (pc >= imp)
        value = m.libc(std::string(m.elf.name((pc - imp) / 4)));
      else {
        need(m.x(0) == env, "unexpected JNIEnv");
        value = m.jni((pc - gates) / 4);
      }
      m.set(UC_ARM64_REG_X0, value);
      if (m.result.reached_dex_lookup)
        uc_emu_stop(cpu);
    } catch (...) {
      m.fault = std::current_exception();
      uc_emu_stop(cpu);
    }
  }
  Machine(Bytes bytes, const Bytes &in, const Arm64LoaderIO &o)
      : elf(std::move(bytes)), input(in), opt(o) {
    need(input.size() <= 32ull << 20 && opt.stream_chunk_limit &&
             !opt.cache_dir.empty() && opt.cache_dir.front() == '/' &&
             !opt.package_name.empty(),
         "invalid loader options");
    ck(uc_open(UC_ARCH_ARM64, UC_MODE_ARM, &u));
    engine.reset(u);
    std::map<U, unsigned> pages;
    for (auto l : elf.loads()) {
      need(l.va + l.memory_size <= 64ull << 20, "image limit");
      unsigned prot = ((l.flags & 4) ? UC_PROT_READ : 0) |
                      ((l.flags & 2) ? UC_PROT_WRITE : 0) |
                      ((l.flags & 1) ? UC_PROT_EXEC : 0);
      for (U a = l.va & ~U(4095); a < l.va + l.memory_size; a += 4096)
        pages[a] |= prot;
    }
    for (auto [a, prot] : pages)
      ck(uc_mem_map(u, base + a, 4096, prot));
    for (auto l : elf.loads())
      if (l.file_size)
        wr(base + l.va, elf.read(l.va, l.file_size, 0), l.file_size);
    for (auto r : elf.relocations()) {
      U value = 0;
      if (r.type == 1027)
        value = base;
      else if (r.type == 1025 || r.type == 1026 || r.type == 257) {
        auto s = elf.symbols().at(r.symbol);
        need(r.symbol < 1024, "import gate limit");
        value = s.section ? base + s.value : imp + r.symbol * 4;
      } else
        throw std::runtime_error("unsupported relocation");
      put(base + r.target, value + r.addend);
    }
    ck(uc_mem_map(u, gates, 0x4000, UC_PROT_READ | UC_PROT_EXEC));
    ck(uc_mem_map(u, ram, capacity, UC_PROT_READ | UC_PROT_WRITE));
    uint32_t ret = 0xd65f03c0;
    for (U a = gates; a < stop; a += 4)
      wr(a, &ret, 4);
    uc_hook hook;
  uc_hook intr_hook{};
  size_t svc_count = 0;
  uint64_t image_end = 0;
    ck(uc_hook_add(u, &hook, UC_HOOK_CODE, reinterpret_cast<void *>(gate), this,
                   gates, stop - 1));
    for (auto l : elf.loads())
      image_end = std::max<uint64_t>(image_end, base + l.va + l.memory_size);
    ck(uc_hook_add(u, &intr_hook, UC_HOOK_INTR,
                   reinterpret_cast<void *>(onInterrupt), this,
                   base, image_end ? image_end - 1 : base));
    put(env, ram + 0x1000);
    put(vm, ram + 0x2000);
    put(ram + 0x2000 + 6 * 8, vmget);
    for (U i = 0; i < 234; i++)
      put(ram + 0x1000 + 8 * i, gates + 4 * i);
    set(UC_ARM64_REG_TPIDR_EL0, ram + 0x3000);
    set(UC_ARM64_REG_SP, heap - 16);
    app = obj("android/app/Application");
    parent = obj("java/lang/ClassLoader");
    stream = obj("java/io/InputStream");
  }
  U javaCall(U slot) {
    U method = x(2);
    auto m = get(method).text;
    U self = x(1);
    bool variadic = slot == 35 || slot == 50 || slot == 62 || slot == 29;
    U args = x(3);
    auto arg = [&](unsigned i) -> U {
      if (!variadic)
        return x(3 + i);
      int32_t offset;
      rd(args + 24, &offset, 4);
      int64_t delta = int64_t(offset) + 8 * i;
      return word(delta < 0 ? word(args + 8) + delta : word(args) + delta);
    };
    if (m == "getPackageName()Ljava/lang/String;" && self == app)
      return obj("string", opt.package_name);
    if (m == "getClassLoader()Ljava/lang/ClassLoader;" && self == app)
      return parent;
    if (m == "getCacheDir()Ljava/io/File;" && self == app)
      return obj("java/io/File", opt.cache_dir);
    if (m == "getAbsolutePath()Ljava/lang/String;" &&
        get(self).type == "java/io/File")
      return obj("string", get(self).text);
    if (m == "loadClass(Ljava/lang/String;)Ljava/lang/Class;") {
      auto wanted = get(arg(0)).text;
      if (self == parent) {
        pending = obj("java/lang/ClassNotFoundException", wanted);
        return 0;
      }
      need(get(self).type == "dalvik/system/DexClassLoader",
           "unexpected loader");
      result.requested_class = wanted;
      result.reached_dex_lookup = true;
      return 0;
    }
    if (m == "available()I" && self == stream)
      return input.size() - result.bytes_read;
    if (m == "read([B)I" && self == stream) {
      need(!result.stream_closed, "stream closed");
      auto &b = get(arg(0));
      need(b.type == "[B", "read expects byte array");
      size_t n = std::min({size_t(b.size), opt.stream_chunk_limit,
                           input.size() - result.bytes_read});
      ++result.reads;
      if (!n)
        return b.size ? U(-1) : 0;
      wr(b.addr, input.data() + result.bytes_read, n);
      result.bytes_read += n;
      return n;
    }
    if (m == "close()V" && self == stream) {
      result.stream_closed = true;
      return 0;
    }
    if (m == "<init>(Ljava/lang/String;Ljava/lang/String;Ljava/lang/"
             "String;Ljava/lang/ClassLoader;)V" &&
        get(self).text == "dalvik/system/DexClassLoader") {
      auto path = get(arg(0)).text;
      need(files.count(path) && arg(3) == parent, "DexClassLoader arguments");
      result.guest_path = path;
      result.archive = files.at(path);
      return obj("dalvik/system/DexClassLoader", path);
    }
    throw std::runtime_error("unsupported Java method " + m);
  }
  U jni(U slot) {
    U a = x(1), b = x(2), c = x(3);
    switch (slot) {
    case 6:
      return klass(text(a));
    case 15:
      return pending;
    case 17:
      pending = 0;
      return 0;
    case 228:
      return pending != 0;
    case 21:
    case 25:
      return a;
    case 22:
    case 23:
      return 0;
    case 31:
      return klass(get(a).type);
    case 33:
      return obj("method", text(b) + text(c));
    case 28:
    case 29:
    case 34:
    case 35:
    case 49:
    case 50:
    case 61:
    case 62:
      return javaCall(slot);
    case 167:
      return obj("string", text(a));
    case 169: {
      if (b) {
        uint8_t copy = 1;
        wr(b, &copy, 1);
      }
      return str(get(a).text);
    }
    case 170:
      return 0;
    case 171:
      return get(a).size;
    case 176:
      return obj("[B", {}, alloc(a), a);
    case 184: {
      if (b) {
        uint8_t copy = 0;
        wr(b, &copy, 1);
      }
      return get(a).addr;
    }
    case 192:
      return 0;
    case 208: {
      auto ar = get(a);
      need(ar.type == "[B" && b <= ar.size && c <= ar.size - b,
           "byte array region");
      auto v = buffer(x(4), c);
      wr(ar.addr + b, v.data(), c);
      return 0;
    }
    case 215: {
      need(c <= 256, "RegisterNatives count");
      for (U i = 0; i < c; i++) {
        U p = b + 24 * i;
        auto name = text(word(p)), sig = text(word(p + 8));
        result.registered.push_back({name, sig});
        if (name == "getLoader" &&
            sig ==
                "(Ljava/lang/Object;Ljava/io/InputStream;)Ljava/lang/Object;") {
          entry = word(p + 16);
          bridge = a;
        }
        ++result.registered_methods;
      }
      return 0;
    }
    default:
      throw std::runtime_error("unsupported JNI slot " + std::to_string(slot));
    }
  }
  Bytes buffer(U addr, U n) {
    need(n <= 32ull << 20, "guest buffer limit");
    Bytes data(n);
    rd(addr, data.data(), n);
    return data;
  }
  U libc(const std::string &name) {
    U a = x(0), b = x(1), c = x(2);
    if (name == "malloc")
      return alloc(a);
    if (name == "free" || name == "__cxa_finalize")
      return 0;
    if (name == "memcpy") {
      auto v = buffer(b, c);
      wr(a, v.data(), c);
      return a;
    }
    if (name == "strlen")
      return text(a).size();
    if (name == "strcmp")
      return text(a).compare(text(b));
    if (name == "strncpy") {
      auto s = text(b);
      need(c <= 4096, "strncpy limit");
      s.resize(c, 0);
      wr(a, s.data(), c);
      return a;
    }
    if (name == "snprintf") {
      auto fmt = text(c);
      std::string s;
      unsigned arg = 3;
      for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%') {
          s += fmt[i];
          continue;
        }
        need(++i < fmt.size(), "incomplete format");
        if (fmt[i] == '%')
          s += '%';
        else {
          need(fmt[i] == 's' && arg <= 7, "unsupported snprintf format " + fmt);
          s += text(x(arg++));
        }
      }
      if (b) {
        auto v = s.substr(0, b - 1);
        wr(a, v.c_str(), v.size() + 1);
      }
      return s.size();
    }
    if (name == "open") {
      auto path = text(a);
      need(path.rfind(opt.cache_dir + "/", 0) == 0,
           "open outside virtual cache");
      files[path].clear();
      descriptors[nextfd] = path;
      return nextfd++;
    }
    if (name == "write") {
      auto &file = files.at(descriptors.at(a));
      need(c <= (32ull << 20) - file.size(), "file size limit");
      auto v = buffer(b, c);
      file.insert(file.end(), v.begin(), v.end());
      return c;
    }
    if (name == "close")
      return descriptors.erase(a) ? 0 : U(-1);
    if (name == "fsync")
      return descriptors.count(a) ? 0 : U(-1);
    if (name == "chmod")
      return files.count(text(a)) ? 0 : U(-1);
    if (name == "syscall") {
      // awenc-v8.so issues anti-debug/exit_group syscalls from JNI_OnLoad. The
      // real Android kernel would act on them; we are a controlled emulator, so
      // answer benignly and let the guest continue to RegisterNatives.
      // a = syscall number (x8 already moved to x0 by the caller's ABI wrapper).
      return 0;
    }
    if (name == "memcmp") {
      auto va = buffer(a, c), vb = buffer(b, c);
      return static_cast<U>(va == vb ? 0 : (va < vb ? -1 : 1));
    }
    if (name == "strtoll") {
      auto s = text(a);
      errno = 0;
      long long v = std::strtoll(s.c_str(), nullptr, static_cast<int>(b ? b : 10));
      return static_cast<U>(v);
    }
    if (name == "arc4random_buf") {
      // Deterministic fill: the guest only needs *some* bytes here.
      std::vector<uint8_t> z(static_cast<size_t>(b), 0);
      if (b) wr(a, z.data(), static_cast<size_t>(b));
      return 0;
    }
    if (name == "fopen") {
      // The anti-debug looks at /proc; treat every open as "not found".
      return 0;
    }
    if (name == "fread") {
      return 0;  // stream is always null from our fopen
    }
    if (name == "fclose") {
      return 0;
    }
    if (name == "getenv") {
      return 0;
    }
    if (name == "abort" || name == "__stack_chk_fail") {
      // Never let the guest kill the host while we are probing registration.
      return 0;
    }
    if (name == "__memcpy_chk") {
      auto v = buffer(b, c);
      wr(a, v.data(), c);
      return a;
    }
    if (name == "__memset_chk") {
      std::vector<uint8_t> v(static_cast<size_t>(c), static_cast<uint8_t>(b));
      if (c) wr(a, v.data(), c);
      return a;
    }
    if (name == "__strlen_chk") {
      return text(a).size();
    }
    if (name == "setenv") {
      return 0;
    }
    throw std::runtime_error("unsupported libc " + name);
  }
  U call(U pc, std::initializer_list<U> args) {
    unsigned i = 0;
    for (U val : args)
      set(UC_ARM64_REG_X0 + i++, val);
    set(UC_ARM64_REG_LR, stop);
    auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
                         deadline - std::chrono::steady_clock::now())
                         .count();
    need(remaining > 0, "execution budget");
    ck(uc_emu_start(u, pc, stop, remaining, 0));
    if (fault)
      std::rethrow_exception(fault);
    need(result.reached_dex_lookup || reg(UC_ARM64_REG_PC) == stop,
         "guest execution stopped before return");
    return x(0);
  }
  Arm64LoaderResult run() {
    if (elf.init())
      call(base + *elf.init(), {});
    for (auto s : elf.init_array())
      call(word(base + s.va), {});
    U onload = 0;
    for (size_t i = 0; i < elf.symbols().size(); i++)
      if (elf.name(i) == "JNI_OnLoad" && elf.symbols()[i].section)
        onload = base + elf.symbols()[i].value;
    need(onload, "missing JNI_OnLoad");
    auto version = call(onload, {vm, 0});
    need(version >= 0x10001 && version <= 0x10008 && entry,
         "getLoader registration failed");
    call(entry, {env, bridge, app, stream});
    return std::move(result);
  }
};
} // namespace
Arm64LoaderResult runArm64LoaderIO(std::vector<uint8_t> elf,
                                   const std::vector<uint8_t> &input,
                                   const Arm64LoaderIO &opt) {
  return Machine(std::move(elf), input, opt).run();
}
} // namespace tvbox

