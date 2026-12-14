#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"

using namespace tvbox;

namespace {
constexpr auto stream = "Ljava/util/stream/Stream;";
constexpr auto consumer = "(Ljava/util/function/Consumer;)V";

class StreamHost : public BytecodeInterpreter {
public:
    using BytecodeInterpreter::BytecodeInterpreter;
    std::vector<int> seen;
    bool fail = false;

    Value callInterfaceMethod(const std::string& owner, const std::string& name,
                              const std::string& descriptor, const std::vector<Value>& args) override {
        if (owner == "Ljava/util/function/Predicate;" && name == "test")
            return Value::makeBool(args.at(1).asInt() % 2 != 0);
        if (owner == "Ljava/util/function/Function;" && name == "apply")
            return Value::makeInt(args.at(1).asInt() + 1);
        if (owner == "Ljava/util/function/Consumer;" && name == "accept" && descriptor == "(Ljava/lang/Object;)V") {
            seen.push_back(args.at(1).asInt());
            if (fail) throwException("Ljava/lang/IllegalArgumentException;", "stop");
            return Value();
        }
        return BytecodeInterpreter::callInterfaceMethod(owner, name, descriptor, args);
    }

    Value source(bool empty = false) {
        auto* list = newList();
        if (!empty) for (int n : {3, 2, 1}) list->add(Value::makeInt(n));
        return callMethod("Ljava/util/List;", "stream", "()Ljava/util/stream/Stream;", {Value::makeObject(list)});
    }
};
}

int main() {
    DexBundle bundle;
    ObjectHeap heap;
    StreamHost host(bundle, heap);
    const auto callback = Value::makeObject(host.newObject("LTestCallback;"));
    auto items = host.source();
    items = host.callMethod(stream, "filter", "(Ljava/util/function/Predicate;)Ljava/util/stream/Stream;", {items, callback});
    items = host.callMethod(stream, "map", "(Ljava/util/function/Function;)Ljava/util/stream/Stream;", {items, callback});
    host.callMethod(stream, "forEach", consumer, {items, callback});
    if (host.callFailed() || host.seen != std::vector<int>{4, 2}) return 1;
    host.callMethod(stream, "forEach", consumer, {items, callback});
    if (!host.callFailed() || host.seen.size() != 2) return 2;

    StreamHost empty(bundle, heap);
    empty.callMethod(stream, "forEach", consumer, {empty.source(true), callback});
    if (empty.callFailed() || !empty.seen.empty()) return 3;
    empty.callMethod(stream, "forEach", consumer, {empty.source(true), Value()});
    if (!empty.callFailed()) return 4;

    StreamHost throwing(bundle, heap);
    throwing.fail = true;
    throwing.callMethod(stream, "forEachOrdered", consumer, {throwing.source(), callback});
    if (!throwing.callFailed() || throwing.seen != std::vector<int>{3}) return 5;
    return 0;
}
