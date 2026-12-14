#include "arm64_elf.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <map>
#include <stdexcept>
#include <utility>

namespace tvbox {
namespace {
using U = uint64_t;
void require(bool ok, const char *why) {
  if (!ok)
    throw std::runtime_error(why);
}
bool fits(U offset, U length, U limit) {
  return offset <= limit && length <= limit - offset;
}
U add(U a, U b) {
  require(fits(a, b, UINT64_MAX), "ELF address overflow");
  return a + b;
}
U le(const uint8_t *p, unsigned width) {
  U value = 0;
  for (unsigned i = 0; i < width; ++i)
    value |= U(p[i]) << (8 * i);
  return value;
}
enum Tag : U {
  Null = 0,
  Needed = 1,
  PltSize = 2,
  Hash = 4,
  StrTab = 5,
  SymTab = 6,
  Rela = 7,
  RelaSize = 8,
  RelaEnt = 9,
  StrSize = 10,
  SymEnt = 11,
  Init = 12,
  PltRel = 20,
  JmpRel = 23,
  InitArray = 25,
  InitArraySize = 27,
  GnuHash = 0x6ffffef5
};
} // namespace

std::optional<size_t> Arm64Elf::file_offset(U va, U length,
                                            uint32_t flags) const {
  if (!length)
    return {};
  const auto next = std::upper_bound(
      loads_.begin(), loads_.end(), va,
      [](U address, const Arm64Load &load) { return address < load.va; });
  if (next == loads_.begin())
    return {};
  const auto &load = *std::prev(next);
  if ((load.flags & flags) != flags ||
      !fits(va - load.va, length, load.file_size))
    return {};
  return static_cast<size_t>(load.offset + (va - load.va));
}
const uint8_t *Arm64Elf::read(U va, U length, uint32_t flags) const {
  auto offset = file_offset(va, length, flags);
  return offset ? bytes_.data() + *offset : nullptr;
}
std::string_view Arm64Elf::name(size_t index) const {
  return reinterpret_cast<const char *>(bytes_.data() + strings_ +
                                        symbols_.at(index).name_offset);
}

std::string_view Arm64Elf::needed(size_t index) const {
  return reinterpret_cast<const char *>(bytes_.data() + strings_ +
                                        needed_names_.at(index));
}

Arm64Elf::Arm64Elf(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {
  const auto *h = bytes_.data();
  require(bytes_.size() >= 64 && std::memcmp(h, "\177ELF\2\1\1", 7) == 0,
          "expected little-endian ELF64");
  require(le(h + 16, 2) == 3 && le(h + 18, 2) == 183 && le(h + 20, 4) == 1 &&
              le(h + 52, 2) == 64,
          "expected AArch64 ET_DYN");
  U ph = le(h + 32, 8), count = le(h + 56, 2);
  require(count && count != 65535 && le(h + 54, 2) == 56 &&
              fits(ph, count * 56, bytes_.size()),
          "invalid program header table");
  std::optional<Arm64Load> dynamic;
  for (U i = 0; i < count; ++i) {
    const auto *p = h + ph + i * 56;
    U type = le(p, 4);
    if (type != 1 && type != 2)
      continue;
    Arm64Load seg{le(p + 8, 8),  le(p + 16, 8),
                  le(p + 32, 8), le(p + 40, 8),
                  le(p + 48, 8), static_cast<uint32_t>(le(p + 4, 4))};
    require(fits(seg.offset, seg.file_size, bytes_.size()) &&
                seg.file_size <= seg.memory_size &&
                fits(seg.va, seg.memory_size, UINT64_MAX),
            "invalid segment extent");
    if (type == 2) {
      require(!dynamic, "duplicate PT_DYNAMIC");
      dynamic = seg;
    } else {
      U mask = seg.alignment ? seg.alignment - 1 : 0;
      require(!(seg.alignment & mask) && !((seg.va ^ seg.offset) & mask),
              "invalid LOAD alignment");
      if (seg.memory_size)
        loads_.push_back(seg);
    }
  }
  std::sort(loads_.begin(), loads_.end(),
            [](const auto &a, const auto &b) { return a.va < b.va; });
  for (size_t i = 1; i < loads_.size(); ++i)
    require(loads_[i - 1].va + loads_[i - 1].memory_size <= loads_[i].va,
            "overlapping LOADs");
  require(dynamic && dynamic->file_size % 16 == 0 &&
              file_offset(dynamic->va, dynamic->file_size) == dynamic->offset,
          "invalid PT_DYNAMIC mapping");
  auto table = [&](U va, U length) {
    auto p = read(va, length);
    require(p != nullptr, "dynamic metadata outside readable file bytes");
    return p;
  };
  std::map<U, U> tags;
  bool terminated = false;
  for (U i = 0; i < dynamic->file_size; i += 16) {
    const auto *p = h + dynamic->offset + i;
    U tag = le(p, 8), value = le(p + 8, 8);
    if (tag == Null) {
      terminated = true;
      break;
    }
    switch (tag) {
    case Needed:
      needed_names_.push_back(value);
      break;
    case 17:
    case 18:
    case 35:
    case 36:
    case 0x6000000f:
    case 0x60000011:
    case 0x6fffe000:
      throw std::runtime_error(
          "REL, RELR or packed relocation encoding unsupported");
    case Hash:
    case GnuHash:
    case StrTab:
    case StrSize:
    case SymTab:
    case SymEnt:
    case Init:
    case InitArray:
    case InitArraySize:
    case Rela:
    case RelaSize:
    case RelaEnt:
    case JmpRel:
    case PltSize:
    case PltRel:
      require(tags.emplace(tag, value).second, "duplicate dynamic table tag");
    }
  }
  require(terminated, "unterminated PT_DYNAMIC");
  auto get = [&](Tag tag) {
    auto it = tags.find(tag);
    require(it != tags.end(), "missing required dynamic tag");
    return it->second;
  };
  U n = 0;
  if (tags.count(Hash)) {
    const auto *p = table(get(Hash), 8);
    U buckets = le(p, 4);
    n = le(p + 4, 4);
    require(buckets && n, "empty SysV hash dimensions");
    table(get(Hash), 8 + 4 * (buckets + n));
  } else {
    U va = get(GnuHash);
    const auto *p = table(va, 16);
    U buckets = le(p, 4), first = le(p + 4, 4), bloom = le(p + 8, 4);
    require(buckets && bloom && !(bloom & (bloom - 1)),
            "invalid GNU hash dimensions");
    U header = 16 + 8 * bloom + 4 * buckets;
    p = table(va, header) + 16 + 8 * bloom;
    U last = 0;
    for (U i = 0; i < buckets; ++i) {
      U bucket = le(p + 4 * i, 4);
      require(bucket == 0 || bucket >= first, "invalid GNU hash bucket");
      last = std::max(last, bucket);
    }
    n = first;
    if (last) {
      U chain = add(va, header);
      n = last;
      while (!(le(table(add(chain, 4 * (n++ - first)), 4), 4) & 1)) {
      }
    }
  }
  require(n && n <= bytes_.size() / 24 && get(SymEnt) == 24,
          "invalid dynamic symbol count or stride");
  const auto *syms = table(get(SymTab), 24 * n);
  U strsz = get(StrSize);
  const auto *strings = table(get(StrTab), strsz);
  require(strings[0] == 0 && strings[strsz - 1] == 0,
          "unterminated dynamic string table");
  strings_ = static_cast<size_t>(strings - h);
  for (U offset : needed_names_)
    require(offset < strsz, "invalid DT_NEEDED name");
  for (U i = 0; i < n; ++i) {
    const auto *p = syms + 24 * i;
    Arm64Symbol sym{
        static_cast<uint32_t>(le(p, 4)),     p[4],         p[5],
        static_cast<uint16_t>(le(p + 6, 2)), le(p + 8, 8), le(p + 16, 8)};
    require(sym.name_offset < strsz, "invalid symbol name offset");
    symbols_.push_back(sym);
    if (!sym.section && strings[sym.name_offset])
      imports_.push_back(i);
  }
  auto relas = [&](Tag address, Tag size, bool plt) {
    if (!tags.count(address) && !tags.count(size))
      return;
    U length = get(size), va = get(address);
    require(length % 24 == 0 &&
                (plt ? get(PltRel) == Rela : get(RelaEnt) == 24),
            "invalid RELA format");
    if (!length)
      return;
    const auto *p = table(va, length);
    for (U i = 0; i < length; i += 24) {
      U target = le(p + i, 8), bits = le(p + i + 16, 8);
      uint32_t type = static_cast<uint32_t>(le(p + i + 8, 4)),
               symbol = static_cast<uint32_t>(le(p + i + 12, 4));
      require(symbol < n, "invalid relocation symbol index");
      if (type) {
        auto next =
            std::upper_bound(loads_.begin(), loads_.end(), target,
                             [](U a, const Arm64Load &l) { return a < l.va; });
        // Standard AArch64 data relocations. For unknown relocation types
        // validate the address only; no relocation writes are performed.
        U width = 1;
        switch (type) {
        case 257:
        case 260:
        case 1025:
        case 1026:
        case 1027:
        case 1028:
        case 1029:
        case 1030:
        case 1032:
          width = 8;
          break;
        case 258:
        case 261:
          width = 4;
          break;
        case 259:
        case 262:
          width = 2;
          break;
        case 1031:
          width = 16;
          break;
        }
        require(next != loads_.begin() &&
                    fits(target - std::prev(next)->va, width,
                         std::prev(next)->memory_size),
                "relocation target outside LOAD memory");
      }
      int64_t addend;
      std::memcpy(&addend, &bits, 8);
      relocations_.push_back({target, type, symbol, addend, plt});
    }
  };
  relas(Rela, RelaSize, false);
  relas(JmpRel, PltSize, true);
  if (tags.count(Init) && get(Init)) {
    init_ = get(Init);
    require(read(*init_, 4, 1), "DT_INIT outside executable file bytes");
  }
  if (tags.count(InitArray) || tags.count(InitArraySize)) {
    U va = get(InitArray), length = get(InitArraySize);
    require(length % 8 == 0, "invalid init array size");
    if (length) {
      const auto *p = table(va, length);
      for (U i = 0; i < length; i += 8)
        init_array_.push_back({va + i, le(p + i, 8)});
    }
  }
}
} // namespace tvbox
