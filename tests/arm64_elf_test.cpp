#include "arm64_elf.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

using tvbox::Arm64Elf;
using Bytes = std::vector<uint8_t>;
static void check(bool ok, const char *reason) {
  if (!ok)
    throw std::runtime_error(reason);
}
static void put(Bytes &b, size_t offset, uint64_t value, unsigned width = 8) {
  for (unsigned i = 0; i < width; ++i)
    b.at(offset + i) = uint8_t(value >> (8 * i));
}
// Sectionless image, nonidentity virtual address mapping, GNU hash only.
static Bytes fixture() {
  Bytes b(640);
  std::copy_n("\177ELF\2\1\1", 7, b.begin());
  put(b, 16, 3, 2);
  put(b, 18, 183, 2);
  put(b, 20, 1, 4);
  put(b, 32, 64);
  put(b, 52, 64, 2);
  put(b, 54, 56, 2);
  put(b, 56, 2, 2);
  auto segment = [&](size_t p, unsigned type, size_t off, size_t file,
                     size_t mem) {
    put(b, p, type, 4);
    put(b, p + 4, 5, 4);
    put(b, p + 8, off);
    put(b, p + 16, 4096 + off);
    put(b, p + 32, file);
    put(b, p + 40, mem);
    put(b, p + 48, 8);
  };
  segment(64, 1, 0, 640, 704);
  segment(120, 2, 176, 176, 176);
  size_t at = 176;
  auto tag = [&](uint64_t t, uint64_t v) {
    put(b, at, t);
    put(b, at + 8, v);
    at += 16;
  };
  tag(0x6ffffef5, 4096 + 352);
  tag(5, 4096 + 480);
  tag(10, 16);
  tag(6, 4096 + 400);
  tag(11, 24);
  tag(7, 4096 + 496);
  tag(8, 24);
  tag(9, 24);
  tag(25, 4096 + 520);
  tag(27, 8);
  tag(0, 0);
  put(b, 352, 1, 4);
  put(b, 356, 2, 4);
  put(b, 360, 1, 4);
  put(b, 376, 2, 4);
  put(b, 380, 1, 4);
  put(b, 424, 1, 4);
  put(b, 448, 5, 4);
  put(b, 454, 1, 2);
  put(b, 456, 4096 + 600);
  std::copy_n("\0imp\0JNI_OnLoad", 16, b.begin() + 480);
  put(b, 496, 4096 + 520);
  put(b, 504, 1027);
  put(b, 512, 4096 + 600);
  return b;
}
static void self_test() {
  auto bytes = fixture();
  Arm64Elf elf(bytes);
  check(elf.loads().size() == 1 && elf.symbols().size() == 3 &&
            elf.name(2) == "JNI_OnLoad" && elf.imports().size() == 1 &&
            elf.name(elf.imports()[0]) == "imp",
        "GNU symbols");
  check(elf.relocations().size() == 1 && elf.relocations()[0].addend == 4696 &&
            elf.init_array().size() == 1,
        "RELA and init array");
  check(elf.file_offset(4735, 1) == 639 && !elf.read(4735, 2) &&
            !elf.read(4736, 1) && !elf.read(UINT64_MAX, 2) &&
            !elf.read(4100, 1, 2),
        "read boundaries");
  for (auto mutation :
       std::vector<std::pair<size_t, uint64_t>>{{32, UINT64_MAX},
                                                {96, 641},
                                                {184, UINT64_MAX},
                                                {336, 1},
                                                {216, 640},
                                                {448, 16},
                                                {496, 9999},
                                                {496, 4799},
                                                {504, uint64_t(3) << 32},
                                                {312, 4736},
                                                {328, 7}}) {
    auto bad = bytes;
    put(bad, mutation.first, mutation.second);
    try {
      Arm64Elf unexpected(std::move(bad));
    } catch (const std::runtime_error &) {
      continue;
    }
    throw std::runtime_error("accepted invalid field at " +
                             std::to_string(mutation.first));
  }
  std::cout << "synthetic checks passed\n";
}
static void inspect(const char *file) {
  std::ifstream stream(file, std::ios::binary);
  check(bool(stream), "open sample");
  Bytes b{std::istreambuf_iterator<char>(stream), {}};
  Arm64Elf e(std::move(b));
  std::cout << file << " LOAD=" << e.loads().size()
            << " dynsym=" << e.symbols().size()
            << " imports=" << e.imports().size()
            << " RELA=" << e.relocations().size()
            << " init_slots=" << e.init_array().size() << '\n';
  bool found = false;
  for (size_t i = 0; i < e.symbols().size(); ++i)
    if (e.name(i) == "JNI_OnLoad" && e.symbols()[i].section) {
      auto &s = e.symbols()[i];
      check(e.read(s.value, std::max<uint64_t>(4, s.size), 5),
            "JNI_OnLoad RX range");
      std::cout << "JNI_OnLoad VA=0x" << std::hex << s.value << " file=0x"
                << *e.file_offset(s.value, 4) << std::dec << " size=" << s.size
                << '\n';
      found = true;
    }
  check(found, "missing JNI_OnLoad");
  if (e.init())
    std::cout << "DT_INIT=0x" << std::hex << *e.init() << std::dec << '\n';
  for (auto slot : e.init_array()) {
    auto target = slot.raw_value;
    for (auto &r : e.relocations())
      if (r.target == slot.va) {
        check(r.type == 1027 && !r.symbol && r.addend >= 0,
              "expected relative ctor slot");
        target = uint64_t(r.addend);
      }
    check(e.read(target, 4, 5), "constructor RX range");
    std::cout << "init slot=0x" << std::hex << slot.va << " target=0x" << target
              << std::dec << '\n';
  }
}
int main(int argc, char **argv) {
  try {
    self_test();
    for (int i = 1; i < argc; ++i)
      inspect(argv[i]);
  } catch (const std::exception &ex) {
    std::cerr << ex.what() << '\n';
    return 1;
  }
}
