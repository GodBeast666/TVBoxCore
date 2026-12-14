#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace tvbox {

struct Arm64Load {
  uint64_t offset, va, file_size, memory_size, alignment;
  uint32_t flags; // ELF PF_R=4, PF_W=2, PF_X=1
};
struct Arm64Symbol {
  uint32_t name_offset;
  uint8_t info, other;
  uint16_t section;
  uint64_t value, size;
};
struct Arm64Rela {
  uint64_t target;
  uint32_t type, symbol;
  int64_t addend;
  bool plt;
};
struct Arm64InitSlot {
  uint64_t va, raw_value; // On-disk word; relocations are exposed separately.
};

// Owns the file bytes. All addresses are link-time virtual addresses.
class Arm64Elf {
public:
  // Throws std::runtime_error for malformed or unsupported module metadata.
  explicit Arm64Elf(std::vector<uint8_t> bytes);
  const auto &loads() const { return loads_; }
  const auto &symbols() const { return symbols_; }
  size_t needed_count() const { return needed_names_.size(); }
  std::string_view needed(size_t index) const; // DT_NEEDED library names
  const auto &imports() const {
    return imports_;
  } // indices of named SHN_UNDEF symbols
  const auto &relocations() const { return relocations_; }
  const auto &init_array() const { return init_array_; }
  std::optional<uint64_t> init() const { return init_; } // DT_INIT
  std::string_view name(size_t symbol_index) const;
  // Nonempty, file-backed range in one PT_LOAD with all requested flags.
  std::optional<size_t> file_offset(uint64_t va, uint64_t length,
                                    uint32_t flags = 4) const;
  const uint8_t *read(uint64_t va, uint64_t length, uint32_t flags = 4) const;

private:
  std::vector<uint8_t> bytes_;
  std::vector<Arm64Load> loads_;
  std::vector<Arm64Symbol> symbols_;
  std::vector<size_t> imports_;
  std::vector<uint64_t> needed_names_;
  std::vector<Arm64Rela> relocations_;
  std::vector<Arm64InitSlot> init_array_;
  std::optional<uint64_t> init_;
  size_t strings_ = 0;
};
} // namespace tvbox
