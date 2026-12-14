#include "dex/dex_bundle.h"
#include "exception_probe_host.h"
#include <fstream>

using namespace tvbox;
namespace {
constexpr char writer[] = "Lcom/google/zxing/MultiFormatWriter;";
constexpr char matrix[] = "Lcom/google/zxing/common/BitMatrix;";
constexpr char builder[] = "Landroid/app/AlertDialog$Builder;";
constexpr char dialog[] = "Landroid/app/AlertDialog;";
constexpr char encodeBase[] = "(Ljava/lang/String;Lcom/google/zxing/BarcodeFormat;II";
struct DialogProbe : BytecodeInterpreter {
    using BytecodeInterpreter::BytecodeInterpreter;
    std::string events;
    Value callInterfaceMethod(const std::string&, const std::string& name, const std::string&,
                              const std::vector<Value>& args) override {
        events += name;
        if (name == "onCancel") callMethod(dialog, "cancel", "()V", {args.at(1)});
        return {};
    }
};
} // namespace

int main(int argc, char** argv) {
    DexBundle bundle;
    ObjectHeap heap;
    DialogProbe vm(bundle, heap);
    const auto receiver = Value::makeObject(vm.newObject(writer));
    const auto format = zxingConstant(vm, "Lcom/google/zxing/BarcodeFormat;", "QR_CODE");
    vm.callMethod(writer, "<init>", "()V", {receiver});
    const auto simple = vm.callMethod(writer, "encode", std::string(encodeBase) + ")" + matrix,
        {receiver, Value::makeString("123"), format, Value::makeInt(0), Value::makeInt(0)});
    auto dim = [&](const Value& value, const char* method) {
        return vm.callMethod(matrix, method, "()I", {value}).asInt();
    };
    auto pixel = [&](const Value& value, int x, int y) {
        return vm.callMethod(matrix, "get", "(II)Z", {value, Value::makeInt(x), Value::makeInt(y)}).asBool();
    };
    if (vm.callFailed() || !simple.asObject() || dim(simple, "getWidth") != 29 || dim(simple, "getHeight") != 29 ||
        pixel(simple, 3, 4) || !pixel(simple, 4, 4) || pixel(simple, 5, 5) || !pixel(simple, 6, 6)) return 1;
    auto* map = vm.newMap();
    auto hint = [&](const char* name, const Value& value) {
        const auto key = zxingConstant(vm, "Lcom/google/zxing/EncodeHintType;", name);
        vm.callMethod("Ljava/util/HashMap;", "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                      {Value::makeObject(map), key, value});
    };
    hint("CHARACTER_SET", Value::makeString("UTF-8"));
    hint("ERROR_CORRECTION", zxingConstant(vm, "Lcom/google/zxing/qrcode/decoder/ErrorCorrectionLevel;", "H"));
    hint("MARGIN", Value::makeInt(2));
    const auto qr = vm.callMethod(writer, "encode", std::string(encodeBase) + "Ljava/util/Map;)" + matrix,
        {receiver, Value::makeString(u8"TVBoxCore-测试"), format, Value::makeInt(320), Value::makeInt(264), Value::makeObject(map)});
    // 16 UTF-8 bytes + ECI at level H require version 3 (29 modules).
    if (vm.callFailed() || !qr.asObject() || dim(qr, "getWidth") != 320 || dim(qr, "getHeight") != 264 ||
        pixel(qr, 43, 16) || !pixel(qr, 44, 16) || pixel(qr, 44, 15)) return 2;
    if (argc == 2) {
        std::ofstream pgm(argv[1], std::ios::binary);
        pgm << "P5\n320 264\n255\n";
        for (int y = 0; y < 264; ++y)
            for (int x = 0; x < 320; ++x) pgm.put(pixel(qr, x, y) ? 0 : static_cast<char>(255));
        if (!pgm || vm.callFailed()) return 3;
    }
    ExceptionProbeHost bad(bundle, heap);
    bad.callMethod(matrix, "get", "(II)Z", {qr, Value::makeInt(320), Value::makeInt(0)});
    if (bad.exception != "Ljava/lang/ArrayIndexOutOfBoundsException;") return 4;
    ExceptionProbeHost invalid(bundle, heap);
    invalid.callMethod(writer, "encode", std::string(encodeBase) + ")" + matrix,
        {receiver, Value::makeString("abc"), format, Value::makeInt(-1), Value::makeInt(0)});
    if (invalid.exception != "Ljava/lang/IllegalArgumentException;") return 5;
    const auto b = Value::makeObject(vm.newObject(builder));
    const auto listener = Value::makeObject(vm.newObject("Ljava/lang/Object;"));
    for (const std::string event : {"Cancel", "Dismiss"}) {
        const auto signature = "(Landroid/content/DialogInterface$On" + event + "Listener;)" + builder;
        if (vm.callMethod(builder, "setOn" + event + "Listener", signature, {b, listener}).asObject() != b.asObject()) return 6;
    }
    const auto d = vm.callMethod(builder, "show", "()Landroid/app/AlertDialog;", {b});
    if (!d.asObject() || !vm.events.empty()) return 7;
    vm.callMethod(dialog, "cancel", "()V", {d});
    vm.callMethod(dialog, "cancel", "()V", {d});
    if (vm.events != "onCancelonDismiss" || vm.callMethod(dialog, "isShowing", "()Z", {d}).asBool()) return 8;
    vm.callMethod(dialog, "show", "()V", {d});
    vm.callMethod(dialog, "dismiss", "()V", {d});
    if (vm.events != "onCancelonDismissonDismiss" || vm.callFailed()) return 9;
    return 0;
}
