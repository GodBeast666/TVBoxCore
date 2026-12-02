#include <iostream>

#include "dex/dex_bundle.h"
#include "json/json_builder.h"

namespace {

void writeClass(tvbox::JsonBuilder& json, const tvbox::DexFile& dex,
                const tvbox::ClassInfo& cls, const std::string& entry) {
    json.beginObject().key("class").value(cls.name).key("dex").value(entry)
        .key("super").value(cls.super_name).key("methods").beginArray();
    for (const auto* methods : {&cls.direct_methods, &cls.virtual_methods}) {
        for (const auto index : *methods) {
            const auto* method = dex.getMethod(index);
            if (!method) continue;
            json.beginObject().key("signature").value(method->name + method->descriptor)
                .key("native").value(method->is_native).key("abstract").value(method->is_abstract)
                .key("code_offset").value(static_cast<int64_t>(method->code_off)).endObject();
        }
    }
    json.endArray().endObject();
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string path = argv[1];
    tvbox::JsonBuilder json;
    json.beginObject().key("classes").beginArray();
    std::string error;
    if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".dex") == 0) {
        tvbox::DexFile dex;
        if (!dex.loadFromFile(path)) {
            std::cerr << dex.lastError() << '\n';
            return 1;
        }
        for (uint32_t index = 0; index < dex.classCount(); ++index) {
            if (const auto* cls = dex.getClass(index)) writeClass(json, dex, *cls, "classes.dex");
        }
    } else {
        tvbox::DexBundle bundle;
        if (!bundle.load(path, error)) {
            std::cerr << error << '\n';
            return 1;
        }
        for (const auto& name : bundle.classNames()) {
            const auto* dex = bundle.findDex(name);
            if (const auto* cls = dex->findClass(name)) writeClass(json, *dex, *cls, bundle.entryName(*dex));
        }
    }
    json.endArray().key("warning").value(error).endObject();
    std::cout << json.str() << '\n';
}
