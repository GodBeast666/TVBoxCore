#include "runtime/builtin_methods.h"

#include "runtime/java_json.h"
#include "runtime/java_string.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace tvbox {
namespace {

constexpr char kApplication[] = "Landroid/app/Application;";
constexpr char kContext[] = "Landroid/content/Context;";
constexpr char kFile[] = "Ljava/io/File;";
constexpr char kPackageManager[] = "Landroid/content/pm/PackageManager;";
constexpr char kApplicationInfo[] = "Landroid/content/pm/ApplicationInfo;";
constexpr char kDefaultPackageName[] = "com.fongmi.android.tv";
constexpr char kPreferences[] = "Landroid/content/SharedPreferences;";
constexpr char kEditor[] = "Landroid/content/SharedPreferences$Editor;";
constexpr char kLooper[] = "Landroid/os/Looper;";
constexpr char kHandler[] = "Landroid/os/Handler;";
constexpr char kSharedPreferences[] = "Landroid/content/SharedPreferences;";
constexpr char kToast[] = "Landroid/widget/Toast;";
constexpr char kDialog[] = "Landroid/app/Dialog;";
constexpr char kAlert[] = "Landroid/app/AlertDialog;";
constexpr char kBuilder[] = "Landroid/app/AlertDialog$Builder;";
constexpr char kEdit[] = "Landroid/widget/EditText;";
constexpr char kFrame[] = "Landroid/widget/FrameLayout;";
constexpr char kResources[] = "Landroid/content/res/Resources;";
constexpr char kMetrics[] = "Landroid/util/DisplayMetrics;";

struct DialogButton {
    const char* setter;
    const char* id;
    int which;
};
constexpr DialogButton kButtons[] = {
    {"setNegativeButton", "negative", -2}, {"setNeutralButton", "neutral", -3},
    {"setPositiveButton", "positive", -1},
};

JavaObject* object(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

void presentInputDialog(InterpreterHost& host, const Value& receiver) {
    auto& dialog = *object(receiver);
    auto* input = object(dialog.getField("input"));
    if (!input || !dialog.getField("showing").asBool() || !dialog.hasField("dismissListener")) return;
    dialog.setField("showing", Value::makeBool(false));
    JsonValue spec = JsonValue::makeObject();
    spec.set("title", JsonValue::makeString(javaStringOf(dialog.getField("setTitle"))));
    spec.set("androidInput", JsonValue::makeBool(true));
    JsonValue fields = JsonValue::makeArray();
    JsonValue field = JsonValue::makeObject();
    field.set("id", JsonValue::makeString("text"));
    field.set("type", JsonValue::makeString("text"));
    fields.push(std::move(field));
    spec.set("fields", std::move(fields));
    JsonValue buttons = JsonValue::makeArray();
    for (const auto& entry : kButtons) {
        if (!dialog.hasField(entry.setter)) continue;
        JsonValue button = JsonValue::makeObject();
        button.set("id", JsonValue::makeString(entry.id));
        button.set("label", JsonValue::makeString(javaStringOf(dialog.getField(entry.setter))));
        buttons.push(std::move(button));
    }
    spec.set("buttons", std::move(buttons));
    const auto definition = Value::makeObject(host.heap().create<JavaJsonObject>(spec));
    const auto reply = host.spiderDialog(definition, {});
    if (const auto* result = dynamic_cast<JavaJsonObject*>(object(reply))) {
        input->setField("text", Value::makeString(result->value.get("values").get("text").asString()));
        for (const auto& entry : kButtons) {
            if (result->value.get("button").asString() != entry.id) continue;
            const auto listener = dialog.getField(entry.id);
            if (object(listener)) host.callInterfaceMethod("Landroid/content/DialogInterface$OnClickListener;",
                "onClick", "(Landroid/content/DialogInterface;I)V", {listener, receiver, Value::makeInt(entry.which)});
            break;
        }
    }
    const auto listener = dialog.getField("dismissListener");
    if (!host.callFailed() && object(listener)) {
        host.callInterfaceMethod("Landroid/content/DialogInterface$OnDismissListener;", "onDismiss",
            "(Landroid/content/DialogInterface;)V", {listener, receiver});
    }
}

Value memberObject(InterpreterHost& host, JavaObject& parent, const std::string& name,
                   const char* type);

Value file(InterpreterHost& host, const std::string& path) {
    auto* result = host.newObject(kFile);
    result->setField("path", Value::makeString(path));
    return Value::makeObject(result);
}

Value applicationInfo(InterpreterHost& host, const Value& package) {
    auto* info = host.newObject(kApplicationInfo);
    info->setField("packageName", package);
    info->setField("enabled", Value::makeBool(true));
    return Value::makeObject(info);
}

Value sharedPreferences(InterpreterHost& host, JavaObject& context, const std::string& name) {
    auto prefs = memberObject(host, context, "preferences/" + name, kSharedPreferences);
    auto* prefs_object = object(prefs);
    if (!prefs_object->hasField("values")) {
        prefs_object->setField("values", Value::makeObject(host.newMap()));
    }
    return prefs;
}

Value memberObject(InterpreterHost& host, JavaObject& parent, const std::string& name,
                   const char* type) {
    if (parent.hasField(name)) return parent.getField(name);
    const auto value = Value::makeObject(host.newObject(type));
    parent.setField(name, value);
    return value;
}

} // namespace

void registerAndroidContextBuiltins(BuiltinRegistry& registry) {
    const auto configureToast = [](JavaObject& toast, const Value& text, const Value& duration) {
        toast.setField("text", text);
        toast.setField("duration", duration);
    };
    registry.registerMethod(std::string(kToast) + "-><init>(Landroid/content/Context;)V",
        [configureToast](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            configureToast(*object(args[0]), Value::makeString(""), Value::makeInt(0));
            return Value();
        });
    for (const char* text_type : {"Ljava/lang/CharSequence;", "Ljava/lang/String;"}) {
        registry.registerMethod(std::string(kToast) + "->makeText(Landroid/content/Context;" + text_type +
                                "I)Landroid/widget/Toast;",
            [configureToast](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* toast = host.newObject(kToast);
                configureToast(*toast, args[1], args[2]);
                return Value::makeObject(toast);
            });
    }
    registry.registerMethod(std::string(kToast) + "->setText(Ljava/lang/CharSequence;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("text", args[1]);
            return Value();
        });
    registry.registerMethod(std::string(kToast) + "->setDuration(I)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("duration", args[1]);
            return Value();
        });
    registry.registerMethod(std::string(kToast) + "->getDuration()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("duration");
        });
    registry.registerMethod(std::string(kToast) + "->show()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            TVBOX_LOGD("android", "Toast.show called (message omitted)");
            return Value();
        });
    registry.registerMethod(std::string(kToast) + "->cancel()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });

    registry.registerMethod("Landroid/app/ActivityThread;", "currentApplication",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.application();
        });
    registry.registerMethod("Landroid/app/Activity;", "getComponentName",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* activity = args.empty() ? nullptr : object(args[0]);
            if (activity == nullptr) return Value::makeObject(nullptr);
            auto component = memberObject(host, *activity, "componentName", "Landroid/content/ComponentName;");
            if (!object(component)->hasField("className")) {
                object(component)->setField("className", Value::makeString("com.misatv.TVBoxActivity"));
            }
            return component;
        });
    registry.registerMethod("Landroid/app/Activity;", "getWindow",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.empty() || object(args[0]) == nullptr) return Value::makeObject(nullptr);
            return memberObject(host, *object(args[0]), "window", "Landroid/view/Window;");
        });
    registry.registerMethod("Landroid/view/Window;", "getDecorView",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.empty() || object(args[0]) == nullptr) return Value::makeObject(nullptr);
            return memberObject(host, *object(args[0]), "decorView", "Landroid/view/View;");
        });
    registry.registerMethod("Landroid/content/ComponentName;", "getClassName",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return args.empty() ? Value() : object(args[0])->getField("className");
        });
    registry.registerMethod("Landroid/webkit/WebView;", "<init>",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (!args.empty() && object(args[0]) != nullptr) {
                object(args[0])->setField("settings", Value::makeObject(host.newObject("Landroid/webkit/WebSettings;")));
            }
            return Value();
        });
    registry.registerMethod("Landroid/webkit/WebView;", "getSettings",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.empty() || object(args[0]) == nullptr) return Value::makeObject(nullptr);
            return memberObject(host, *object(args[0]), "settings", "Landroid/webkit/WebSettings;");
        });
    registry.registerMethod("Landroid/webkit/WebSettings;", "getUserAgentString",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString("Mozilla/5.0 (Linux; Android 13) AppleWebKit/537.36 Chrome/120.0 Mobile Safari/537.36");
        });
    registry.registerMethod("Landroid/webkit/WebSettings;", "setUserAgentString",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod("Landroid/preference/PreferenceManager;", "getDefaultSharedPreferences",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* context = args.empty() ? nullptr : object(args[0]);
            auto* application = object(host.application());
            if (context == nullptr) context = application;
            if (context == nullptr) return Value::makeObject(nullptr);
            return sharedPreferences(host, *context, "__default__");
        });
    registry.registerMethod(kBuilder, "<init>",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    for (const char* method : {"setTitle", "setSingleChoiceItems",
                               "setMessage", "setView", "setCancelable"}) {
        registry.registerMethod(kBuilder, method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                if (args.size() > 1) object(args[0])->setField(name, args[1]);
                return args.empty() ? Value() : args[0];
            });
    }
    for (const auto& button : kButtons) {
        registry.registerMethod(kBuilder, button.setter,
            [button](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (args.size() > 1) object(args[0])->setField(button.setter, args[1]);
                if (args.size() > 2) object(args[0])->setField(button.id, args[2]);
                return args[0];
            });
    }
    for (const char* method : {"create", "show"}) {
        registry.registerMethod(kBuilder, method,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* dialog = host.newObject(kAlert);
                dialog->fields = object(args[0])->fields;
                const auto* view = object(dialog->getField("setView"));
                if (view && view->class_name == kEdit) dialog->setField("input", dialog->getField("setView"));
                else if (view) dialog->setField("input", view->getField("input"));
                dialog->setField("showing", Value::makeBool(name == "show"));
                return Value::makeObject(dialog);
            });
    }
    for (const char* owner : {kDialog, kAlert}) {
        registry.registerMethod(owner, "setOnDismissListener",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("dismissListener", args[1]);
                presentInputDialog(host, args[0]);
                return Value();
            });
        registry.registerMethod(owner, "show",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("showing", Value::makeBool(true));
                presentInputDialog(host, args[0]);
                return Value();
            });
        for (const char* method : {"setCanceledOnTouchOutside", "dismiss"}) {
            registry.registerMethod(owner, method,
                [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
        }
    }
    for (const char* view : {kFrame, kEdit, "Landroid/widget/FrameLayout$LayoutParams;"}) {
        registry.registerMethod(view, "<init>",
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    }
    for (const char* view : {kFrame, "Landroid/view/ViewGroup;"}) {
        registry.registerMethod(view, "addView",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (args.size() > 1 && object(args[1]) && object(args[1])->class_name == kEdit) {
                    object(args[0])->setField("input", args[1]);
                }
                return Value();
            });
    }
    registry.registerMethod(kEdit, "getText",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeString(javaStringOf(object(args[0])->getField("text")));
        });
    for (const char* context : {kContext, kApplication, "Landroid/app/Activity;"}) {
        registry.registerMethod(context, "getResources",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                return memberObject(host, *object(args[0]), "resources", kResources);
            });
    }
    registry.registerMethod(kResources, "getDisplayMetrics",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto metrics = memberObject(host, *object(args[0]), "metrics", kMetrics);
            object(metrics)->setField("Landroid/util/DisplayMetrics;->density:F", Value::makeFloat(1.0f));
            return metrics;
        });
    registry.registerMethod("Landroid/app/Dialog;", "isShowing",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(false);
        });
    registry.registerMethod(kLooper, "myLooper",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject(kLooper));
        });
    registry.registerMethod("Ljava/util/concurrent/Executors;", "newFixedThreadPool",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject("Ljava/util/concurrent/ExecutorService;"));
        });
    registry.registerMethod("Ljava/util/concurrent/Executor;", "execute",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* runnable = args.size() > 1 ? object(args[1]) : nullptr;
            if (runnable == nullptr) return Value();
            host.callMethod(runnable->class_name, "run", "()V", {Value::makeObject(runnable)});
            return Value();
        });
    registry.registerMethod("Ljava/util/concurrent/ExecutorService;", "execute",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* runnable = args.size() > 1 ? object(args[1]) : nullptr;
            if (runnable == nullptr) return Value();
            host.callMethod(runnable->class_name, "run", "()V", {Value::makeObject(runnable)});
            return Value();
        });
    registry.registerMethod("Ljava/util/concurrent/atomic/AtomicReference;", "<init>",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() > 1) object(args[0])->setField("value", args[1]);
            return Value();
        });
    for (const char* name : {"get", "getAndSet"}) {
        registry.registerMethod("Ljava/util/concurrent/atomic/AtomicReference;", name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* self = object(args[0]);
                const auto previous = self->getField("value");
                if (name == std::string("getAndSet") && args.size() > 1) self->setField("value", args[1]);
                return previous;
            });
    }
    registry.registerMethod("Ljava/util/concurrent/atomic/AtomicReference;", "set",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() > 1 && object(args[0]) != nullptr) object(args[0])->setField("value", args[1]);
            return Value();
        });

    for (const char* type : {kContext, kApplication, "Landroid/content/ContextWrapper;"}) {
        for (const char* method : {"getApplicationContext", "getBaseContext"}) {
            registry.registerMethod(type, method,
                [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                    const auto app = host.application();
                    return object(app) == nullptr ? args[0] : app;
                });
        }
        registry.registerMethod(type, "getPackageName",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* context = args.empty() ? nullptr : object(args[0]);
                const auto field = context == nullptr ? Value::makeVoid()
                                                      : context->getField("packageName");
                const auto result = context == nullptr || field.type == ValueType::VOID || field.isNull()
                    ? Value::makeString(kDefaultPackageName)
                    : field;
                TVBOX_LOGD("android", "Context.getPackageName receiver=%s result=%s",
                           context == nullptr ? "null" : context->class_name.c_str(),
                           javaStringOf(result).c_str());
                return result;
            });
        registry.registerMethod(type, "getPackageManager",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                return memberObject(host, *object(args[0]), "packageManager", kPackageManager);
            });
        registry.registerMethod(type, "getApplicationInfo",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* context = args.empty() ? nullptr : object(args[0]);
                const auto field = context == nullptr ? Value::makeVoid()
                                                      : context->getField("packageName");
                const auto package_name = context == nullptr || field.type == ValueType::VOID || field.isNull()
                    ? Value::makeString(kDefaultPackageName)
                    : field;
                return applicationInfo(host, package_name);
            });
        registry.registerMethod(type, "getDatabasePath",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* context = args.empty() ? nullptr : object(args[0]);
                auto base = context == nullptr ? std::string() : javaStringOf(context->getField("filesDir"));
                if (base.empty()) base = fsutil::joinPath(fsutil::tempDirectory(), "tvbox");
                auto database_dir = fsutil::joinPath(base, "databases");
                fsutil::createDirectories(database_dir);
                auto name = args.size() > 1 ? javaStringOf(args[1]) : std::string("default.db");
                return file(host, fsutil::joinPath(database_dir, name));
            });
        for (const char* method : {"getCacheDir", "getFilesDir", "getExternalFilesDir", "getExternalCacheDir"}) {
            registry.registerMethod(type, method,
                [](InterpreterHost& host, const std::vector<Value>& args,
                   const std::string&, const std::string& method) {
                    auto path = javaStringOf(object(args[0])->getField("cacheDir"));
                    if (method == "getFilesDir" || method == "getExternalFilesDir") {
                        path = fsutil::joinPath(path, "files");
                        fsutil::createDirectories(path);
                    }
                    return file(host, path);
                });
        }
        registry.registerMethod(type, "getSharedPreferences",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* application = object(host.application());
                auto* context = application == nullptr ? object(args[0]) : application;
                return sharedPreferences(host, *context, javaStringOf(args[1]));
            });
    }

    registry.registerMethod(kPackageManager, "getApplicationInfo",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            host.throwException("Landroid/content/pm/PackageManager$NameNotFoundException;",
                                javaStringOf(args.size() > 1 ? args[1] : Value::makeString("")));
            return Value();
        });
    registry.registerMethod(kPackageManager, "getPackageInfo",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            host.throwException("Landroid/content/pm/PackageManager$NameNotFoundException;",
                                javaStringOf(args.size() > 1 ? args[1] : Value::makeString("")));
            return Value();
        });
    registry.registerMethod("Landroid/text/TextUtils;", "isEmpty",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(javaStringOf(args[0]).empty() ||
                                   (args[0].type == ValueType::INT && args[0].asInt() == 0));
        });
    registry.registerMethod(kLooper, "getMainLooper",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            auto* app = object(host.application());
            return app == nullptr ? Value::makeObject(nullptr) : memberObject(host, *app, "mainLooper", kLooper);
        });
    registry.registerMethod(kHandler, "<init>",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() > 1) object(args[0])->setField("looper", args[1]);
            return Value();
        });
    registry.registerMethod(kHandler, "post", [](InterpreterHost& host, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        auto* runnable = args.size() > 1 ? object(args[1]) : nullptr;
        if (runnable == nullptr) return Value::makeBool(false);
        host.callMethod(runnable->class_name, "run", "()V", {Value::makeObject(runnable)});
        return Value::makeBool(true);
    });
    registry.registerMethod(kHandler, "postDelayed", [](InterpreterHost& host, const std::vector<Value>& args,
                                                          const std::string&, const std::string&) {
        auto* runnable = args.size() > 1 ? object(args[1]) : nullptr;
        if (runnable == nullptr) return Value::makeBool(false);
        TVBOX_LOGD("android", "Handler.postDelayed accepted for deferred callback");
        return Value::makeBool(true);
    });

    registry.registerMethod(std::string(kFile) + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("path", args[1]);
            return Value();
        });
    registry.registerMethod(std::string(kFile) + "-><init>(Ljava/io/File;Ljava/lang/String;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* parent = object(args[1]);
            const auto child = javaStringOf(args[2]);
            const auto path = parent == nullptr ? child : fsutil::joinPath(javaStringOf(parent->getField("path")), child);
            object(args[0])->setField("path", Value::makeString(path));
            return Value();
        });
    for (const char* name : {"getPath", "getAbsolutePath", "toString"}) {
        registry.registerMethod(kFile, name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto path = object(args[0])->getField("path");
                return name == "getAbsolutePath" ? Value::makeString(fsutil::absolutePath(javaStringOf(path))) : path;
            });
    }
    registry.registerMethod(kFile, "exists",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(fsutil::exists(javaStringOf(object(args[0])->getField("path"))));
        });
    registry.registerMethod(kFile, "isDirectory",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(!args.empty() && object(args[0]) != nullptr &&
                                   fsutil::isDirectory(javaStringOf(object(args[0])->getField("path"))));
        });

    for (const char* name : {"getString", "getInt", "getBoolean", "getLong", "getFloat", "contains"}) {
        registry.registerMethod(kPreferences, name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto* values = static_cast<JavaMap*>(object(object(args[0])->getField("values")));
                const auto entry = values->entries.find(javaStringOf(args[1]));
                if (name == "contains") return Value::makeBool(entry != values->entries.end());
                return entry == values->entries.end() ? args[2] : entry->second;
            });
    }
    registry.registerMethod(kPreferences, "getAll",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* copy = host.newMap();
            copy->entries = static_cast<JavaMap*>(object(object(args[0])->getField("values")))->entries;
            return Value::makeObject(copy);
        });
    registry.registerMethod(kPreferences, "edit",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* editor = host.newObject(kEditor);
            editor->setField("values", object(args[0])->getField("values"));
            editor->setField("updates", Value::makeObject(host.newMap()));
            return Value::makeObject(editor);
        });
    for (const char* name : {"putString", "putInt", "putBoolean", "putLong", "putFloat", "remove"}) {
        registry.registerMethod(kEditor, name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* updates = static_cast<JavaMap*>(object(object(args[0])->getField("updates")));
                updates->put(javaStringOf(args[1]), name == "remove" ? Value::makeObject(nullptr) : args[2]);
                return args[0];
            });
    }
    registry.registerMethod(kEditor, "clear",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("clear", Value::makeBool(true));
            return args[0];
        });
    for (const char* name : {"commit", "apply"}) {
        registry.registerMethod(kEditor, name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* editor = object(args[0]);
                auto* values = static_cast<JavaMap*>(object(editor->getField("values")));
                auto* updates = static_cast<JavaMap*>(object(editor->getField("updates")));
                if (editor->getField("clear").asBool()) values->entries.clear();
                for (const auto& [key, value] : updates->entries) {
                    if (value.isNull()) values->entries.erase(key);
                    else values->put(key, value);
                }
                updates->entries.clear();
                editor->setField("clear", Value::makeBool(false));
                return name == "commit" ? Value::makeBool(true) : Value();
            });
    }
}

} // namespace tvbox
