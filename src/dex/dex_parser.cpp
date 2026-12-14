#include "utils/logger.h"
#include "dex/dex_parser.h"

#include <cstring>
#include <fstream>
#include <utility>

#include "dex/dex_utils.h"
#include "dex/cache_format.h"

namespace tvbox {

static_assert(sizeof(DexHeader) == 0x70, "DexHeader 必须为 112 字节");
static_assert(sizeof(DexClassDef) == 0x20, "DexClassDef 必须为 32 字节");

namespace {

// DEX 代码项按 4 字节对齐，因此 insns 指针天然满足 uint16_t 对齐要求。
constexpr uint16_t CODE_ITEM_HEADER_SIZE = 16;
constexpr uint16_t kCallSiteIds = 0x0007;
constexpr uint16_t kMethodHandles = 0x0008;

// 带边界检查的 uleb128 读取
bool readUleb128(const uint8_t*& p, const uint8_t* end, uint32_t& value) {
    uint32_t result = 0;
    int shift = 0;

    while (p < end) {
        uint8_t byte = *p++;
        if (shift < 32) {
            result |= static_cast<uint32_t>(byte & 0x7F) << shift;
        }
        shift += 7;
        if ((byte & 0x80) == 0) {
            value = result;
            return true;
        }
        if (shift > 35) break;   // 异常编码，防止死循环
    }

    value = 0;
    return false;
}

} // namespace

// ============================================================================
// 生命周期
// ============================================================================

DexFile::DexFile() = default;
DexFile::~DexFile() = default;

DexFile::DexFile(DexFile&&) noexcept = default;
DexFile& DexFile::operator=(DexFile&&) noexcept = default;

void DexFile::clear() {
    data_.clear();
    header_ = DexHeader{};
    parsed_ = false;
    last_error_.clear();

    strings_.clear();
    type_descriptor_idx_.clear();
    type_names_.clear();
    protos_.clear();
    fields_.clear();
    methods_.clear();
    call_site_offsets_.clear();
    method_handles_.clear();
    class_defs_.clear();
    class_data_.clear();
    method_access_flags_.clear();
    method_code_off_.clear();
    class_def_by_name_.clear();
    class_info_cache_.clear();
    method_info_cache_.clear();
}

// ============================================================================
// 加载
// ============================================================================

bool DexFile::loadFromMemory(std::vector<uint8_t> data) {
    data_ = std::move(data);
    return parse();
}

bool DexFile::loadFromMemory(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) {
        clear();
        return fail("DEX 数据为空");
    }
    data_.assign(data, data + size);
    return parse();
}

bool DexFile::loadFromFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        clear();
        return fail("无法打开文件：" + path);
    }

    std::streamsize size = file.tellg();
    if (size <= 0) {
        clear();
        return fail("文件为空：" + path);
    }

    data_.resize(static_cast<size_t>(size));
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(data_.data()), size)) {
        clear();
        return fail("读取文件失败：" + path);
    }
    file.close();

    return parse();
}

// ============================================================================
// 解析主流程
// ============================================================================

bool DexFile::parse() {
    return parseTables(nullptr);
}

bool DexFile::loadIndexed(std::vector<uint8_t> data, std::string_view index) {
    data_ = std::move(data);
    return parseTables(&index);
}

void DexFile::writeIndex(std::string& out) const {
    for (const auto& text : strings_) cache_format::appendBlock(out, text);
    for (const auto& cls : class_data_) {
        cache_format::appendVector(out, cls.static_fields);
        cache_format::appendVector(out, cls.instance_fields);
        cache_format::appendVector(out, cls.direct_methods);
        cache_format::appendVector(out, cls.virtual_methods);
    }
}

bool DexFile::parseTables(std::string_view* index) {
    parsed_ = false;
    last_error_.clear();
    header_ = DexHeader{};

    strings_.clear();
    type_descriptor_idx_.clear();
    type_names_.clear();
    protos_.clear();
    fields_.clear();
    methods_.clear();
    call_site_offsets_.clear();
    method_handles_.clear();
    class_defs_.clear();
    class_data_.clear();
    method_access_flags_.clear();
    method_code_off_.clear();
    class_def_by_name_.clear();
    class_info_cache_.clear();
    method_info_cache_.clear();

    if (data_.size() < sizeof(DexHeader)) {
        return fail("DEX 数据不足 112 字节");
    }

    std::memcpy(&header_, data_.data(), sizeof(DexHeader));

    if (!header_.isValid()) {
        return fail("DEX 魔数无效（应以 \"dex\\n\" 开头）");
    }
    if (header_.endian_tag == REVERSE_ENDIAN_CONSTANT) {
        return fail("不支持大端字节序的 DEX");
    }
    if (header_.endian_tag != ENDIAN_CONSTANT) {
        return fail("DEX endian_tag 无效");
    }
    if (header_.header_size < sizeof(DexHeader)) {
        return fail("DEX header_size 无效");
    }
    if (header_.file_size > data_.size()) {
        return fail("DEX 文件被截断（file_size 大于实际数据长度）");
    }

    if (index) {
        if (header_.string_ids_size > 0x1000000 || header_.string_ids_size > index->size()/4 ||
            !checkRange(header_.string_ids_off, size_t(header_.string_ids_size)*4)) return false;
        strings_.reserve(header_.string_ids_size);
        for (uint32_t i = 0; i < header_.string_ids_size; ++i) {
            std::string_view text;
            if (!cache_format::takeBlock(*index, text)) return false;
            strings_.emplace_back(text);
        }
    } else if (!parseStrings()) return false;
    if (!parseTypes()) return false;
    if (!parseProtos()) return false;
    if (!parseFields()) return false;
    if (!parseMethods()) return false;
    if (!parseClassDefs(index == nullptr)) return false;
    if (index) {
        for (auto& cls : class_data_) {
            if (!cache_format::takeVector(*index, cls.static_fields, fields_.size()) ||
                !cache_format::takeVector(*index, cls.instance_fields, fields_.size()) ||
                !cache_format::takeVector(*index, cls.direct_methods, methods_.size()) ||
                !cache_format::takeVector(*index, cls.virtual_methods, methods_.size())) return false;
            cls.parsed = true;
            for (const auto* members : {&cls.direct_methods, &cls.virtual_methods}) {
                for (const auto& m : *members) {
                    if (m.method_idx >= methods_.size()) return false;
                    method_access_flags_[m.method_idx] = m.access_flags;
                    method_code_off_[m.method_idx] = m.code_off;
                }
            }
        }
        if (!index->empty()) return false;
    }
    if (version() >= 38 && !parseDynamicTables()) return false;

    class_info_cache_.resize(class_defs_.size());
    method_info_cache_.resize(methods_.size());
    parsed_ = true;
    return true;
}

bool DexFile::parseDynamicTables() {
    const size_t map = header_.map_off;
    if (!checkRange(map, 4) || map == 0) return fail("Invalid DEX map_list");
    const size_t count = readU4(map);
    if (count > (data_.size() - map - 4) / 12) return fail("Truncated DEX map_list");
    for (size_t i = 0; i < count; ++i) {
        const size_t item = map + 4 + i * 12;
        const uint16_t type = readU2(item);
        if (type != kCallSiteIds && type != kMethodHandles) continue;
        const size_t size = readU4(item + 4);
        const size_t offset = readU4(item + 8);
        const size_t width = type == kCallSiteIds ? 4 : 8;
        if (size > 65536 || !checkRange(offset, size * width)) return fail("Invalid DEX dynamic table");
        for (size_t j = 0; j < size; ++j) {
            const size_t entry = offset + j * width;
            if (type == kCallSiteIds) {
                call_site_offsets_.push_back(readU4(entry));
            } else {
                const auto kind = static_cast<MethodHandleKind>(readU2(entry));
                const uint32_t index = readU2(entry + 4);
                if (kind > MethodHandleKind::Interface ||
                    index >= (kind < MethodHandleKind::Static ? fieldCount() : methodCount())) {
                    return fail("Invalid DEX method handle");
                }
                method_handles_.push_back({kind, index});
            }
        }
    }
    return true;
}

std::string MethodPrototype::descriptor() const {
    std::string out = "(";
    for (const auto& parameter : parameters) out += parameter;
    return out + ")" + return_type;
}

bool DexFile::getPrototype(uint32_t index, MethodPrototype& out) const {
    if (index >= protos_.size()) return false;
    const auto& proto = protos_[index];
    MethodPrototype result;
    result.return_type = getType(proto.return_type_idx);
    if (result.return_type.empty() || (proto.parameters_off != 0 &&
        !readTypeList(proto.parameters_off, result.parameters))) return false;
    for (const auto& parameter : result.parameters) {
        if (parameter.empty() || parameter == "V") return false;
    }
    out = std::move(result);
    return true;
}

bool DexFile::getMethodHandle(uint32_t index, DexMethodHandle& out) const {
    if (index >= method_handles_.size()) return false;
    out = method_handles_[index];
    return true;
}

bool DexFile::readConstant(const uint8_t*& cursor, const uint8_t* end, DexConstant& out) const {
    if (cursor == end) return false;
    const uint8_t header = *cursor++;
    const auto kind = static_cast<DexConstantKind>(header & 31);
    const unsigned arg = header >> 5;
    if (kind == DexConstantKind::Null || kind == DexConstantKind::Boolean) {
        if (arg > (kind == DexConstantKind::Boolean ? 1u : 0u)) return false;
        out = {kind, arg};
        return true;
    }
    unsigned max_arg = 3;
    bool signed_value = false;
    switch (kind) {
        case DexConstantKind::Byte: max_arg = 0; signed_value = true; break;
        case DexConstantKind::Short: max_arg = 1; signed_value = true; break;
        case DexConstantKind::Char: max_arg = 1; break;
        case DexConstantKind::Int: signed_value = true; break;
        case DexConstantKind::Long: max_arg = 7; signed_value = true; break;
        case DexConstantKind::Double: max_arg = 7; break;
        case DexConstantKind::Float:
        case DexConstantKind::MethodType:
        case DexConstantKind::MethodHandle:
        case DexConstantKind::String:
        case DexConstantKind::Enum:
        case DexConstantKind::Method:
        case DexConstantKind::Type: break;
        default: return false;
    }
    const unsigned width = arg + 1;
    if (arg > max_arg || width > static_cast<size_t>(end - cursor)) return false;
    uint64_t bits = 0;
    for (unsigned byte = 0; byte < width; ++byte) bits |= uint64_t(*cursor++) << (8 * byte);
    if (kind == DexConstantKind::Float || kind == DexConstantKind::Double) {
        bits <<= (max_arg - arg) * 8;
    } else if (signed_value && width < 8 && (bits & (uint64_t{1} << (width * 8 - 1)))) {
        bits |= ~uint64_t{0} << (8 * width);
    }
    if ((kind == DexConstantKind::String && bits >= stringCount()) ||
        (kind == DexConstantKind::Enum && bits >= fieldCount()) ||
        (kind == DexConstantKind::Method && bits >= methodCount()) ||
        (kind == DexConstantKind::MethodType && bits >= protoCount()) ||
        (kind == DexConstantKind::MethodHandle && bits >= method_handles_.size()) ||
        (kind == DexConstantKind::Type && bits >= typeCount())) return false;
    out = {kind, bits};
    return true;
}

bool DexFile::getCallSite(uint32_t index, DexCallSite& out) const {
    if (index >= call_site_offsets_.size()) return false;
    const size_t offset = call_site_offsets_[index];
    if (!checkRange(offset, 1)) return false;
    const uint8_t* cursor = data_.data() + offset;
    const uint8_t* end = data_.data() + data_.size();
    uint32_t count = 0;
    if (!readUleb128(cursor, end, count) || count < 3 || count > static_cast<size_t>(end - cursor)) return false;
    std::vector<DexConstant> values;
    for (uint32_t i = 0; i < count; ++i) {
        DexConstant value{};
        if (!readConstant(cursor, end, value)) return false;
        values.push_back(value);
    }
    if (values[0].kind != DexConstantKind::MethodHandle || values[1].kind != DexConstantKind::String ||
        values[2].kind != DexConstantKind::MethodType) return false;
    DexCallSite result;
    result.bootstrap_index = static_cast<uint32_t>(values[0].bits);
    result.name = getString(static_cast<uint32_t>(values[1].bits));
    if (!getPrototype(static_cast<uint32_t>(values[2].bits), result.prototype)) return false;
    result.constants.assign(values.begin() + 3, values.end());
    out = std::move(result);
    return true;
}

bool DexFile::parseStrings() {
    const uint32_t count = header_.string_ids_size;
    if (count == 0) return true;

    if (count > 0x1000000) {
        return fail("string_ids 数量异常");
    }
    if (!checkRange(header_.string_ids_off, static_cast<size_t>(count) * 4)) {
        return fail("string_ids 表越界");
    }

    strings_.resize(count);
    const uint8_t* base = data_.data();
    const uint8_t* end = base + data_.size();

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = readU4(static_cast<size_t>(header_.string_ids_off) + static_cast<size_t>(i) * 4);
        if (off >= data_.size()) {
            continue;   // 容错：保留空串
        }

        const uint8_t* p = base + off;
        uint32_t utf16_len = 0;
        if (!readUleb128(p, end, utf16_len)) {
            continue;
        }
        strings_[i] = Mutf8::decode(p, static_cast<size_t>(end - p));
    }

    return true;
}

bool DexFile::parseTypes() {
    const uint32_t count = header_.type_ids_size;
    if (count == 0) return true;

    if (count > 0x10000) {
        return fail("type_ids 数量超出 65535 上限");
    }
    if (!checkRange(header_.type_ids_off, static_cast<size_t>(count) * 4)) {
        return fail("type_ids 表越界");
    }

    type_descriptor_idx_.resize(count);
    type_names_.resize(count);

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t descriptor_idx =
            readU4(static_cast<size_t>(header_.type_ids_off) + static_cast<size_t>(i) * 4);
        type_descriptor_idx_[i] = descriptor_idx;
        type_names_[i] = getString(descriptor_idx);
    }

    return true;
}

bool DexFile::parseProtos() {
    const uint32_t count = header_.proto_ids_size;
    if (count == 0) return true;

    if (!checkRange(header_.proto_ids_off, static_cast<size_t>(count) * 12)) {
        return fail("proto_ids 表越界");
    }

    protos_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        size_t off = static_cast<size_t>(header_.proto_ids_off) + static_cast<size_t>(i) * 12;
        protos_[i].shorty_idx = readU4(off);
        protos_[i].return_type_idx = readU4(off + 4);
        protos_[i].parameters_off = readU4(off + 8);
    }

    return true;
}

bool DexFile::parseFields() {
    const uint32_t count = header_.field_ids_size;
    if (count == 0) return true;

    if (!checkRange(header_.field_ids_off, static_cast<size_t>(count) * 8)) {
        return fail("field_ids 表越界");
    }

    fields_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        size_t off = static_cast<size_t>(header_.field_ids_off) + static_cast<size_t>(i) * 8;
        fields_[i].class_idx = readU2(off);
        fields_[i].type_idx = readU2(off + 2);
        fields_[i].name_idx = readU4(off + 4);
    }

    return true;
}

bool DexFile::parseMethods() {
    const uint32_t count = header_.method_ids_size;
    if (count == 0) return true;

    if (!checkRange(header_.method_ids_off, static_cast<size_t>(count) * 8)) {
        return fail("method_ids 表越界");
    }

    methods_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        size_t off = static_cast<size_t>(header_.method_ids_off) + static_cast<size_t>(i) * 8;
        methods_[i].class_idx = readU2(off);
        methods_[i].proto_idx = readU2(off + 2);
        methods_[i].name_idx = readU4(off + 4);
    }

    method_access_flags_.assign(count, 0);
    method_code_off_.assign(count, 0);

    return true;
}

bool DexFile::parseClassDefs(bool decode_members) {
    const uint32_t count = header_.class_defs_size;
    if (count == 0) return true;

    if (!checkRange(header_.class_defs_off, static_cast<size_t>(count) * 32)) {
        return fail("class_defs 表越界");
    }

    class_defs_.resize(count);
    class_data_.resize(count);

    for (uint32_t i = 0; i < count; ++i) {
        size_t off = static_cast<size_t>(header_.class_defs_off) + static_cast<size_t>(i) * 32;
        DexClassDef& def = class_defs_[i];
        def.class_idx = readU4(off);
        def.access_flags = readU4(off + 4);
        def.superclass_idx = readU4(off + 8);
        def.interfaces_off = readU4(off + 12);
        def.source_file_idx = readU4(off + 16);
        def.annotations_off = readU4(off + 20);
        def.class_data_off = readU4(off + 24);
        def.static_values_off = readU4(off + 28);

        const std::string& name = getType(def.class_idx);
        if (!name.empty()) {
            class_def_by_name_.emplace(name, i);
        }
    }

    // 单遍解析全部 class_data：只记录紧凑结构，字符串留到按需构建时再生成。
    if (!decode_members) return true;
    for (uint32_t i = 0; i < count; ++i) {
        parseClassData(i);
    }

    return true;
}

void DexFile::parseClassData(uint32_t class_def_idx) {
    ClassData& out = class_data_[class_def_idx];
    out = ClassData();
    out.parsed = true;

    const uint32_t data_off = class_defs_[class_def_idx].class_data_off;
    if (data_off == 0 || data_off >= data_.size()) {
        return;     // 无类数据（如接口、标记类）
    }

    const uint8_t* p = data_.data() + data_off;
    const uint8_t* end = data_.data() + data_.size();

    uint32_t static_fields_size = 0;
    uint32_t instance_fields_size = 0;
    uint32_t direct_methods_size = 0;
    uint32_t virtual_methods_size = 0;

    if (!readUleb128(p, end, static_fields_size) ||
        !readUleb128(p, end, instance_fields_size) ||
        !readUleb128(p, end, direct_methods_size) ||
        !readUleb128(p, end, virtual_methods_size)) {
        return;     // 类数据损坏，保持为空
    }

    // 防御异常值：单个类的字段/方法数不可能超过 DEX 全局表大小
    const uint32_t max_fields = static_cast<uint32_t>(fields_.size());
    const uint32_t max_methods = static_cast<uint32_t>(methods_.size());
    if (static_fields_size > max_fields || instance_fields_size > max_fields ||
        direct_methods_size > max_methods || virtual_methods_size > max_methods) {
        return;
    }

    // ---- 静态字段 ----
    uint32_t field_idx = 0;
    out.static_fields.reserve(static_fields_size);
    for (uint32_t i = 0; i < static_fields_size; ++i) {
        uint32_t diff = 0;
        uint32_t flags = 0;
        if (!readUleb128(p, end, diff) || !readUleb128(p, end, flags)) return;
        field_idx += diff;
        out.static_fields.push_back({field_idx, flags});
    }

    // ---- 实例字段 ----
    field_idx = 0;
    out.instance_fields.reserve(instance_fields_size);
    for (uint32_t i = 0; i < instance_fields_size; ++i) {
        uint32_t diff = 0;
        uint32_t flags = 0;
        if (!readUleb128(p, end, diff) || !readUleb128(p, end, flags)) return;
        field_idx += diff;
        out.instance_fields.push_back({field_idx, flags});
    }

    // ---- 直接方法 ----
    uint32_t method_idx = 0;
    out.direct_methods.reserve(direct_methods_size);
    for (uint32_t i = 0; i < direct_methods_size; ++i) {
        uint32_t diff = 0;
        uint32_t flags = 0;
        uint32_t code_off = 0;
        if (!readUleb128(p, end, diff) || !readUleb128(p, end, flags) ||
            !readUleb128(p, end, code_off)) {
            return;
        }
        method_idx += diff;
        out.direct_methods.push_back({method_idx, flags, code_off});

        if (method_idx < method_access_flags_.size()) {
            method_access_flags_[method_idx] = flags;
            method_code_off_[method_idx] = code_off;
        }
    }

    // ---- 虚方法 ----
    method_idx = 0;
    out.virtual_methods.reserve(virtual_methods_size);
    for (uint32_t i = 0; i < virtual_methods_size; ++i) {
        uint32_t diff = 0;
        uint32_t flags = 0;
        uint32_t code_off = 0;
        if (!readUleb128(p, end, diff) || !readUleb128(p, end, flags) ||
            !readUleb128(p, end, code_off)) {
            return;
        }
        method_idx += diff;
        out.virtual_methods.push_back({method_idx, flags, code_off});

        if (method_idx < method_access_flags_.size()) {
            method_access_flags_[method_idx] = flags;
            method_code_off_[method_idx] = code_off;
        }
    }
}

// ============================================================================
// 基础查询
// ============================================================================

const std::string& DexFile::getString(uint32_t string_idx) const {
    static const std::string kEmpty;
    if (string_idx >= strings_.size()) return kEmpty;
    return strings_[string_idx];
}

const std::string& DexFile::getType(uint32_t type_idx) const {
    static const std::string kEmpty;
    if (type_idx >= type_names_.size()) return kEmpty;
    return type_names_[type_idx];
}

uint32_t DexFile::findType(const std::string& descriptor) const {
    const std::string normalized = normalizeDescriptor(descriptor);
    for (size_t i = 0; i < type_names_.size(); ++i) {
        if (type_names_[i] == normalized) {
            return static_cast<uint32_t>(i);
        }
    }
    return NO_INDEX;
}

const DexMethodId* DexFile::getMethodId(uint32_t method_idx) const {
    if (method_idx >= methods_.size()) return nullptr;
    return &methods_[method_idx];
}

std::string DexFile::getMethodName(uint32_t method_idx) const {
    if (method_idx >= methods_.size()) return std::string();
    return getString(methods_[method_idx].name_idx);
}

std::string DexFile::getMethodDescriptor(uint32_t method_idx) const {
    if (method_idx >= methods_.size()) return std::string();

    const DexMethodId& mid = methods_[method_idx];
    if (mid.proto_idx >= protos_.size()) return std::string();

    const DexProtoId& proto = protos_[mid.proto_idx];
    std::string descriptor = "(";

    std::vector<std::string> params;
    if (readTypeList(proto.parameters_off, params)) {
        for (const auto& param : params) {
            descriptor += param;
        }
    }
    descriptor += ")";
    descriptor += getType(proto.return_type_idx);

    return descriptor;
}

std::string DexFile::getMethodSignature(uint32_t method_idx) const {
    if (method_idx >= methods_.size()) return std::string();

    const DexMethodId& mid = methods_[method_idx];
    return getType(mid.class_idx) + "->" + getString(mid.name_idx) +
           getMethodDescriptor(method_idx);
}

// ============================================================================
// 方法
// ============================================================================

const MethodInfo* DexFile::getMethod(uint32_t method_idx) const {
    if (!parsed_ || method_idx >= methods_.size()) return nullptr;

    auto& slot = method_info_cache_[method_idx];
    std::call_once(slot.once, [&] { slot.value = buildMethodInfo(method_idx); });
    return slot.value.get();
}

std::unique_ptr<MethodInfo> DexFile::buildMethodInfo(uint32_t method_idx) const {
    if (method_idx >= methods_.size()) return nullptr;

    const DexMethodId& mid = methods_[method_idx];
    if (mid.class_idx >= type_names_.size() || mid.proto_idx >= protos_.size()) {
        return nullptr;
    }

    const DexProtoId& proto = protos_[mid.proto_idx];

    auto info = std::make_unique<MethodInfo>();
    info->method_idx = method_idx;
    info->class_idx = mid.class_idx;
    info->proto_idx = mid.proto_idx;
    info->class_name = getType(mid.class_idx);
    info->name = getString(mid.name_idx);
    info->shorty = getString(proto.shorty_idx);
    info->return_type = getType(proto.return_type_idx);
    info->access_flags = (method_idx < method_access_flags_.size())
                             ? method_access_flags_[method_idx]
                             : 0;
    info->code_off = (method_idx < method_code_off_.size())
                         ? method_code_off_[method_idx]
                         : 0;

    // 方法ID本身不记录类内归属，按 Dalvik 约定由访问标志推断：
    // static / private / 构造方法属于 direct methods，其余为 virtual methods。
    info->is_static = (info->access_flags & ACC_STATIC) != 0;
    info->is_native = (info->access_flags & ACC_NATIVE) != 0;
    info->is_abstract = (info->access_flags & ACC_ABSTRACT) != 0;
    info->is_direct = info->is_static || (info->access_flags & ACC_PRIVATE) != 0 ||
                      info->isConstructor();

    std::vector<std::string> params;
    if (readTypeList(proto.parameters_off, params)) {
        info->parameter_types = std::move(params);
    }

    std::string descriptor = "(";
    for (const auto& param : info->parameter_types) {
        descriptor += param;
    }
    descriptor += ")";
    descriptor += info->return_type;
    info->descriptor = std::move(descriptor);

    return info;
}

uint32_t DexFile::findMethod(const std::string& class_descriptor,
                             const std::string& method_name,
                             const std::string& method_descriptor) const {
    const uint32_t def_idx = findClassIndex(class_descriptor);
    if (def_idx == NO_INDEX) return NO_INDEX;
    return findMethodInClass(def_idx, method_name, method_descriptor);
}

uint32_t DexFile::findMethodInClass(uint32_t class_def_idx,
                                    const std::string& method_name,
                                    const std::string& method_descriptor) const {
    if (class_def_idx >= class_data_.size()) return NO_INDEX;

    const ClassData& data = class_data_[class_def_idx];
    const bool check_desc = !method_descriptor.empty();

    auto match = [&](const RawMethodEntry& entry) -> bool {
        if (entry.method_idx >= methods_.size()) return false;
        if (getString(methods_[entry.method_idx].name_idx) != method_name) return false;
        if (!check_desc) return true;
        const auto* info = getMethod(entry.method_idx);
        return info != nullptr && info->descriptor == method_descriptor;
    };

    for (const auto& entry : data.direct_methods) {
        if (match(entry)) return entry.method_idx;
    }
    for (const auto& entry : data.virtual_methods) {
        if (match(entry)) return entry.method_idx;
    }

    return NO_INDEX;
}

// ============================================================================
// 字段
// ============================================================================

const DexFieldId* DexFile::getFieldId(uint32_t field_idx) const {
    if (field_idx >= fields_.size()) return nullptr;
    return &fields_[field_idx];
}

std::string DexFile::getFieldName(uint32_t field_idx) const {
    if (field_idx >= fields_.size()) return std::string();
    return getString(fields_[field_idx].name_idx);
}

std::string DexFile::getFieldType(uint32_t field_idx) const {
    if (field_idx >= fields_.size()) return std::string();
    return getType(fields_[field_idx].type_idx);
}

std::string DexFile::getFieldClassName(uint32_t field_idx) const {
    if (field_idx >= fields_.size()) return std::string();
    return getType(fields_[field_idx].class_idx);
}

std::vector<std::pair<std::string, DexConstant>> DexFile::staticValues(const ClassInfo& cls) const {
    std::vector<std::pair<std::string, DexConstant>> values;
    if (cls.class_def_idx >= class_defs_.size()) return values;
    const size_t offset = class_defs_[cls.class_def_idx].static_values_off;
    if (offset == 0 || !checkRange(offset, 1)) return values;
    const uint8_t* cursor = data_.data() + offset;
    const uint8_t* end = data_.data() + data_.size();
    uint32_t count = 0;
    if (!readUleb128(cursor, end, count) || count > cls.static_fields.size()) return values;
    for (uint32_t i = 0; i < count; ++i) {
        DexConstant value{};
        if (!readConstant(cursor, end, value)) return {};
        values.emplace_back(cls.static_fields[i].name, value);
    }
    return values;
}

std::string DexFile::fieldAnnotationString(const ClassInfo& cls, uint32_t field_idx,
                                           const std::string& type, const std::string& member) const {
    return annotationString(memberAnnotation(cls, true, field_idx, type, false), member);
}

std::optional<DexAnnotationValue> DexFile::memberAnnotation(const ClassInfo& cls, bool field,
        uint32_t index, const std::string& type, bool runtime_only) const {
    if (cls.class_def_idx >= class_defs_.size()) return {};
    const size_t directory = class_defs_[cls.class_def_idx].annotations_off;
    if (directory == 0 || !checkRange(directory, 16)) return {};
    const size_t fields = readU4(directory + 4);
    const size_t table = directory + 16;
    if (fields > (data_.size() - table) / 8) return {};
    const size_t entries = field ? table : table + fields * 8;
    const size_t count = field ? fields : readU4(directory + 8);
    if (count > (data_.size() - entries) / 8) return {};
    size_t begin = 0;
    size_t end = count;
    while (begin < end) {
        const size_t mid = begin + (end - begin) / 2;
        if (readU4(entries + mid * 8) < index) begin = mid + 1;
        else end = mid;
    }
    if (begin == count || readU4(entries + begin * 8) != index) return {};

    return findAnnotation(readU4(entries + begin * 8 + 4), type, runtime_only);
}

std::string DexFile::classAnnotationString(const ClassInfo& cls, const std::string& type,
                                           const std::string& member) const {
    return annotationString(classAnnotation(cls, type, false), member);
}

std::optional<DexAnnotationValue> DexFile::classAnnotation(const ClassInfo& cls,
        const std::string& type, bool runtime_only) const {
    if (cls.class_def_idx >= class_defs_.size()) return {};
    const size_t directory = class_defs_[cls.class_def_idx].annotations_off;
    if (directory == 0 || !checkRange(directory, 16)) return {};
    return findAnnotation(readU4(directory), type, runtime_only);
}

std::optional<DexAnnotationValue> DexFile::findAnnotation(size_t set, const std::string& type,
                                                        bool runtime_only) const {
    if (set == 0 || !checkRange(set, 4)) return {};
    const uint32_t size = readU4(set);
    if (size > (data_.size() - set - 4) / 4) return {};
    const auto* limit = data_.data() + data_.size();
    for (uint32_t i = 0; i < size; ++i) {
        const size_t offset = readU4(set + 4 + i * 4);
        if (offset == 0 || !checkRange(offset, 2)) continue;
        const auto visibility = data_[offset];
        if (visibility != 1 && (runtime_only || visibility != 2)) continue;
        const uint8_t* cursor = data_.data() + offset + 1;
        const auto* start = cursor;
        uint32_t type_index = 0;
        if (!readUleb128(cursor, limit, type_index) || getType(type_index) != type) continue;
        cursor = start;
        DexAnnotationValue annotation;
        if (readAnnotation(cursor, limit, annotation, 0)) return annotation;
        return {};
    }
    return {};
}

bool DexFile::readAnnotation(const uint8_t*& cursor, const uint8_t* end,
                             DexAnnotationValue& out, unsigned depth) const {
    uint32_t type = 0;
    uint32_t count = 0;
    if (!readUleb128(cursor, end, type) || type >= typeCount() ||
        !readUleb128(cursor, end, count) || count > static_cast<size_t>(end - cursor) / 2) return false;
    out.constant = {DexConstantKind::Annotation, type};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t name = 0;
        if (!readUleb128(cursor, end, name) || name >= stringCount()) return false;
        out.names.push_back(name);
        if (!readAnnotationValue(cursor, end, out.values.emplace_back(), depth + 1)) return false;
    }
    return true;
}

bool DexFile::readAnnotationValue(const uint8_t*& cursor, const uint8_t* end,
                                  DexAnnotationValue& out, unsigned depth) const {
    if (cursor == end || depth > 32) return false;
    if (*cursor == static_cast<uint8_t>(DexConstantKind::Annotation)) {
        ++cursor;
        return readAnnotation(cursor, end, out, depth);
    }
    if (*cursor != static_cast<uint8_t>(DexConstantKind::Array)) {
        return readConstant(cursor, end, out.constant);
    }
    ++cursor;
    uint32_t count = 0;
    if (!readUleb128(cursor, end, count) || count > static_cast<size_t>(end - cursor)) return false;
    out.constant = {DexConstantKind::Array, 0};
    for (uint32_t i = 0; i < count; ++i) {
        if (!readAnnotationValue(cursor, end, out.values.emplace_back(), depth + 1)) return false;
    }
    return true;
}

std::string DexFile::annotationString(const std::optional<DexAnnotationValue>& annotation,
                                     const std::string& member) const {
    if (!annotation) return {};
    for (size_t i = 0; i < annotation->names.size(); ++i) {
        if (getString(annotation->names[i]) != member) continue;
        const auto& value = annotation->values[i];
        if (value.constant.kind == DexConstantKind::String) {
            return getString(static_cast<uint32_t>(value.constant.bits));
        }
        if (value.constant.kind != DexConstantKind::Array) return {};
        std::string joined;
        for (const auto& entry : value.values) {
            if (entry.constant.kind != DexConstantKind::String) return {};
            joined += getString(static_cast<uint32_t>(entry.constant.bits));
        }
        return joined;
    }
    return {};
}

// ============================================================================
// 类
// ============================================================================

uint32_t DexFile::findClassIndex(const std::string& descriptor) const {
    if (descriptor.empty()) return NO_INDEX;

    // Canonical descriptors are the common case; look them up without a copy.
    const bool canonical = descriptor[0] == '[' || (descriptor[0] == 'L' && descriptor.back() == ';');
    auto it = canonical ? class_def_by_name_.find(descriptor)
                        : class_def_by_name_.find(normalizeDescriptor(descriptor));
    if (it != class_def_by_name_.end()) return it->second;

    return NO_INDEX;
}

const ClassInfo* DexFile::findClass(const std::string& descriptor) const {
    const uint32_t def_idx = findClassIndex(descriptor);
    if (def_idx == NO_INDEX) return nullptr;
    return getClass(def_idx);
}

const ClassInfo* DexFile::getClass(uint32_t class_def_idx) const {
    if (!parsed_ || class_def_idx >= class_defs_.size()) return nullptr;

    auto& slot = class_info_cache_[class_def_idx];
    std::call_once(slot.once, [&] { slot.value = buildClassInfo(class_def_idx); });
    return slot.value.get();
}

std::unique_ptr<ClassInfo> DexFile::buildClassInfo(uint32_t class_def_idx) const {
    if (class_def_idx >= class_defs_.size()) return nullptr;

    const DexClassDef& def = class_defs_[class_def_idx];
    const ClassData& data = class_data_[class_def_idx];

    auto info = std::make_unique<ClassInfo>();
    info->class_def_idx = class_def_idx;
    info->class_idx = def.class_idx;
    info->access_flags = def.access_flags;
    info->superclass_idx = def.superclass_idx;
    info->source_file_idx = def.source_file_idx;
    info->class_data_off = def.class_data_off;
    info->name = getType(def.class_idx);

    if (def.superclass_idx != NO_INDEX) {
        info->super_name = getType(def.superclass_idx);
    }
    readTypeList(def.interfaces_off, info->interfaces);

    auto fillField = [&](const RawFieldEntry& entry, bool is_static) {
        FieldInfo field;
        field.field_idx = entry.field_idx;
        field.access_flags = entry.access_flags;
        field.is_static = is_static;
        if (entry.field_idx < fields_.size()) {
            const DexFieldId& fid = fields_[entry.field_idx];
            field.class_name = getType(fid.class_idx);
            field.type = getType(fid.type_idx);
            field.name = getString(fid.name_idx);
        }
        return field;
    };

    info->static_fields.reserve(data.static_fields.size());
    for (const auto& entry : data.static_fields) {
        info->static_fields.push_back(fillField(entry, true));
    }

    info->instance_fields.reserve(data.instance_fields.size());
    for (const auto& entry : data.instance_fields) {
        info->instance_fields.push_back(fillField(entry, false));
    }

    info->direct_methods.reserve(data.direct_methods.size());
    for (const auto& entry : data.direct_methods) {
        info->direct_methods.push_back(entry.method_idx);
    }

    info->virtual_methods.reserve(data.virtual_methods.size());
    for (const auto& entry : data.virtual_methods) {
        info->virtual_methods.push_back(entry.method_idx);
    }

    return info;
}

std::vector<std::string> DexFile::getClassNames() const {
    std::vector<std::string> names;
    names.reserve(class_defs_.size());
    for (const auto& def : class_defs_) {
        names.push_back(getType(def.class_idx));
    }
    return names;
}

// ============================================================================
// 字节码提取
// ============================================================================

bool DexFile::getMethodCode(uint32_t method_idx, MethodCode& out) const {
    out.reset();
    if (!parsed_ || method_idx >= method_code_off_.size()) return false;

    const uint32_t code_off = method_code_off_[method_idx];
    if (code_off == 0) return false;

    return parseCodeItem(code_off, out);
}

// ============================================================================
// 按声明类解析代码偏移
//
// 一个 method_idx 可能被多个类的 class_data 引用（外部方法引用，或混淆后
// 多个类声明同一方法 id）。全局 method_code_off_ 是按 method_idx 索引的
// last-wins 表，遇到这种情况会取到别的类的定义体，表现为“方法存在但方法体
// 属于另一个类”，进而返回错误类型的值（例如应返回 Map 却返回 void）。
// 这里优先在声明类自己的 class_data 里查该 method_idx 的 code_off，
// 找不到再回退到全局表。
// ============================================================================
uint32_t DexFile::declaredCodeOffset(uint32_t method_idx, const std::string& class_descriptor) const {
    if (!class_descriptor.empty()) {
        const ClassInfo* cls = findClass(class_descriptor);
        if (cls != nullptr && cls->class_def_idx < class_data_.size()) {
            const auto& data = class_data_[cls->class_def_idx];
            for (const auto& method : data.direct_methods) {
                if (method.method_idx == method_idx) return method.code_off;
            }
            for (const auto& method : data.virtual_methods) {
                if (method.method_idx == method_idx) return method.code_off;
            }
        }
    }
    if (method_idx < method_code_off_.size()) return method_code_off_[method_idx];
    return 0;
}

bool DexFile::getMethodCode(const std::string& class_descriptor, uint32_t method_idx, MethodCode& out) const {
    out.reset();
    if (!parsed_) return false;
    const uint32_t code_off = declaredCodeOffset(method_idx, class_descriptor);
    if (code_off == 0) return false;
    return parseCodeItem(code_off, out);
}

bool DexFile::getMethodCode(const std::string& class_descriptor,
                            const std::string& method_name,
                            MethodCode& out) const {
    return getMethodCode(class_descriptor, method_name, std::string(), out);
}

bool DexFile::getMethodCode(const std::string& class_descriptor,
                            const std::string& method_name,
                            const std::string& method_descriptor,
                            MethodCode& out) const {
    out.reset();
    const uint32_t method_idx =
        findMethod(class_descriptor, method_name, method_descriptor);
    if (method_idx == NO_INDEX) return false;
    return getMethodCode(method_idx, out);
}

bool DexFile::getMethodCode(const ClassInfo& cls,
                            const std::string& method_name,
                            MethodCode& out) const {
    out.reset();

    auto tryList = [&](const std::vector<uint32_t>& list) -> bool {
        for (uint32_t method_idx : list) {
            if (method_idx >= methods_.size()) continue;
            if (getString(methods_[method_idx].name_idx) != method_name) continue;
            if (getMethodCode(method_idx, out)) return true;
        }
        return false;
    };

    if (tryList(cls.direct_methods)) return true;
    return tryList(cls.virtual_methods);
}

bool DexFile::parseCodeItem(uint32_t code_off, MethodCode& out) const {
    out.reset();

    if (!checkRange(code_off, CODE_ITEM_HEADER_SIZE)) return false;

    out.code_off = code_off;
    out.registers_size = readU2(static_cast<size_t>(code_off) + 0);
    out.ins_size = readU2(static_cast<size_t>(code_off) + 2);
    out.outs_size = readU2(static_cast<size_t>(code_off) + 4);
    out.tries_size = readU2(static_cast<size_t>(code_off) + 6);
    out.debug_info_off = readU4(static_cast<size_t>(code_off) + 8);
    out.insns_size = readU4(static_cast<size_t>(code_off) + 12);

    const size_t insns_off = static_cast<size_t>(code_off) + CODE_ITEM_HEADER_SIZE;
    const size_t insns_bytes = static_cast<size_t>(out.insns_size) * sizeof(uint16_t);
    if (!checkRange(insns_off, insns_bytes)) {
        out.reset();
        return false;
    }

    out.insns = reinterpret_cast<const uint16_t*>(data_.data() + insns_off);

    if (out.tries_size > 0) {
        // insns 长度为奇数时存在 2 字节对齐填充
        size_t tries_off = insns_off + insns_bytes + ((out.insns_size & 1) ? 2 : 0);
        const size_t tries_bytes = static_cast<size_t>(out.tries_size) * sizeof(DexTry);
        if (checkRange(tries_off, tries_bytes)) {
            out.tries = data_.data() + tries_off;
            out.handlers = data_.data() + tries_off + tries_bytes;
        } else {
            // 异常表损坏：指令本身仍然可用
            out.tries_size = 0;
        }
    }

    return true;
}

// ============================================================================
// 工具
// ============================================================================

bool DexFile::readTypeList(uint32_t off, std::vector<std::string>& out) const {
    out.clear();

    if (off == 0 || !checkRange(off, 4)) return false;

    const uint32_t count = readU4(off);
    if (count > 0x10000) return false;
    if (!checkRange(static_cast<size_t>(off) + 4, static_cast<size_t>(count) * 2)) {
        return false;
    }

    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t type_idx = readU2(static_cast<size_t>(off) + 4 + static_cast<size_t>(i) * 2);
        out.push_back(getType(type_idx));
    }

    return true;
}

std::string DexFile::normalizeDescriptor(const std::string& name) const {
    if (name.empty()) return std::string();

    // 已是标准描述符："Ljava/lang/String;"、"[I"
    if (name[0] == 'L' && name.back() == ';') return name;
    if (name[0] == '[') return name;

    // "com.x.Y" -> "Lcom/x/Y;"
    std::string result;
    result.reserve(name.size() + 2);
    result.push_back('L');
    for (char ch : name) {
        result.push_back(ch == '.' ? '/' : ch);
    }
    result.push_back(';');
    return result;
}

bool DexFile::checkRange(size_t off, size_t len) const {
    if (off > data_.size()) return false;
    return len <= data_.size() - off;
}

bool DexFile::fail(const std::string& message) {
    last_error_ = message;
    parsed_ = false;
    return false;
}

uint16_t DexFile::readU2(size_t off) const {
    if (off + 2 > data_.size()) return 0;
    const uint8_t* p = data_.data() + off;
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t DexFile::readU4(size_t off) const {
    if (off + 4 > data_.size()) return 0;
    const uint8_t* p = data_.data() + off;
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace tvbox
