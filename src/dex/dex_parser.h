#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "dex/dex_format.h"

namespace tvbox {

struct MethodPrototype {
    std::vector<std::string> parameters;
    std::string return_type;
    std::string descriptor() const;
};

enum class MethodHandleKind : uint16_t {
    StaticPut, StaticGet, InstancePut, InstanceGet, Static, Instance, Constructor, Direct, Interface
};

struct DexMethodHandle {
    MethodHandleKind kind;
    uint32_t index;
};

enum class DexConstantKind : uint8_t {
    Byte = 0x00, Short = 0x02, Char = 0x03, Int = 0x04, Long = 0x06,
    Float = 0x10, Double = 0x11, MethodType = 0x15, MethodHandle = 0x16,
    String = 0x17, Type = 0x18, Method = 0x1a, Enum = 0x1b, Array = 0x1c, Annotation = 0x1d,
    Null = 0x1e, Boolean = 0x1f
};

struct DexConstant {
    DexConstantKind kind;
    uint64_t bits;
};

struct DexAnnotationValue {
    DexConstant constant{};
    std::vector<DexAnnotationValue> values;
    std::vector<uint32_t> names;
};

struct DexCallSite {
    uint32_t bootstrap_index;
    std::string name;
    MethodPrototype prototype;
    std::vector<DexConstant> constants;
};

// ============================================================================
// MethodCode：方法代码项视图
// 注意：insns / tries / handlers 指向 DexFile 内部缓冲区，不拥有内存，
//      生命周期与 DexFile 绑定，DexFile 释放后不可再使用。
// ============================================================================
struct MethodCode {
    uint16_t registers_size = 0;    // 寄存器总数（含参数寄存器）
    uint16_t ins_size = 0;          // 传入参数占用的寄存器数（word 数）
    uint16_t outs_size = 0;         // invoke 调用所需的输出参数寄存器数
    uint16_t tries_size = 0;        // try 块数量
    uint32_t debug_info_off = 0;    // 调试信息偏移
    uint32_t insns_size = 0;        // 指令数量（单位：16 位代码单元）
    uint32_t code_off = 0;          // 代码项在 DEX 中的偏移

    const uint16_t* insns = nullptr;    // 指令数组起始地址
    const uint8_t* tries = nullptr;     // try 块数组起始地址（可为 nullptr）
    const uint8_t* handlers = nullptr;  // 编码的 catch handler 列表起始地址

    bool valid() const { return insns != nullptr && insns_size > 0; }
    void reset() { *this = MethodCode(); }
};

// ============================================================================
// FieldInfo：字段描述
// ============================================================================
struct FieldInfo {
    uint32_t field_idx = 0;             // 字段 ID 索引
    uint32_t access_flags = 0;          // 访问标志
    bool is_static = false;             // 是否静态字段

    std::string class_name;             // 所属类描述符，如 "Lcom/x/Y;"
    std::string name;                   // 字段名
    std::string type;                   // 字段类型描述符，如 "I"、"Ljava/lang/String;"

    bool isFinal() const { return (access_flags & ACC_FINAL) != 0; }
    bool isVolatile() const { return (access_flags & ACC_VOLATILE) != 0; }
};

// ============================================================================
// MethodInfo：方法描述（含代码位置）
// ============================================================================
struct MethodInfo {
    uint32_t method_idx = 0;            // 方法 ID 索引
    uint32_t class_idx = 0;             // 所属类类型索引
    uint32_t proto_idx = 0;             // 原型索引
    uint32_t access_flags = 0;          // 访问标志
    uint32_t code_off = 0;              // 代码项偏移（0 表示无实现）

    bool is_static = false;
    bool is_native = false;
    bool is_abstract = false;
    bool is_direct = false;             // 直接定义（private / 构造 / static）而非虚方法

    std::string class_name;             // 所属类描述符
    std::string name;                   // 方法名，如 "doSearch"
    std::string shorty;                 // 简短签名，如 "VIL"
    std::string return_type;            // 返回类型描述符，如 "V"
    std::string descriptor;             // 原型描述符，如 "(Ljava/lang/String;)V"

    std::vector<std::string> parameter_types;   // 参数类型描述符列表

    bool hasCode() const { return code_off != 0 && !is_native && !is_abstract; }
    bool isConstructor() const { return (name == "<init>" || name == "<clinit>"); }
    bool isSynchronized() const { return (access_flags & (ACC_SYNCHRONIZED | ACC_DECLARED_SYNCHRONIZED)) != 0; }
    bool isPublic() const { return (access_flags & ACC_PUBLIC) != 0; }
    bool isPrivate() const { return (access_flags & ACC_PRIVATE) != 0; }
    bool isProtected() const { return (access_flags & ACC_PROTECTED) != 0; }
};

// ============================================================================
// ClassInfo：类描述（字段与方法列表已解析为可读形式）
// ============================================================================
struct ClassInfo {
    uint32_t class_def_idx = 0;         // 类定义表下标
    uint32_t class_idx = 0;             // 类型索引
    uint32_t access_flags = 0;          // 访问标志
    uint32_t superclass_idx = NO_INDEX; // 父类类型索引（NO_INDEX 表示无父类）
    uint32_t source_file_idx = NO_INDEX;
    uint32_t class_data_off = 0;        // 类数据偏移（0 表示无字段/方法）

    std::string name;                   // 类描述符，如 "Lcom/github/tvbox/Spider;"
    std::string super_name;             // 父类描述符
    std::vector<std::string> interfaces;        // 接口描述符列表

    std::vector<FieldInfo> static_fields;
    std::vector<FieldInfo> instance_fields;

    std::vector<uint32_t> direct_methods;       // 直接方法索引（method_idx）
    std::vector<uint32_t> virtual_methods;      // 虚方法索引

    bool isInterface() const { return (access_flags & ACC_INTERFACE) != 0; }
    bool isAbstract() const { return (access_flags & ACC_ABSTRACT) != 0; }
    bool isEnum() const { return (access_flags & ACC_ENUM) != 0; }
    bool isPublic() const { return (access_flags & ACC_PUBLIC) != 0; }
};

// ============================================================================
// DexFile：单个 DEX 文件解析器
//
// 使用方式：
//   DexFile dex;
//   if (!dex.loadFromFile("classes.dex")) { ... dex.lastError() ... }
//   if (const ClassInfo* c = dex.findClass("Lcom/x/Y;")) { ... }
//   MethodCode code;
//   if (dex.getMethodCode("Lcom/x/Y;", "run", code)) { ... }
//
// 解析策略：一次性解析字符串/类型/原型/字段/方法/类定义/类数据（均为紧凑结构），
//           ClassInfo 与 MethodInfo（含字符串）按需构建并缓存，兼顾加载速度与内存。
// 加载完成后可并发读取，加载和清空需要独占所有权。
// ============================================================================
class DexFile {
public:
    DexFile();
    ~DexFile();

    DexFile(DexFile&&) noexcept;
    DexFile& operator=(DexFile&&) noexcept;

    DexFile(const DexFile&) = delete;
    DexFile& operator=(const DexFile&) = delete;

    // ---------------- 加载与解析 ----------------

    // 从内存加载并解析（接管数据所有权）
    bool loadFromMemory(std::vector<uint8_t> data);

    // 从内存加载并解析（拷贝一份数据）
    bool loadFromMemory(const uint8_t* data, size_t size);

    // 从文件加载并解析
    bool loadFromFile(const std::string& path);

    // 重新解析当前缓冲区（通常由 loadFrom* 内部调用）
    bool parse();
    void writeIndex(std::string& out) const;
    bool loadIndexed(std::vector<uint8_t> data, std::string_view index);

    // 清空所有状态
    void clear();

    // ---------------- 状态 ----------------

    bool isValid() const { return parsed_; }
    const std::string& lastError() const { return last_error_; }
    uint32_t version() const { return header_.getVersion(); }
    const DexHeader& header() const { return header_; }
    const uint8_t* data() const { return data_.empty() ? nullptr : data_.data(); }
    size_t dataSize() const { return data_.size(); }

    // ---------------- 计数 ----------------

    uint32_t stringCount() const { return static_cast<uint32_t>(strings_.size()); }
    uint32_t typeCount() const { return static_cast<uint32_t>(type_names_.size()); }
    uint32_t protoCount() const { return static_cast<uint32_t>(protos_.size()); }
    uint32_t fieldCount() const { return static_cast<uint32_t>(fields_.size()); }
    uint32_t methodCount() const { return static_cast<uint32_t>(methods_.size()); }
    uint32_t classCount() const { return static_cast<uint32_t>(class_defs_.size()); }

    // ---------------- 字符串与类型 ----------------

    // 获取字符串（索引越界返回空串）
    const std::string& getString(uint32_t string_idx) const;

    // 获取类型描述符，如 "Ljava/lang/String;"
    const std::string& getType(uint32_t type_idx) const;

    // 按描述符查找类型索引，未找到返回 NO_INDEX
    uint32_t findType(const std::string& descriptor) const;

    // ---------------- 方法 ----------------

    // 原始方法 ID 表项
    const DexMethodId* getMethodId(uint32_t method_idx) const;
    bool getPrototype(uint32_t index, MethodPrototype& out) const;
    bool getMethodHandle(uint32_t index, DexMethodHandle& out) const;
    bool getCallSite(uint32_t index, DexCallSite& out) const;

    // 获取方法信息（解析后缓存，未找到返回 nullptr）
    const MethodInfo* getMethod(uint32_t method_idx) const;

    std::string getMethodName(uint32_t method_idx) const;

    // 原型描述符，如 "(Ljava/lang/String;I)V"
    std::string getMethodDescriptor(uint32_t method_idx) const;

    // 完整签名，如 "Lcom/x/Y;->doSearch(Ljava/lang/String;I)V"
    std::string getMethodSignature(uint32_t method_idx) const;

    // 在类中查找方法。
    // class_descriptor 支持 "Lcom/x/Y;" 或 "com.x.Y" 两种写法；
    // method_descriptor 为空时只按方法名匹配（同名重载返回第一个）。
    // 未找到返回 NO_INDEX。
    uint32_t findMethod(const std::string& class_descriptor,
                        const std::string& method_name,
                        const std::string& method_descriptor = std::string()) const;

    // ---------------- 字段 ----------------

    const DexFieldId* getFieldId(uint32_t field_idx) const;
    std::string getFieldName(uint32_t field_idx) const;
    std::string getFieldType(uint32_t field_idx) const;         // 类型描述符
    std::string getFieldClassName(uint32_t field_idx) const;    // 所属类描述符
    std::vector<std::pair<std::string, DexConstant>> staticValues(const ClassInfo& cls) const;
    std::string fieldAnnotationString(const ClassInfo& cls, uint32_t field_idx,
                                      const std::string& type, const std::string& member) const;
    std::string classAnnotationString(const ClassInfo& cls, const std::string& type,
                                      const std::string& member) const;
    std::optional<DexAnnotationValue> memberAnnotation(const ClassInfo& cls, bool field,
        uint32_t index, const std::string& type, bool runtime_only = true) const;
    std::optional<DexAnnotationValue> classAnnotation(const ClassInfo& cls,
        const std::string& type, bool runtime_only = true) const;

    // ---------------- 类 ----------------

    // 按描述符查找类，支持 "Lcom/x/Y;" / "com.x.Y" / "[I"
    const ClassInfo* findClass(const std::string& descriptor) const;

    // 按类定义表下标获取类，未找到返回 nullptr
    const ClassInfo* getClass(uint32_t class_def_idx) const;

    // 按描述符查找类定义表下标，未找到返回 NO_INDEX
    uint32_t findClassIndex(const std::string& descriptor) const;

    // 全部类描述符
    std::vector<std::string> getClassNames() const;

    // ---------------- 字节码 ----------------

    bool getMethodCode(uint32_t method_idx, MethodCode& out) const;

    // 按声明类解析代码偏移：优先该类自己的 class_data，回退到全局表。
    // 同一 method_idx 被多个类声明时避免取到别的类的定义体。
    uint32_t declaredCodeOffset(uint32_t method_idx, const std::string& class_descriptor) const;
    bool getMethodCode(const std::string& class_descriptor, uint32_t method_idx, MethodCode& out) const;

    bool getMethodCode(const std::string& class_descriptor,
                       const std::string& method_name,
                       MethodCode& out) const;

    bool getMethodCode(const std::string& class_descriptor,
                       const std::string& method_name,
                       const std::string& method_descriptor,
                       MethodCode& out) const;

    bool getMethodCode(const ClassInfo& cls,
                       const std::string& method_name,
                       MethodCode& out) const;

private:
    bool readConstant(const uint8_t*& cursor, const uint8_t* end, DexConstant& out) const;
    bool readAnnotation(const uint8_t*& cursor, const uint8_t* end,
                        DexAnnotationValue& out, unsigned depth) const;
    bool readAnnotationValue(const uint8_t*& cursor, const uint8_t* end,
                             DexAnnotationValue& out, unsigned depth) const;
    std::optional<DexAnnotationValue> findAnnotation(size_t set, const std::string& type,
                                                     bool runtime_only) const;
    std::string annotationString(const std::optional<DexAnnotationValue>& annotation,
                                 const std::string& member) const;
    // 类数据中的紧凑字段/方法项（不含字符串，解析快、占用小）
    struct RawFieldEntry {
        uint32_t field_idx;
        uint32_t access_flags;
    };

    struct RawMethodEntry {
        uint32_t method_idx;
        uint32_t access_flags;
        uint32_t code_off;
    };

    struct ClassData {
        bool parsed = false;
        std::vector<RawFieldEntry> static_fields;
        std::vector<RawFieldEntry> instance_fields;
        std::vector<RawMethodEntry> direct_methods;
        std::vector<RawMethodEntry> virtual_methods;
    };

    // ---- 各段解析 ----
    bool parseStrings();
    bool parseTypes();
    bool parseProtos();
    bool parseFields();
    bool parseMethods();
    bool parseClassDefs(bool decode_members);
    bool parseTables(std::string_view* index);
    bool parseDynamicTables();
    void parseClassData(uint32_t class_def_idx);        // 单遍解析 class_data，损坏时保持空

    // ---- 惰性构建 ----
    std::unique_ptr<ClassInfo> buildClassInfo(uint32_t class_def_idx) const;
    std::unique_ptr<MethodInfo> buildMethodInfo(uint32_t method_idx) const;

    bool parseCodeItem(uint32_t code_off, MethodCode& out) const;
    uint32_t findMethodInClass(uint32_t class_def_idx,
                               const std::string& method_name,
                               const std::string& method_descriptor) const;

    // ---- 工具 ----
    bool readTypeList(uint32_t off, std::vector<std::string>& out) const;
    std::string normalizeDescriptor(const std::string& name) const;
    bool checkRange(size_t off, size_t len) const;
    bool fail(const std::string& message);
    uint16_t readU2(size_t off) const;
    uint32_t readU4(size_t off) const;

    // ---- 数据 ----
    std::vector<uint8_t> data_;
    DexHeader header_{};
    bool parsed_ = false;
    std::string last_error_;

    std::vector<std::string> strings_;              // 字符串表（已解码为 UTF-8）
    std::vector<uint32_t> type_descriptor_idx_;     // 类型 -> 字符串索引
    std::vector<std::string> type_names_;           // 类型 -> 描述符
    std::vector<DexProtoId> protos_;
    std::vector<DexFieldId> fields_;
    std::vector<DexMethodId> methods_;
    std::vector<uint32_t> call_site_offsets_;
    std::vector<DexMethodHandle> method_handles_;
    std::vector<DexClassDef> class_defs_;

    std::vector<ClassData> class_data_;             // 与 class_defs_ 一一对应
    std::vector<uint32_t> method_access_flags_;     // 按 method_idx 索引的访问标志
    std::vector<uint32_t> method_code_off_;         // 按 method_idx 索引的代码偏移

    std::unordered_map<std::string, uint32_t> class_def_by_name_;

    template<class T> struct InfoSlot { std::once_flag once; std::unique_ptr<T> value; };
    mutable std::deque<InfoSlot<ClassInfo>> class_info_cache_;
    mutable std::deque<InfoSlot<MethodInfo>> method_info_cache_;
};

} // namespace tvbox
