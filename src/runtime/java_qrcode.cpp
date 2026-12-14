#include "runtime/builtin_methods.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"
#include <qrcodegen.hpp>

#include <algorithm>
#include <charconv>

namespace tvbox {
namespace {
using qrcodegen::QrCode;
using qrcodegen::QrSegment;
constexpr char kFormat[] = "Lcom/google/zxing/BarcodeFormat;";
constexpr char kHint[] = "Lcom/google/zxing/EncodeHintType;";
constexpr char kLevel[] = "Lcom/google/zxing/qrcode/decoder/ErrorCorrectionLevel;";
constexpr char kMatrix[] = "Lcom/google/zxing/common/BitMatrix;";
constexpr char kIllegal[] = "Ljava/lang/IllegalArgumentException;";
constexpr char kWriterError[] = "Lcom/google/zxing/WriterException;";

JavaObject* object(const Value& value) { return static_cast<JavaObject*>(value.asObject()); }
std::string label(const Value& value) {
    const auto* obj = object(value);
    if (obj && obj->hasField("java.lang.Enum.name")) return obj->getField("java.lang.Enum.name").asString();
    return javaStringOf(value);
}

Value encode(InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
    const auto fail = [&](const char* type, const char* message) {
        host.throwException(type, message);
        return Value();
    };
    if (args.size() < 5 || args[1].isNull() || !object(args[2]))
        return fail("Ljava/lang/NullPointerException;", "Missing QR content or format");
    if (label(args[2]) != "QR_CODE") return fail(kIllegal, "Unsupported barcode format");
    const auto text = javaStringOf(args[1]);
    if (text.empty() || args[3].asInt() < 0 || args[4].asInt() < 0) return fail(kIllegal, "Invalid QR input");
    if (text.size() > 7089) return fail(kWriterError, "QR content too long");
    int margin = 4;
    auto level = QrCode::Ecc::LOW;
    std::string charset;
    if (args.size() > 5 && object(args[5])) {
        const auto* hints = dynamic_cast<JavaMap*>(object(args[5]));
        if (!hints) return fail(kIllegal, "Expected QR hints map");
        for (const auto& [slot, value] : hints->entries) {
            const auto key = hints->objectKey(slot);
            const auto name = object(key) ? label(key) : slot;
            const auto hint = label(value);
            if (name == "MARGIN") {
                const auto end = hint.data() + hint.size();
                const auto result = std::from_chars(hint.data(), end, margin);
                if (result.ec != std::errc{} || result.ptr != end || margin < 0 || margin > 4096)
                    return fail(kIllegal, "Invalid QR margin");
            } else if (name == "ERROR_CORRECTION") {
                if (hint == "H") level = QrCode::Ecc::HIGH;
                else if (hint == "Q") level = QrCode::Ecc::QUARTILE;
                else if (hint == "M") level = QrCode::Ecc::MEDIUM;
                else if (hint != "L") return fail(kIllegal, "Invalid QR correction level");
            } else if (name == "CHARACTER_SET") {
                charset = str::toUpper(hint);
            }
        }
    }
    try {
        std::vector<QrSegment> segments;
        const bool utf8 = charset == "UTF-8" || charset == "UTF8";
        if (!charset.empty() && !utf8 && charset != "ISO-8859-1" && charset != "ISO8859_1")
            return fail(kWriterError, "Unsupported QR charset");
        if (text.find('\0') == std::string::npos && QrSegment::isNumeric(text.c_str())) {
            segments.push_back(QrSegment::makeNumeric(text.c_str()));
        } else if (text.find('\0') == std::string::npos && QrSegment::isAlphanumeric(text.c_str())) {
            segments.push_back(QrSegment::makeAlphanumeric(text.c_str()));
        } else {
            std::vector<uint8_t> bytes;
            if (utf8) {
                segments.push_back(QrSegment::makeEci(26));
                bytes.assign(text.begin(), text.end());
            } else {
                if (!charset.empty()) segments.push_back(QrSegment::makeEci(3));
                for (const auto ch : str::utf8ToUtf16(text)) {
                    if (ch >= 0xdc00 && ch <= 0xdfff) continue;
                    bytes.push_back(ch <= 255 ? static_cast<uint8_t>(ch) : '?');
                }
            }
            segments.push_back(QrSegment::makeBytes(bytes));
        }
        const auto qr = QrCode::encodeSegments(segments, level, 1, 40, -1, false);
        const int n = qr.getSize(), extent = n + 2 * margin;
        const int width = std::max<int>(extent, args[3].asInt()), height = std::max<int>(extent, args[4].asInt());
        const int scale = std::min(width, height) / extent;
        // Store just the symbol, not the requested (potentially huge) canvas.
        std::string modules(n * n, '0');
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                if (qr.getModule(x, y)) modules[y * n + x] = '1';
        auto* result = host.newObject(kMatrix);
        if (!result) return {};
        result->setField("width", Value::makeInt(width));
        result->setField("height", Value::makeInt(height));
        result->setField("scale", Value::makeInt(scale));
        result->setField("size", Value::makeInt(n));
        result->setField("modules", Value::makeString(std::move(modules)));
        return Value::makeObject(result);
    } catch (const qrcodegen::data_too_long&) {
        return fail(kWriterError, "QR content too long");
    }
}
} // namespace

Value zxingConstant(InterpreterHost& host, const std::string& owner, const std::string& name) {
    static const std::vector<std::string> formats = {"AZTEC", "CODABAR", "CODE_39", "CODE_93", "CODE_128",
        "DATA_MATRIX", "EAN_8", "EAN_13", "ITF", "MAXICODE", "PDF_417", "QR_CODE", "RSS_14", "RSS_EXPANDED",
        "UPC_A", "UPC_E", "UPC_EAN_EXTENSION"};
    static const std::vector<std::string> hints = {"ERROR_CORRECTION", "CHARACTER_SET", "DATA_MATRIX_SHAPE",
        "MIN_SIZE", "MAX_SIZE", "MARGIN", "PDF417_COMPACT", "PDF417_COMPACTION", "PDF417_DIMENSIONS",
        "AZTEC_LAYERS", "QR_VERSION", "QR_MASK_PATTERN", "GS1_FORMAT"};
    static const std::vector<std::string> levels = {"L", "M", "Q", "H"};
    const auto* names = owner == kFormat ? &formats : owner == kHint ? &hints : owner == kLevel ? &levels : nullptr;
    if (!names) return {};
    const auto it = std::find(names->begin(), names->end(), name);
    if (it == names->end()) return {};
    auto* value = host.newObject(owner);
    if (!value) return {};
    value->setField("java.lang.Enum.name", Value::makeString(name));
    value->setField("java.lang.Enum.ordinal", Value::makeInt(static_cast<int>(it - names->begin())));
    return Value::makeObject(value);
}

void registerQrCodeBuiltins(BuiltinRegistry& registry) {
    for (const auto* owner : {kFormat, kHint, kLevel}) {
        for (const auto* name : {"name", "ordinal", "toString"}) {
            registry.registerMethod(owner, name, [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string& method) {
                return object(args[0])->getField(method == "ordinal" ? "java.lang.Enum.ordinal" : "java.lang.Enum.name");
            });
        }
    }
    for (const std::string owner : {"Lcom/google/zxing/MultiFormatWriter;", "Lcom/google/zxing/qrcode/QRCodeWriter;"}) {
        registry.registerMethod(owner + "-><init>()V", [](auto&, const auto&, const auto&, const auto&) { return Value(); });
        for (const std::string suffix : {"", "Ljava/util/Map;"})
            registry.registerMethod(owner + "->encode(Ljava/lang/String;Lcom/google/zxing/BarcodeFormat;II" + suffix + ")" + kMatrix, encode);
    }
    for (const auto* name : {"getWidth", "getHeight"}) {
        registry.registerMethod(kMatrix, name, [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string& method) {
            return object(args[0])->getField(method == "getWidth" ? "width" : "height");
        });
    }
    registry.registerMethod(std::string(kMatrix) + "->get(II)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* matrix = object(args[0]);
            const int w = matrix->getField("width").asInt(), h = matrix->getField("height").asInt();
            const int x = args[1].asInt(), y = args[2].asInt();
            const int n = matrix->getField("size").asInt(), s = matrix->getField("scale").asInt();
            if (x < 0 || y < 0 || x >= w || y >= h || s <= 0) {
                host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "BitMatrix coordinate out of bounds");
                return Value();
            }
            const int dx = x - (w - n * s) / 2, dy = y - (h - n * s) / 2;
            if (dx < 0 || dy < 0 || dx >= n * s || dy >= n * s) return Value::makeBool(false);
            return Value::makeBool(matrix->getField("modules").stringValue()[dy / s * n + dx / s] == '1');
        });
}
} // namespace tvbox
