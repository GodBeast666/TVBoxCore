#pragma once
#include <cstdint>
#include <cstring>

namespace tvbox {

// DEX 文件魔数
constexpr char DEX_MAGIC[] = "dex\n";
constexpr char DEX_MAGIC_VERS_035[] = "dex\n035\0";
constexpr char DEX_MAGIC_VERS_037[] = "dex\n037\0";
constexpr char DEX_MAGIC_VERS_038[] = "dex\n038\0";
constexpr char DEX_MAGIC_VERS_039[] = "dex\n039\0";

constexpr uint32_t ENDIAN_CONSTANT = 0x12345678;
constexpr uint32_t REVERSE_ENDIAN_CONSTANT = 0x78563412;

constexpr uint32_t NO_INDEX = 0xffffffff;

// DEX 文件头（偏移 0x00，大小 0x70 = 112 字节）
struct DexHeader {
    uint8_t magic[8];           // 0x00: "dex\n035\0" 或其他版本
    uint32_t checksum;          // 0x08: adler32 校验和
    uint8_t signature[20];      // 0x0C: SHA-1 签名
    uint32_t file_size;         // 0x20: 文件总大小
    uint32_t header_size;       // 0x24: 头部大小（固定 0x70）
    uint32_t endian_tag;        // 0x28: 字节序标记（0x12345678）
    uint32_t link_size;         // 0x2C: 链接段大小
    uint32_t link_off;          // 0x30: 链接段偏移
    uint32_t map_off;           // 0x34: map 列表偏移
    uint32_t string_ids_size;   // 0x38: 字符串 ID 数量
    uint32_t string_ids_off;    // 0x3C: 字符串 ID 表偏移
    uint32_t type_ids_size;     // 0x40: 类型 ID 数量
    uint32_t type_ids_off;      // 0x44: 类型 ID 表偏移
    uint32_t proto_ids_size;    // 0x48: 原型 ID 数量
    uint32_t proto_ids_off;     // 0x4C: 原型 ID 表偏移
    uint32_t field_ids_size;    // 0x50: 字段 ID 数量
    uint32_t field_ids_off;     // 0x54: 字段 ID 表偏移
    uint32_t method_ids_size;   // 0x58: 方法 ID 数量
    uint32_t method_ids_off;    // 0x5C: 方法 ID 表偏移
    uint32_t class_defs_size;   // 0x60: 类定义数量
    uint32_t class_defs_off;    // 0x64: 类定义表偏移
    uint32_t data_size;         // 0x68: 数据段大小
    uint32_t data_off;          // 0x6C: 数据段偏移
    
    // 验证魔数
    bool isValid() const {
        return std::memcmp(magic, DEX_MAGIC, 4) == 0;
    }
    
    // 获取版本号
    uint32_t getVersion() const {
        if (magic[4] < '0' || magic[4] > '9') return 0;
        return (magic[4] - '0') * 100 + (magic[5] - '0') * 10 + (magic[6] - '0');
    }
};

// 字符串 ID 表项（大小 0x04）
struct DexStringId {
    uint32_t string_data_off;   // 字符串数据偏移
};

// 类型 ID 表项（大小 0x04）
struct DexTypeId {
    uint32_t descriptor_idx;    // 类型描述符字符串索引
};

// 原型 ID 表项（大小 0x0C）
struct DexProtoId {
    uint32_t shorty_idx;        // 简短描述符字符串索引（如 "VIL"）
    uint32_t return_type_idx;   // 返回类型索引
    uint32_t parameters_off;    // 参数列表偏移（可为 0）
};

// 字段 ID 表项（大小 0x08）
struct DexFieldId {
    uint16_t class_idx;         // 所属类类型索引
    uint16_t type_idx;          // 字段类型索引
    uint32_t name_idx;          // 字段名字符串索引
};

// 方法 ID 表项（大小 0x08）
struct DexMethodId {
    uint16_t class_idx;         // 所属类类型索引
    uint16_t proto_idx;         // 方法原型索引
    uint32_t name_idx;          // 方法名字符串索引
};

// 类定义表项（大小 0x20）
struct DexClassDef {
    uint32_t class_idx;         // 类类型索引
    uint32_t access_flags;      // 访问标志（public/final 等）
    uint32_t superclass_idx;    // 父类类型索引
    uint32_t interfaces_off;    // 接口列表偏移
    uint32_t source_file_idx;   // 源文件名索引
    uint32_t annotations_off;   // 注解目录偏移
    uint32_t class_data_off;    // 类数据偏移
    uint32_t static_values_off; // 静态字段初始值偏移
};

// 类数据头
struct DexClassDataHeader {
    uint32_t static_fields_size;    // 静态字段数量
    uint32_t instance_fields_size;  // 实例字段数量
    uint32_t direct_methods_size;   // 直接方法数量
    uint32_t virtual_methods_size;  // 虚方法数量
};

// 编码字段
struct DexField {
    uint32_t field_idx_diff;    // 字段索引差值（uleb128）
    uint32_t access_flags;      // 访问标志（uleb128）
};

// 编码方法
struct DexMethod {
    uint32_t method_idx_diff;   // 方法索引差值（uleb128）
    uint32_t access_flags;      // 访问标志（uleb128）
    uint32_t code_off;          // 代码偏移（uleb128）
};

// 代码项头部
struct DexCodeItem {
    uint16_t registers_size;    // 寄存器数量
    uint16_t ins_size;          // 传入参数数量
    uint16_t outs_size;         // 调用其他方法时的输出参数数量
    uint16_t tries_size;        // try-catch 块数量
    uint32_t debug_info_off;    // 调试信息偏移
    uint32_t insns_size;        // 指令数量（16 位代码单元）
    // 之后跟随 insns[insns_size] 指令数组
    // 如果 tries_size > 0，还有异常处理表
};

// Try-Catch 块
struct DexTry {
    uint32_t start_addr;        // try 块起始地址
    uint16_t insn_count;        // 指令数量
    uint16_t handler_off;       // 异常处理器偏移
};

// 访问标志
enum DexAccessFlags : uint32_t {
    ACC_PUBLIC       = 0x0001,  // public
    ACC_PRIVATE      = 0x0002,  // private
    ACC_PROTECTED    = 0x0004,  // protected
    ACC_STATIC       = 0x0008,  // static
    ACC_FINAL        = 0x0010,  // final
    ACC_SYNCHRONIZED = 0x0020,  // synchronized
    ACC_VOLATILE     = 0x0040,  // volatile (字段)
    ACC_BRIDGE       = 0x0040,  // bridge (方法)
    ACC_TRANSIENT    = 0x0080,  // transient (字段)
    ACC_VARARGS      = 0x0080,  // varargs (方法)
    ACC_NATIVE       = 0x0100,  // native
    ACC_INTERFACE    = 0x0200,  // interface
    ACC_ABSTRACT     = 0x0400,  // abstract
    ACC_STRICT       = 0x0800,  // strictfp
    ACC_SYNTHETIC    = 0x1000,  // synthetic
    ACC_ANNOTATION   = 0x2000,  // annotation
    ACC_ENUM         = 0x4000,  // enum
    ACC_CONSTRUCTOR  = 0x10000, // constructor
    ACC_DECLARED_SYNCHRONIZED = 0x20000, // declared_synchronized
};

// Dalvik 字节码指令格式
enum DexOpcodeFormat {
    kFmt10x,  // 00|op
    kFmt12x,  // B|A|op
    kFmt11n,  // B|A|op
    kFmt11x,  // AA|op
    kFmt10t,  // AA|op
    kFmt20t,  // ØØ|op  AAAA
    kFmt20bc, // AA|op  BBBB
    kFmt22x,  // AA|op  BBBB
    kFmt21t,  // AA|op  BBBB
    kFmt21s,  // AA|op  BBBB
    kFmt21h,  // AA|op  BBBB
    kFmt21c,  // AA|op  BBBB
    kFmt23x,  // AA|op  CC|BB
    kFmt22b,  // AA|op  CC|BB
    kFmt22t,  // B|A|op CCCC
    kFmt22s,  // B|A|op CCCC
    kFmt22c,  // B|A|op CCCC
    kFmt22cs, // B|A|op CCCC
    kFmt30t,  // ØØ|op  AAAAlo AAAAhi
    kFmt32x,  // ØØ|op  AAAA BBBB
    kFmt31i,  // AA|op  BBBBlo BBBBhi
    kFmt31t,  // AA|op  BBBBlo BBBBhi
    kFmt31c,  // AA|op  BBBBlo BBBBhi
    kFmt35c,  // A|G|op BBBB F|E|D|C
    kFmt3rc,  // AA|op  BBBB CCCC
    kFmt45cc, // A|G|op BBBB F|E|D|C HHHH
    kFmt4rcc, // AA|op  BBBB CCCC HHHH
    kFmt51l,  // AA|op  BBBBlo BBBBhi CCCClo CCCChi
};

// Dalvik 操作码（部分常用指令）
enum DexOpcode : uint8_t {
    OP_NOP                          = 0x00,
    OP_MOVE                         = 0x01,
    OP_MOVE_FROM16                  = 0x02,
    OP_MOVE_16                      = 0x03,
    OP_MOVE_WIDE                    = 0x04,
    OP_MOVE_WIDE_FROM16             = 0x05,
    OP_MOVE_WIDE_16                 = 0x06,
    OP_MOVE_OBJECT                  = 0x07,
    OP_MOVE_OBJECT_FROM16           = 0x08,
    OP_MOVE_OBJECT_16               = 0x09,
    OP_MOVE_RESULT                  = 0x0a,
    OP_MOVE_RESULT_WIDE             = 0x0b,
    OP_MOVE_RESULT_OBJECT           = 0x0c,
    OP_MOVE_EXCEPTION               = 0x0d,
    OP_RETURN_VOID                  = 0x0e,
    OP_RETURN                       = 0x0f,
    OP_RETURN_WIDE                  = 0x10,
    OP_RETURN_OBJECT                = 0x11,
    OP_CONST_4                      = 0x12,
    OP_CONST_16                     = 0x13,
    OP_CONST                        = 0x14,
    OP_CONST_HIGH16                 = 0x15,
    OP_CONST_WIDE_16                = 0x16,
    OP_CONST_WIDE_32                = 0x17,
    OP_CONST_WIDE                   = 0x18,
    OP_CONST_WIDE_HIGH16            = 0x19,
    OP_CONST_STRING                 = 0x1a,
    OP_CONST_STRING_JUMBO           = 0x1b,
    OP_CONST_CLASS                  = 0x1c,
    OP_MONITOR_ENTER                = 0x1d,
    OP_MONITOR_EXIT                 = 0x1e,
    OP_CHECK_CAST                   = 0x1f,
    OP_INSTANCE_OF                  = 0x20,
    OP_ARRAY_LENGTH                 = 0x21,
    OP_NEW_INSTANCE                 = 0x22,
    OP_NEW_ARRAY                    = 0x23,
    OP_FILLED_NEW_ARRAY             = 0x24,
    OP_FILLED_NEW_ARRAY_RANGE       = 0x25,
    OP_FILL_ARRAY_DATA              = 0x26,
    OP_THROW                        = 0x27,
    OP_GOTO                         = 0x28,
    OP_GOTO_16                      = 0x29,
    OP_GOTO_32                      = 0x2a,
    OP_PACKED_SWITCH                = 0x2b,
    OP_SPARSE_SWITCH                = 0x2c,
    OP_CMPL_FLOAT                   = 0x2d,
    OP_CMPG_FLOAT                   = 0x2e,
    OP_CMPL_DOUBLE                  = 0x2f,
    OP_CMPG_DOUBLE                  = 0x30,
    OP_CMP_LONG                     = 0x31,
    OP_IF_EQ                        = 0x32,
    OP_IF_NE                        = 0x33,
    OP_IF_LT                        = 0x34,
    OP_IF_GE                        = 0x35,
    OP_IF_GT                        = 0x36,
    OP_IF_LE                        = 0x37,
    OP_IF_EQZ                       = 0x38,
    OP_IF_NEZ                       = 0x39,
    OP_IF_LTZ                       = 0x3a,
    OP_IF_GEZ                       = 0x3b,
    OP_IF_GTZ                       = 0x3c,
    OP_IF_LEZ                       = 0x3d,
    OP_AGET                         = 0x44,
    OP_AGET_WIDE                    = 0x45,
    OP_AGET_OBJECT                  = 0x46,
    OP_AGET_BOOLEAN                 = 0x47,
    OP_AGET_BYTE                    = 0x48,
    OP_AGET_CHAR                    = 0x49,
    OP_AGET_SHORT                   = 0x4a,
    OP_APUT                         = 0x4b,
    OP_APUT_WIDE                    = 0x4c,
    OP_APUT_OBJECT                  = 0x4d,
    OP_APUT_BOOLEAN                 = 0x4e,
    OP_APUT_BYTE                    = 0x4f,
    OP_APUT_CHAR                    = 0x50,
    OP_APUT_SHORT                   = 0x51,
    OP_IGET                         = 0x52,
    OP_IGET_WIDE                    = 0x53,
    OP_IGET_OBJECT                  = 0x54,
    OP_IGET_BOOLEAN                 = 0x55,
    OP_IGET_BYTE                    = 0x56,
    OP_IGET_CHAR                    = 0x57,
    OP_IGET_SHORT                   = 0x58,
    OP_IPUT                         = 0x59,
    OP_IPUT_WIDE                    = 0x5a,
    OP_IPUT_OBJECT                  = 0x5b,
    OP_IPUT_BOOLEAN                 = 0x5c,
    OP_IPUT_BYTE                    = 0x5d,
    OP_IPUT_CHAR                    = 0x5e,
    OP_IPUT_SHORT                   = 0x5f,
    OP_SGET                         = 0x60,
    OP_SGET_WIDE                    = 0x61,
    OP_SGET_OBJECT                  = 0x62,
    OP_SGET_BOOLEAN                 = 0x63,
    OP_SGET_BYTE                    = 0x64,
    OP_SGET_CHAR                    = 0x65,
    OP_SGET_SHORT                   = 0x66,
    OP_SPUT                         = 0x67,
    OP_SPUT_WIDE                    = 0x68,
    OP_SPUT_OBJECT                  = 0x69,
    OP_SPUT_BOOLEAN                 = 0x6a,
    OP_SPUT_BYTE                    = 0x6b,
    OP_SPUT_CHAR                    = 0x6c,
    OP_SPUT_SHORT                   = 0x6d,
    OP_INVOKE_VIRTUAL               = 0x6e,
    OP_INVOKE_SUPER                 = 0x6f,
    OP_INVOKE_DIRECT                = 0x70,
    OP_INVOKE_STATIC                = 0x71,
    OP_INVOKE_INTERFACE             = 0x72,
    OP_INVOKE_VIRTUAL_RANGE         = 0x74,
    OP_INVOKE_SUPER_RANGE           = 0x75,
    OP_INVOKE_DIRECT_RANGE          = 0x76,
    OP_INVOKE_STATIC_RANGE          = 0x77,
    OP_INVOKE_INTERFACE_RANGE       = 0x78,
    OP_NEG_INT                      = 0x7b,
    OP_NOT_INT                      = 0x7c,
    OP_NEG_LONG                     = 0x7d,
    OP_NOT_LONG                     = 0x7e,
    OP_NEG_FLOAT                    = 0x7f,
    OP_NEG_DOUBLE                   = 0x80,
    OP_INT_TO_LONG                  = 0x81,
    OP_INT_TO_FLOAT                 = 0x82,
    OP_INT_TO_DOUBLE                = 0x83,
    OP_LONG_TO_INT                  = 0x84,
    OP_LONG_TO_FLOAT                = 0x85,
    OP_LONG_TO_DOUBLE               = 0x86,
    OP_FLOAT_TO_INT                 = 0x87,
    OP_FLOAT_TO_LONG                = 0x88,
    OP_FLOAT_TO_DOUBLE              = 0x89,
    OP_DOUBLE_TO_INT                = 0x8a,
    OP_DOUBLE_TO_LONG               = 0x8b,
    OP_DOUBLE_TO_FLOAT              = 0x8c,
    OP_INT_TO_BYTE                  = 0x8d,
    OP_INT_TO_CHAR                  = 0x8e,
    OP_INT_TO_SHORT                 = 0x8f,
    OP_ADD_INT                      = 0x90,
    OP_SUB_INT                      = 0x91,
    OP_MUL_INT                      = 0x92,
    OP_DIV_INT                      = 0x93,
    OP_REM_INT                      = 0x94,
    OP_AND_INT                      = 0x95,
    OP_OR_INT                       = 0x96,
    OP_XOR_INT                      = 0x97,
    OP_SHL_INT                      = 0x98,
    OP_SHR_INT                      = 0x99,
    OP_USHR_INT                     = 0x9a,
    OP_ADD_LONG                     = 0x9b,
    OP_SUB_LONG                     = 0x9c,
    OP_MUL_LONG                     = 0x9d,
    OP_DIV_LONG                     = 0x9e,
    OP_REM_LONG                     = 0x9f,
    OP_AND_LONG                     = 0xa0,
    OP_OR_LONG                      = 0xa1,
    OP_XOR_LONG                     = 0xa2,
    OP_SHL_LONG                     = 0xa3,
    OP_SHR_LONG                     = 0xa4,
    OP_USHR_LONG                    = 0xa5,
    OP_ADD_FLOAT                    = 0xa6,
    OP_SUB_FLOAT                    = 0xa7,
    OP_MUL_FLOAT                    = 0xa8,
    OP_DIV_FLOAT                    = 0xa9,
    OP_REM_FLOAT                    = 0xaa,
    OP_ADD_DOUBLE                   = 0xab,
    OP_SUB_DOUBLE                   = 0xac,
    OP_MUL_DOUBLE                   = 0xad,
    OP_DIV_DOUBLE                   = 0xae,
    OP_REM_DOUBLE                   = 0xaf,
    OP_ADD_INT_2ADDR                = 0xb0,
    OP_SUB_INT_2ADDR                = 0xb1,
    OP_MUL_INT_2ADDR                = 0xb2,
    OP_DIV_INT_2ADDR                = 0xb3,
    OP_REM_INT_2ADDR                = 0xb4,
    OP_AND_INT_2ADDR                = 0xb5,
    OP_OR_INT_2ADDR                 = 0xb6,
    OP_XOR_INT_2ADDR                = 0xb7,
    OP_SHL_INT_2ADDR                = 0xb8,
    OP_SHR_INT_2ADDR                = 0xb9,
    OP_USHR_INT_2ADDR               = 0xba,
    OP_ADD_LONG_2ADDR               = 0xbb,
    OP_SUB_LONG_2ADDR               = 0xbc,
    OP_MUL_LONG_2ADDR               = 0xbd,
    OP_DIV_LONG_2ADDR               = 0xbe,
    OP_REM_LONG_2ADDR               = 0xbf,
    OP_AND_LONG_2ADDR               = 0xc0,
    OP_OR_LONG_2ADDR                = 0xc1,
    OP_XOR_LONG_2ADDR               = 0xc2,
    OP_SHL_LONG_2ADDR               = 0xc3,
    OP_SHR_LONG_2ADDR               = 0xc4,
    OP_USHR_LONG_2ADDR              = 0xc5,
    OP_ADD_FLOAT_2ADDR              = 0xc6,
    OP_SUB_FLOAT_2ADDR              = 0xc7,
    OP_MUL_FLOAT_2ADDR              = 0xc8,
    OP_DIV_FLOAT_2ADDR              = 0xc9,
    OP_REM_FLOAT_2ADDR              = 0xca,
    OP_ADD_DOUBLE_2ADDR             = 0xcb,
    OP_SUB_DOUBLE_2ADDR             = 0xcc,
    OP_MUL_DOUBLE_2ADDR             = 0xcd,
    OP_DIV_DOUBLE_2ADDR             = 0xce,
    OP_REM_DOUBLE_2ADDR             = 0xcf,
    OP_ADD_INT_LIT16                = 0xd0,
    OP_RSUB_INT                     = 0xd1,
    OP_MUL_INT_LIT16                = 0xd2,
    OP_DIV_INT_LIT16                = 0xd3,
    OP_REM_INT_LIT16                = 0xd4,
    OP_AND_INT_LIT16                = 0xd5,
    OP_OR_INT_LIT16                 = 0xd6,
    OP_XOR_INT_LIT16                = 0xd7,
    OP_ADD_INT_LIT8                 = 0xd8,
    OP_RSUB_INT_LIT8                = 0xd9,
    OP_MUL_INT_LIT8                 = 0xda,
    OP_DIV_INT_LIT8                 = 0xdb,
    OP_REM_INT_LIT8                 = 0xdc,
    OP_AND_INT_LIT8                 = 0xdd,
    OP_OR_INT_LIT8                  = 0xde,
    OP_XOR_INT_LIT8                 = 0xdf,
    OP_SHL_INT_LIT8                 = 0xe0,
    OP_SHR_INT_LIT8                 = 0xe1,
    OP_USHR_INT_LIT8                = 0xe2,
    OP_INVOKE_POLYMORPHIC           = 0xfa,
    OP_INVOKE_POLYMORPHIC_RANGE     = 0xfb,
    OP_INVOKE_CUSTOM                = 0xfc,
    OP_INVOKE_CUSTOM_RANGE          = 0xfd,
    OP_CONST_METHOD_HANDLE          = 0xfe,
    OP_CONST_METHOD_TYPE            = 0xff,
};

// 获取指令名称（用于调试）
const char* getOpcodeName(DexOpcode opcode);

// 获取指令格式
DexOpcodeFormat getOpcodeFormat(DexOpcode opcode);

// 获取指令长度（单位：16位代码单元）
int getOpcodeWidth(DexOpcode opcode);

} // namespace tvbox
