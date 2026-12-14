#include "runtime/builtin_methods.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <atomic>

#ifdef _WIN32
#include <windows.h>
#ifdef VOID
#undef VOID
#endif
#else
#include <unistd.h>
#include <time.h>
#endif

#include "runtime/java_json.h"
#include "runtime/java_string.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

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
constexpr char kText[] = "Landroid/widget/TextView;";
constexpr char kLinear[] = "Landroid/widget/LinearLayout;";
constexpr char kProgress[] = "Landroid/widget/ProgressBar;";
constexpr char kColors[] = "Landroid/content/res/ColorStateList;";
constexpr char kGradient[] = "Landroid/graphics/drawable/GradientDrawable;";
constexpr char kFrame[] = "Landroid/widget/FrameLayout;";
constexpr char kImageView[] = "Landroid/widget/ImageView;";
constexpr char kBitmap[] = "Landroid/graphics/Bitmap;";
constexpr int kMaxDialogBitmapSide = 1024;
constexpr char kResources[] = "Landroid/content/res/Resources;";
constexpr char kMetrics[] = "Landroid/util/DisplayMetrics;";
// AwInit（加固壳初始化）会走 Context.getContentResolver() ->
// Settings.Secure.getString(resolver, key) 取设备标识；桌面没有这些服务，
// 提供"存在但为空"的实现，避免链路上出现 invoke on null receiver。
constexpr char kContentResolver[] = "Landroid/content/ContentResolver;";
constexpr char kSettingsSecure[] = "Landroid/provider/Settings$Secure;";
constexpr char kTelephonyManager[] = "Landroid/telephony/TelephonyManager;";
constexpr char kCursor[] = "Landroid/database/Cursor;";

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

void dismissAndroidDialog(InterpreterHost& host, const Value& receiver) {
    auto& dialog = *object(receiver);
    if (!dialog.getField("showing").asBool()) return;
    dialog.setField("showing", Value::makeBool(false));
    dialog.setField("presented", Value::makeBool(false));
    const auto listener = dialog.getField("dismissListener");
    if (!host.callFailed() && object(listener)) {
        host.callInterfaceMethod("Landroid/content/DialogInterface$OnDismissListener;", "onDismiss",
            "(Landroid/content/DialogInterface;)V", {listener, receiver});
    }
}

void presentAndroidDialog(InterpreterHost& host, const Value& receiver) {
    auto& dialog = *object(receiver);
    if (!dialog.getField("showing").asBool() || dialog.getField("presented").asBool()) return;
    JsonValue spec = JsonValue::makeObject();
    spec.set("title", JsonValue::makeString(javaStringOf(dialog.getField("setTitle"))));

    if (auto* choices = dynamic_cast<JavaArray*>(object(dialog.getField("choiceItems")))) {
        if (choices->length() == 0 || choices->length() > 100) {
            host.recordUnpresentedChoiceDialog();
            dismissAndroidDialog(host, receiver);
            return;
        }
        const auto count = choices->length();
        spec.set("androidChoice", JsonValue::makeBool(true));
        JsonValue items = JsonValue::makeArray();
        for (const auto& value : choices->elements) items.push(JsonValue::makeString(javaStringOf(value).substr(0, 512)));
        spec.set("items", items);
        spec.set("selected", JsonValue::makeInt(dialog.getField("choiceSelected").asInt()));
        dialog.setField("presented", Value::makeBool(true));
        const auto definition = Value::makeObject(host.heap().create<JavaJsonObject>(std::move(spec)));
        const auto reply = host.spiderDialog(definition, {});
        const auto* result = dynamic_cast<JavaJsonObject*>(object(reply));
        if (result && result->value.get("button").asString() == "select") {
            const auto& index = result->value.get("values").get("index");
            const auto choice = index.isIntegral() ? index.asInt() : -1;
            const auto callback = dialog.getField("choiceListener");
            if (choice >= 0 && static_cast<size_t>(choice) < count && object(callback)) {
                // Android single-choice clicks do not dismiss the dialog.
                host.callInterfaceMethod("Landroid/content/DialogInterface$OnClickListener;", "onClick",
                    "(Landroid/content/DialogInterface;I)V", {callback, receiver, Value::makeInt(static_cast<int>(choice))});
                return;
            }
        }
        dismissAndroidDialog(host, receiver);
        return;
    }

    if (const auto* image = object(dialog.getField("image"))) {
        dialog.setField("presented", Value::makeBool(true));
        const auto* bitmap = object(image->getField("bitmap"));
        if (!bitmap || !bitmap->hasField("rgb")) {
            TVBOX_LOGD("android", "AlertDialog image has no bitmap pixels");
            return;
        }
        spec.set("androidImage", JsonValue::makeBool(true));
        spec.set("width", JsonValue::makeInt(bitmap->getField("width").asInt()));
        spec.set("height", JsonValue::makeInt(bitmap->getField("height").asInt()));
        spec.set("rgb", JsonValue::makeString(bitmap->getField("rgb").asString()));
        const auto definition = Value::makeObject(host.heap().create<JavaJsonObject>(std::move(spec)));
        // The Spider may poll for scan completion on this same thread after show().
        host.spiderDialog(definition, {});
        return;
    }

    auto* input = object(dialog.getField("input"));
    if (!input || !dialog.hasField("dismissListener")) return;
    dialog.setField("presented", Value::makeBool(true));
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
    dismissAndroidDialog(host, receiver);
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

// Android state specs are ordered, with positive requirements, negative exclusions and a zero terminator.
static bool matchesState(const JavaArray* spec, const JavaArray* active) {
    if (!spec) return true;
    for (const auto& entry : spec->elements) {
        const int64_t required = entry.asInt();
        if (!required) break;
        bool present = false;
        if (active) {
            for (const auto& value : active->elements) {
                if (!value.asInt()) break;
                if (value.asInt() == std::abs(required)) { present = true; break; }
            }
        }
        if (present != (required > 0)) return false;
    }
    return true;
}

static int drawableIndex(JavaObject& self, const Value& state) {
    const auto* active = dynamic_cast<JavaArray*>(object(state));
    auto* specs = dynamic_cast<JavaList*>(object(self.getField("specs")));
    if (specs) {
        for (size_t i = 0; i < specs->size(); ++i) {
            if (matchesState(dynamic_cast<JavaArray*>(object(specs->get(i))), active)) return static_cast<int>(i);
        }
    }
    return -1;
}

static void registerStateDrawables(BuiltinRegistry& registry) {
    const std::string selector = "Landroid/graphics/drawable/StateListDrawable;";
    registry.registerMethod(selector + "-><init>()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            self->setField("specs", Value::makeObject(host.newList()));
            self->setField("drawables", Value::makeObject(host.newList()));
            self->setField("selected", Value::makeInt(-1));
            return Value();
        });
    registry.registerMethod(selector + "->addState([ILandroid/graphics/drawable/Drawable;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            auto* specs = dynamic_cast<JavaList*>(object(self->getField("specs")));
            auto* drawables = dynamic_cast<JavaList*>(object(self->getField("drawables")));
            if (specs && drawables && object(args[2])) {
                specs->add(args[1]);
                drawables->add(args[2]);
                self->setField("selected", Value::makeInt(drawableIndex(*self, self->getField("state"))));
            }
            return Value();
        });
    registry.registerMethod(selector + "->getStateDrawableIndex([I)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeInt(drawableIndex(*object(args[0]), args[1]));
        });
    for (const std::string owner : {selector, std::string("Landroid/graphics/drawable/Drawable;")}) {
        registry.registerMethod(owner + "->setState([I)Z",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                self->setField("state", args[1]);
                if (!self->hasField("specs")) return Value::makeBool(false);
                const int previous = self->getField("selected").asInt();
                const int index = drawableIndex(*self, args[1]);
                self->setField("selected", Value::makeInt(index));
                return Value::makeBool(index != previous);
            });
        registry.registerMethod(owner + "->getCurrent()Landroid/graphics/drawable/Drawable;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                auto* list = dynamic_cast<JavaList*>(object(self->getField("drawables")));
                if (!list) return args[0];
                const auto index = static_cast<size_t>(self->getField("selected").asInt());
                return index < list->size() ? list->get(index) : Value::makeObject(nullptr);
            });
    }
    registry.registerMethod(std::string(kColors) + "->getColorForState([II)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto* specs = dynamic_cast<JavaArray*>(object(self->getField("states")));
            const auto* colors = dynamic_cast<JavaArray*>(object(self->getField("colors")));
            const auto* active = dynamic_cast<JavaArray*>(object(args[1]));
            if (specs && colors) {
                for (size_t i = 0; i < specs->length(); ++i)
                    if (matchesState(dynamic_cast<JavaArray*>(object(specs->get(i))), active)) return colors->get(i);
            }
            return args[2];
        });
}

// Model the view state consumed by dialog callbacks without requiring an Android UI thread.
// No Android Looper on the native host: post runs at the current VM dispatch point.
static Value postRunnable(InterpreterHost& host, const std::vector<Value>& args,
                          const std::string&, const std::string&) {
    if (args.size() < 2 || !object(args[1])) return Value::makeBool(false);
    host.callInterfaceMethod("Ljava/lang/Runnable;", "run", "()V", {args[1]});
    return Value::makeBool(!host.callFailed());
}

static void registerDialogViews(BuiltinRegistry& registry) {
    registerStateDrawables(registry);
    const auto property = [&](const std::string& owner, const std::string& name, const std::string& type,
                              Value fallback, const std::string& getter = "") {
        registry.registerMethod(owner + "->set" + name + "(" + type + ")V",
            [name](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField(name, args[1]);
                return Value();
            });
        registry.registerMethod(owner + "->get" + (getter.empty() ? name : getter) + "()" + type,
            [name, fallback](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                return self->hasField(name) ? self->getField(name) : fallback;
            });
    };
    registry.registerMethod(std::string(kGradient) + "-><init>()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("CornerRadius", Value::makeFloat(0));
            return Value();
        });
    registry.registerMethod(std::string(kGradient) + "->setColor(I)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("color", args[1]);
            return Value();
        });
    property(kGradient, "CornerRadius", "F", Value::makeFloat(0));
    registry.registerMethod(std::string(kColors) + "-><init>([[I[I)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* states = dynamic_cast<JavaArray*>(object(args[1]));
            auto* colors = dynamic_cast<JavaArray*>(object(args[2]));
            if (!states || !colors || states->length() != colors->length()) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid state and color arrays");
                return Value();
            }
            auto* self = object(args[0]);
            self->setField("states", args[1]);
            self->setField("colors", args[2]);
            auto color = colors->length() ? colors->get(0) : Value::makeInt(-65536);
            for (size_t i = 0; i < states->length(); ++i) {
                const auto* spec = dynamic_cast<JavaArray*>(object(states->get(i)));
                if (spec && !spec->length()) color = colors->get(i);
            }
            self->setField("defaultColor", color);
            return Value();
        });
    registry.registerMethod(std::string(kColors) + "->getDefaultColor()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("defaultColor");
        });
    for (const std::string owner : {"Landroid/view/ViewGroup$LayoutParams;", "Landroid/view/ViewGroup$MarginLayoutParams;",
                                    "Landroid/widget/LinearLayout$LayoutParams;", "Landroid/widget/FrameLayout$LayoutParams;"}) {
        const auto initLayout = [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            self->setField("Landroid/view/ViewGroup$LayoutParams;->width:I", args[1]);
            self->setField("Landroid/view/ViewGroup$LayoutParams;->height:I", args[2]);
            if (args.size() == 4) self->setField("Landroid/widget/LinearLayout$LayoutParams;->weight:F", args[3]);
            return Value();
        };
        registry.registerMethod(owner + "-><init>(II)V", initLayout);
        if (owner == "Landroid/widget/LinearLayout$LayoutParams;") registry.registerMethod(owner + "-><init>(IIF)V", initLayout);
    }
    registry.registerMethod(std::string(kProgress) + "-><init>(Landroid/content/Context;Landroid/util/AttributeSet;I)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("context", args[1]);
            object(args[0])->setField("style", args[3]);
            return Value();
        });
    for (const std::string field : {"Max", "Progress"}) {
        registry.registerMethod(std::string(kProgress) + "->set" + field + "(I)V",
            [field](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                if (field == "Progress" && self->getField("indeterminate").asBool()) return Value();
                const int value = std::max(0, args[1].asInt());
                if (field == "Max") self->setField("Max", Value::makeInt(value));
                const int maxValue = self->hasField("Max") ? self->getField("Max").asInt() : 100;
                const int current = field == "Progress" ? value : self->getField("Progress").asInt();
                self->setField("Progress", Value::makeInt(std::min(current, maxValue)));
                return Value();
            });
        registry.registerMethod(std::string(kProgress) + "->get" + field + "()I",
            [field](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                if (field == "Progress" && self->getField("indeterminate").asBool()) return Value::makeInt(0);
                return self->hasField(field) ? self->getField(field) : Value::makeInt(field == "Max" ? 100 : 0);
            });
    }
    registry.registerMethod(std::string(kProgress) + "->setIndeterminate(Z)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("indeterminate", args[1]);
            return Value();
        });
    registry.registerMethod(std::string(kProgress) + "->isIndeterminate()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(object(args[0])->getField("indeterminate").asBool());
        });
    property(kProgress, "ProgressTintList", kColors, Value::makeObject(nullptr));
    property(kLinear, "Orientation", "I", Value::makeInt(0));
    property(kLinear, "Gravity", "I", Value::makeInt(0x800033));
    for (const std::string owner : {"Landroid/view/View;", "Landroid/view/ViewGroup;", kFrame, kImageView, kLinear, kProgress,
                                    kText, kEdit, "Landroid/widget/Button;"}) {
        registry.registerMethod(owner + "-><init>(Landroid/content/Context;)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("context", args[1]);
                return Value();
            });
        registry.registerMethod(owner + "->getContext()Landroid/content/Context;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return object(args[0])->getField("context");
            });
        property(owner, "Background", "Landroid/graphics/drawable/Drawable;", Value::makeObject(nullptr));
        property(owner, "LayoutParams", "Landroid/view/ViewGroup$LayoutParams;", Value::makeObject(nullptr));
        property(owner, "Visibility", "I", Value::makeInt(0));
        for (const std::string key : {"Focusable", "Clickable", "Selected", "Activated"}) {
            registry.registerMethod(owner + "->set" + key + "(Z)V",
                [key](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                    object(args[0])->setField(key, args[1]);
                    return Value();
                });
            registry.registerMethod(owner + "->is" + key + "()Z",
                [key](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                    return Value::makeBool(object(args[0])->getField(key).asBool());
                });
        }
        registry.registerMethod(owner + "->post(Ljava/lang/Runnable;)Z", postRunnable);
        registry.registerMethod(owner + "->setOnKeyListener(Landroid/view/View$OnKeyListener;)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("keyListener", args[1]);
                return Value();
            });
        registry.registerMethod(owner + "->setOnClickListener(Landroid/view/View$OnClickListener;)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("Clickable", Value::makeBool(true));
                object(args[0])->setField("clickListener", args[1]);
                return Value();
            });
        registry.registerMethod(owner + "->performClick()Z",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto callback = object(args[0])->getField("clickListener");
                if (!object(callback)) return Value::makeBool(false);
                host.callInterfaceMethod("Landroid/view/View$OnClickListener;", "onClick", "(Landroid/view/View;)V", {callback, args[0]});
                return Value::makeBool(true);
            });
        property(owner, "OnFocusChangeListener", "Landroid/view/View$OnFocusChangeListener;", Value::makeObject(nullptr));
        registry.registerMethod(owner + "->isFocused()Z",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeBool(object(args[0])->getField("focused").asBool());
            });
        for (const bool focus : {true, false}) {
            registry.registerMethod(owner + (focus ? "->requestFocus()Z" : "->clearFocus()V"),
                [focus](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                    auto* self = object(args[0]);
                    if (focus && (!self->getField("Focusable").asBool() || self->getField("Visibility").asInt() != 0))
                        return Value::makeBool(false);
                    if (self->getField("focused").asBool() != focus) {
                        self->setField("focused", Value::makeBool(focus));
                        const auto callback = self->getField("OnFocusChangeListener");
                        if (object(callback)) host.callInterfaceMethod("Landroid/view/View$OnFocusChangeListener;",
                            "onFocusChange", "(Landroid/view/View;Z)V", {callback, args[0], Value::makeBool(focus)});
                    }
                    return focus ? Value::makeBool(true) : Value();
                });
        }
        registry.registerMethod(owner + "->setPadding(IIII)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                size_t n = 1;
                for (const char* side : {"Left", "Top", "Right", "Bottom"})
                    object(args[0])->setField(std::string("padding") + side, args[n++]);
                return Value();
            });
        for (const std::string side : {"Left", "Top", "Right", "Bottom"}) {
            registry.registerMethod(owner + "->getPadding" + side + "()I",
                [side](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                    return Value::makeInt(object(args[0])->getField("padding" + side).asInt());
                });
        }
    }
    for (const std::string owner : {kText, kEdit, "Landroid/widget/Button;"}) {
        property(owner, "Gravity", "I", Value::makeInt(0x800033));
        property(owner, "MinWidth", "I", Value::makeInt(0));
        property(owner, "MinHeight", "I", Value::makeInt(0));
        property(owner, "Typeface", "Landroid/graphics/Typeface;", Value::makeObject(nullptr));
        property(owner, "Ellipsize", "Landroid/text/TextUtils$TruncateAt;", Value::makeObject(nullptr));
        registry.registerMethod(owner + "->setSingleLine(Z)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("singleLine", args[1]);
                return Value();
            });
        registry.registerMethod(owner + "->isSingleLine()Z",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeBool(object(args[0])->getField("singleLine").asBool());
            });
        registry.registerMethod(owner + "->setTextColor(Landroid/content/res/ColorStateList;)V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* colors = object(args[1]);
                if (!colors) host.throwException("Ljava/lang/NullPointerException;", "Missing text colors");
                else object(args[0])->setField("TextColor", colors->getField("defaultColor"));
                return Value();
            });
        property(owner, "TextColor", "I", Value::makeInt(-16777216), "CurrentTextColor");
        registry.registerMethod(owner + "->setText(Ljava/lang/CharSequence;)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto& text = args[1];
                const bool empty = text.isNull() || (text.type == ValueType::INT && !text.asInt());
                object(args[0])->setField("text", empty ? Value::makeString("") : text);
                return Value();
            });
        registry.registerMethod(owner + "->getText()Ljava/lang/CharSequence;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                return self->hasField("text") ? self->getField("text") : Value::makeString("");
            });
        for (const auto* signature : {"(F)V", "(IF)V"}) {
            registry.registerMethod(owner + "->setTextSize" + signature,
                [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                    auto* self = object(args[0]);
                    const auto unit = args.size() == 3 ? args[1] : Value::makeInt(2);
                    const auto metrics = host.callMethod(kResources, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;",
                                                        {Value::makeObject(host.newObject(kResources))});
                    self->setField("textSize", host.callMethod("Landroid/util/TypedValue;", "applyDimension",
                        "(IFLandroid/util/DisplayMetrics;)F", {unit, args.back(), metrics}));
                    return Value();
                });
        }
        registry.registerMethod(owner + "->getTextSize()F",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeFloat(object(args[0])->getField("textSize").asFloat());
            });
    }
}

static void registerIntentBuiltins(BuiltinRegistry& registry) {
    const std::string intent = "Landroid/content/Intent;";
    for (const auto* args : {"", "Ljava/lang/String;", "Ljava/lang/String;Landroid/net/Uri;"}) {
        registry.registerMethod(intent + "-><init>(" + args + ")V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                if (args.size() > 1) self->setField("Action", args[1]);
                if (args.size() > 2) self->setField("Data", args[2]);
                return Value();
            });
    }
    for (const auto& field : {std::pair<std::string, std::string>{"Action", "Ljava/lang/String;"},
                              {"Component", "Landroid/content/ComponentName;"}, {"Data", "Landroid/net/Uri;"}}) {
        registry.registerMethod(intent + "->set" + field.first + "(" + field.second + ")" + intent,
            [key = field.first](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField(key, args[1]);
                return args[0];
            });
        registry.registerMethod(intent + "->get" + field.first + "()" + field.second,
            [key = field.first](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* self = object(args[0]);
                return self->hasField(key) ? self->getField(key) : Value::makeObject(nullptr);
            });
    }
    registry.registerMethod(intent + "->setClassName(Ljava/lang/String;Ljava/lang/String;)" + intent,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args[1].isNull() || args[2].isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "Component name");
                return Value();
            }
            auto* component = host.newObject("Landroid/content/ComponentName;");
            if (!component) return Value();
            component->setField("packageName", args[1]);
            component->setField("className", args[2]);
            object(args[0])->setField("Component", Value::makeObject(component));
            return args[0];
        });
    registry.registerMethod("Landroid/content/ComponentName;->getPackageName()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("packageName");
        });
}

void registerAndroidContextBuiltins(BuiltinRegistry& registry) {
    registerIntentBuiltins(registry);
    registerDialogViews(registry);
    registry.registerMethod("Landroid/os/Process;->myPid()I",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
#ifdef _WIN32
            return Value::makeInt(static_cast<int>(GetCurrentProcessId()));
#else
            return Value::makeInt(static_cast<int>(getpid()));
#endif
        });
    registry.registerMethod("Landroid/os/SystemClock;->elapsedRealtime()J",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
#ifdef _WIN32
            return Value::makeLong(static_cast<int64_t>(GetTickCount64()));
#else
#ifdef CLOCK_BOOTTIME
            timespec now{};
            if (clock_gettime(CLOCK_BOOTTIME, &now) == 0) {
                return Value::makeLong(static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000);
            }
#endif
            const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
            return Value::makeLong(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
#endif
        });
    registry.registerMethod("Landroid/os/Environment;->getExternalStorageDirectory()Ljava/io/File;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            const auto* app = object(host.application());
            auto base = app ? javaStringOf(app->getField("cacheDir")) : std::string{};
            if (base.empty()) base = fsutil::defaultCacheDirectory();
            // Emulate shared Android storage without exposing a Windows volume as its root.
            const auto path = fsutil::absolutePath(fsutil::joinPath(base, "sdcard"));
            fsutil::createDirectories(path);
            return file(host, path);
        });
    registry.registerMethod(
        "Landroid/os/Environment;->getExternalStoragePublicDirectory(Ljava/lang/String;)Ljava/io/File;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* app = object(host.application());
            auto base = app ? javaStringOf(app->getField("cacheDir")) : std::string{};
            if (base.empty()) base = fsutil::defaultCacheDirectory();
            auto sub = args.size() > 1 ? javaStringOf(args[1]) : std::string{};
            if (sub.empty()) sub = "public";
            const auto path = fsutil::absolutePath(fsutil::joinPath(fsutil::joinPath(base, "sdcard"), sub));
            fsutil::createDirectories(path);
            return file(host, path);
        });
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
    for (const char* method : {"registerActivityLifecycleCallbacks", "unregisterActivityLifecycleCallbacks"}) {
        registry.registerMethod(std::string(kApplication) + "->" + method + "(Landroid/app/Application$ActivityLifecycleCallbacks;)V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* app = object(args[0]);
                if (!app || !object(args[1])) {
                    host.throwException("Ljava/lang/NullPointerException;", "Activity lifecycle callback");
                    return Value();
                }
                auto* listeners = dynamic_cast<JavaList*>(object(app->getField("@activityCallbacks")));
                if (name == "registerActivityLifecycleCallbacks") {
                    if (!listeners) {
                        listeners = host.newList();
                        if (!listeners) return Value();
                        app->setField("@activityCallbacks", Value::makeObject(listeners));
                    }
                    listeners->add(args[1]);
                } else if (listeners) {
                    for (size_t i = 0; i < listeners->size(); ++i) {
                        if (object(listeners->get(i)) != object(args[1])) continue;
                        listeners->remove(i);
                        break;
                    }
                }
                return Value();
            });
    }
    registry.registerMethod("Landroid/app/Activity;->requestPermissions([Ljava/lang/String;I)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* activity = object(args[0]);
            auto* permissions = dynamic_cast<JavaArray*>(object(args[1]));
            if (!activity || !permissions) {
                host.throwException("Ljava/lang/NullPointerException;", "Activity permissions");
                return Value();
            }
            constexpr auto signature = "(I[Ljava/lang/String;[I)V";
            if (!host.hasGuestCallback(activity, "Landroid/app/Activity;", "onRequestPermissionsResult", signature))
                return Value();
            auto* results = host.newTypedArray("[I", permissions->length());
            if (!results) return Value();
            for (size_t i = 0; i < permissions->length(); ++i) {
                const auto result = host.callMethod("Landroid/app/Activity;", "checkSelfPermission",
                    "(Ljava/lang/String;)I", {args[0], permissions->get(i)});
                if (host.callFailed()) return Value();
                results->set(i, result);
            }
            return host.callMethod(activity->class_name, "onRequestPermissionsResult", signature,
                                   {args[0], args[2], args[1], Value::makeArray(results)});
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
    // Activity 生命周期查询：桌面宿主没有真实 Activity，按"仍然存活"处理，
    // 否则站点会在 detail 里以为界面已退出而提前返回空结果。
    registry.registerMethod("Landroid/app/Activity;", "isFinishing",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* activity = args.empty() ? nullptr : object(args[0]);
            if (activity == nullptr) return Value::makeBool(false);
            const auto stored = activity->getField("finishing");
            return stored.type == ValueType::VOID ? Value::makeBool(false) : stored;
        });
    registry.registerMethod("Landroid/app/Activity;", "isDestroyed",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* activity = args.empty() ? nullptr : object(args[0]);
            if (activity == nullptr) return Value::makeBool(true);
            const auto stored = activity->getField("destroyed");
            return stored.type == ValueType::VOID ? Value::makeBool(false) : stored;
        });
    registry.registerMethod("Landroid/app/Activity;", "finish",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* activity = args.empty() ? nullptr : object(args[0]);
            if (activity != nullptr) activity->setField("finishing", Value::makeBool(true));
            return Value();
        });
    for (const char* method : {"runOnUiThread", "setResult"}) {
        registry.registerMethod(std::string("Landroid/app/Activity;->") + method,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& method) {
                // runOnUiThread(Runnable)：桌面单线程模型下同步执行；setResult(...)/setIntent 记为 no-op。
                if (method == "runOnUiThread" && args.size() > 1 && object(args[1]) != nullptr) {
                    host.callInterfaceMethod("Ljava/lang/Runnable;", "run", "()V", {args[1]});
                }
                return Value();
            });
    }
    registry.registerMethod("Landroid/app/Activity;", "getApplicationContext",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto app = host.application();
            return object(app) == nullptr ? (args.empty() ? Value() : args[0]) : app;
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
    for (const char* method : {"setTitle",
                               "setMessage", "setView", "setCancelable", "setOnCancelListener", "setOnDismissListener"}) {
        registry.registerMethod(kBuilder, method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                if (args.size() > 1) object(args[0])->setField(name, args[1]);
                return args.empty() ? Value() : args[0];
            });
    }
    registry.registerMethod(std::string(kBuilder) + "->setSingleChoiceItems([Ljava/lang/CharSequence;ILandroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* builder = object(args[0]);
            builder->setField("choiceItems", args[1]);
            builder->setField("choiceSelected", args[2]);
            builder->setField("choiceListener", args[3]);
            return args[0];
        });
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
                if (dialog->hasField("setOnDismissListener"))
                    dialog->setField("dismissListener", dialog->getField("setOnDismissListener"));
                const auto* view = object(dialog->getField("setView"));
                if (view && view->class_name == kEdit) dialog->setField("input", dialog->getField("setView"));
                else if (view && view->class_name == kImageView) dialog->setField("image", dialog->getField("setView"));
                else if (view) {
                    dialog->setField("input", view->getField("input"));
                    dialog->setField("image", view->getField("image"));
                }
                dialog->setField("showing", Value::makeBool(name == "show"));
                const auto receiver = Value::makeObject(dialog);
                if (name == "show") presentAndroidDialog(host, receiver);
                return receiver;
            });
    }
    for (const char* owner : {kDialog, kAlert}) {
        registry.registerMethod(owner, "getWindow",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                return memberObject(host, *object(args[0]), "window", "Landroid/view/Window;");
            });
        registry.registerMethod(owner, "setOnDismissListener",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("dismissListener", args[1]);
                presentAndroidDialog(host, args[0]);
                return Value();
            });
        registry.registerMethod(owner, "show",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField("showing", Value::makeBool(true));
                presentAndroidDialog(host, args[0]);
                return Value();
            });
        for (const auto* setter : {"setOnKeyListener(Landroid/content/DialogInterface$OnKeyListener;)V",
                                   "setOnCancelListener(Landroid/content/DialogInterface$OnCancelListener;)V",
                                   "setCancelable(Z)V", "setCanceledOnTouchOutside(Z)V"}) {
            registry.registerMethod(std::string(owner) + "->" + setter,
                [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                    auto* dialog = object(args[0]);
                    dialog->setField(name, args[1]);
                    if (name == "setCanceledOnTouchOutside" && args[1].asBool()) dialog->setField("setCancelable", args[1]);
                    return Value();
                });
        }
        registry.registerMethod(owner, "isShowing",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeBool(object(args[0])->getField("showing").asBool());
            });
    }
    for (const char* owner : {kDialog, kAlert, "Landroid/content/DialogInterface;"}) {
        registry.registerMethod(owner, "cancel",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* dialog = object(args[0]);
                if (!dialog->getField("showing").asBool() || dialog->getField("canceling").asBool()) return Value();
                const auto listener = dialog->getField("setOnCancelListener");
                if (object(listener)) {
                    dialog->setField("canceling", Value::makeBool(true));
                    host.callInterfaceMethod("Landroid/content/DialogInterface$OnCancelListener;", "onCancel",
                        "(Landroid/content/DialogInterface;)V", {listener, args[0]});
                    dialog->setField("canceling", Value::makeBool(false));
                }
                dismissAndroidDialog(host, args[0]);
                return Value();
            });
        registry.registerMethod(owner, "dismiss",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                dismissAndroidDialog(host, args[0]);
                return Value();
            });
    }
    registry.registerMethod("Landroid/graphics/drawable/ColorDrawable;", "<init>",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    for (const auto* setter : {"setBackgroundDrawable(Landroid/graphics/drawable/Drawable;)V", "setSoftInputMode(I)V",
                               "setLayout(II)V"}) {
        registry.registerMethod(std::string("Landroid/view/Window;->") + setter,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* window = object(args[0]);
                if (name == "setLayout") {
                    window->setField("width", args[1]);
                    window->setField("height", args[2]);
                } else window->setField(name, args[1]);
                return Value();
            });
    }
    registry.registerMethod("Landroid/view/ViewGroup$MarginLayoutParams;", "setMargins",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod("Landroid/util/TypedValue;->applyDimension(IFLandroid/util/DisplayMetrics;)F",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* metrics = object(args[2]);
            const auto unit = args[0].asInt();
            const auto value = args[1].asFloat();
            const auto density = metrics ? metrics->getField("Landroid/util/DisplayMetrics;->density:F").asFloat() : 1.f;
            const auto scale = density > 0 ? density : 1.f;
            const auto dpi = 160.f * scale;
            switch (unit) {
                case 0: return Value::makeFloat(value);
                case 1: case 2: return Value::makeFloat(value * scale);
                case 3: return Value::makeFloat(value * dpi / 72.f);
                case 4: return Value::makeFloat(value * dpi);
                case 5: return Value::makeFloat(value * dpi / 25.4f);
                default: return Value::makeFloat(0.f);
            }
        });
    for (const char* view : {kFrame, kEdit, kImageView, "Landroid/widget/FrameLayout$LayoutParams;"}) {
        registry.registerMethod(view, "<init>",
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    }
    for (const char* view : {kFrame, kLinear, "Landroid/view/ViewGroup;"}) {
        registry.registerMethod(view, "addView",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* parent = object(args[0]);
                auto* child = object(args[1]);
                for (auto* ancestor = parent; ancestor; ancestor = object(ancestor->getField("@parent"))) {
                    if (child == ancestor) {
                        host.throwException("Ljava/lang/IllegalArgumentException;", "View cannot contain its ancestor");
                        return Value();
                    }
                }
                if (!child || child->hasField("@parent")) {
                    host.throwException("Ljava/lang/IllegalStateException;", "Invalid child or child already attached");
                    return Value();
                }
                auto* children = dynamic_cast<JavaList*>(object(parent->getField("@children")));
                if (!children) {
                    children = host.newList();
                    parent->setField("@children", Value::makeObject(children));
                }
                int index = args.size() > 2 && args.size() <= 4 && args[2].type == ValueType::INT &&
                            (args.size() == 3 || object(args[3])) ? args[2].asInt() : -1;
                if (index < 0) index = static_cast<int>(children->size());
                if (static_cast<size_t>(index) > children->size()) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Invalid view index");
                    return Value();
                }
                children->add(index, args[1]);
                child->setField("@parent", args[0]);
                if (args.size() > 2 && object(args.back())) child->setField("LayoutParams", args.back());
                if (child->class_name == kEdit) parent->setField("input", args[1]);
                if (child->class_name == kImageView) parent->setField("image", args[1]);
                for (const char* key : {"input", "image"})
                    if (child->hasField(key)) parent->setField(key, child->getField(key));
                return Value();
            });
        registry.registerMethod(std::string(view) + "->getChildCount()I",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* children = dynamic_cast<JavaList*>(object(object(args[0])->getField("@children")));
                return Value::makeInt(children ? static_cast<int>(children->size()) : 0);
            });
        registry.registerMethod(std::string(view) + "->getChildAt(I)Landroid/view/View;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* children = dynamic_cast<JavaList*>(object(object(args[0])->getField("@children")));
                const auto index = static_cast<size_t>(args[1].asInt());
                return children && index < children->size() ? children->get(index) : Value::makeObject(nullptr);
            });
    }
    registry.registerMethod(kEdit, "getText",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeString(javaStringOf(object(args[0])->getField("text")));
        });
    registry.registerMethod(kImageView, "setScaleType",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod(kImageView, "setImageBitmap",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("bitmap", args[1]);
            return Value();
        });
    registry.registerMethod(std::string(kBitmap) + "->createBitmap(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto width = args[0].asInt(), height = args[1].asInt();
            if (width <= 0 || height <= 0 || width > kMaxDialogBitmapSide || height > kMaxDialogBitmapSide) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Unsupported dialog bitmap dimensions");
                return Value();
            }
            auto* bitmap = host.newObject(kBitmap);
            bitmap->setField("width", args[0]);
            bitmap->setField("height", args[1]);
            return Value::makeObject(bitmap);
        });
    registry.registerMethod(std::string(kBitmap) + "->setPixels([IIIIIII)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* bitmap = object(args[0]);
            const auto* colors = dynamic_cast<const JavaArray*>(object(args[1]));
            const int64_t offset = args[2].asInt(), stride = args[3].asInt();
            const int64_t x = args[4].asInt(), y = args[5].asInt(), w = args[6].asInt(), h = args[7].asInt();
            const int64_t width = bitmap->getField("width").asInt(), height = bitmap->getField("height").asInt();
            if (!colors || colors->element_type != ValueType::INT || width <= 0 || height <= 0 ||
                width > kMaxDialogBitmapSide || height > kMaxDialogBitmapSide ||
                x < 0 || y < 0 || w < 0 || h < 0 || x + w > width || y + h > height ||
                (stride < 0 ? -stride : stride) < w) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid dialog bitmap pixel region");
                return Value();
            }
            if (w == 0 || h == 0) return Value();
            const auto last = offset + (h - 1) * stride;
            if (offset < 0 || last < 0 || offset + w > static_cast<int64_t>(colors->length()) ||
                last + w > static_cast<int64_t>(colors->length())) {
                host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "Invalid dialog bitmap pixel array");
                return Value();
            }
            std::string rgb;
            str::base64Decode(bitmap->getField("rgb").asString(), rgb);
            rgb.resize(static_cast<size_t>(width * height * 3), '\0');
            for (int64_t row = 0; row < h; ++row) {
                for (int64_t col = 0; col < w; ++col) {
                    const auto pixel = static_cast<uint32_t>(colors->elements[static_cast<size_t>(offset + row * stride + col)].asInt());
                    const auto pos = static_cast<size_t>(((y + row) * width + x + col) * 3);
                    rgb[pos] = static_cast<char>((pixel >> 16) & 255);
                    rgb[pos + 1] = static_cast<char>((pixel >> 8) & 255);
                    rgb[pos + 2] = static_cast<char>(pixel & 255);
                }
            }
            bitmap->setField("rgb", Value::makeString(str::base64Encode(rgb)));
            return Value();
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
    registry.registerMethod(kLooper, "myLooper",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject(kLooper));
        });
    registry.registerMethod("Ljava/util/concurrent/Executors;->defaultThreadFactory()Ljava/util/concurrent/ThreadFactory;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            static std::atomic<uint32_t> next_pool{1};
            auto* factory = host.newObject("Ljava/util/concurrent/Executors$DefaultThreadFactory;");
            if (factory) factory->setField("prefix", Value::makeString("pool-" + std::to_string(next_pool++) + "-thread-"));
            return Value::makeObject(factory);
        });
    registry.registerMethod("Ljava/util/concurrent/Executors$DefaultThreadFactory;->newThread(Ljava/lang/Runnable;)Ljava/lang/Thread;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* factory = object(args[0]);
            auto* thread = host.newObject("Ljava/lang/Thread;");
            if (thread) {
                const auto id = factory->getField("count").asLong() + 1;
                factory->setField("count", Value::makeLong(id));
                thread->setField("java.lang.Thread.target", args[1]);
                thread->setField("java.lang.Thread.name", Value::makeString(javaStringOf(factory->getField("prefix")) + std::to_string(id)));
                thread->setField("java.lang.Thread.daemon", Value::makeBool(false));
            }
            return Value::makeObject(thread);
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
    const std::string atomic_reference = "Ljava/util/concurrent/atomic/AtomicReference;";
    // Builtins execute under the interpreter lock, including the compare and the store.
    registry.registerMethod(atomic_reference + "->compareAndSet(Ljava/lang/Object;Ljava/lang/Object;)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto current = self->getField("value");
            const auto& expected = args[1];
            const bool match = current.type == ValueType::STRING || expected.type == ValueType::STRING
                ? current.hasSameStringIdentity(expected) : current.asObject() == expected.asObject();
            if (match) self->setField("value", args[2]);
            return Value::makeBool(match);
        });
    registry.registerMethod(atomic_reference, "<init>",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", args.size() > 1 ? args[1] : Value::makeObject(nullptr));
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

    for (const char* type : {kContext, kApplication, "Landroid/content/ContextWrapper;",
                             "Landroid/app/Activity;", "Landroid/app/Service;"}) {
        registry.registerMethod(std::string(type) + "->startActivity(Landroid/content/Intent;)V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (args[1].isNull()) host.throwException("Ljava/lang/NullPointerException;", "Intent");
                else host.throwException("Landroid/content/ActivityNotFoundException;", "No desktop activity handler");
                return Value();
            });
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
        // 权限检查：Windows 宿主运行在用户自己的文件系统上，不存在 Android 的
        // 存储授权模型。实测加固壳（Init.checkPermission / merge.xc.T.c.a）只在
        // checkSelfPermission(WRITE_EXTERNAL_STORAGE) 上做分支，返回"未授权"会让它
        // 每次加载都重新走一遍下载流程。这里统一返回 PERMISSION_GRANTED(0)，
        // 与"桌面端可自由读写"的真实语义一致。
        for (const char* method : {"checkSelfPermission", "checkPermission"}) {
            registry.registerMethod(type, method,
                [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                    return Value::makeInt(0);  // PackageManager.PERMISSION_GRANTED
                });
        }
        registry.registerMethod(type, "checkCallingOrSelfPermission",
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value::makeInt(0);
            });
        registry.registerMethod(type, "createPackageContext",
            [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
                auto* result = host.newObject(kContext);
                if (result == nullptr) return Value::makeObject(nullptr);
                return Value::makeObject(result);
            });
        // getPackageResourcePath / getPackageCodePath：真实宿主返回 APK 路径。
        // 加固壳用它定位自己的安装目录再拼缓存路径；返回空串会让路径退化到根目录。
        for (const char* method : {"getPackageResourcePath", "getPackageCodePath", "getFilesDir"}) {
            if (std::string(method) == "getFilesDir") continue;  // 已有实现
            registry.registerMethod(type, method,
                [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                    return Value::makeString(std::string(kDefaultPackageName) + ".apk");
                });
        }
        // 桌面没有系统服务：返回一个存在的 resolver/manager，让读取链不 NPE。
        // 未配置的会话属性一律返回空串，等价于"读不到值"，与真实设备未授权时一致。
        registry.registerMethod(type, "getContentResolver",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* application = object(host.application());
                auto* context = application == nullptr ? object(args.empty() ? Value() : args[0]) : application;
                if (context == nullptr) return Value::makeObject(nullptr);
                return memberObject(host, *context, "contentResolver", kContentResolver);
            });
        registry.registerMethod(type, "getSystemService",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* application = object(host.application());
                auto* context = application == nullptr ? object(args.empty() ? Value() : args[0]) : application;
                if (context == nullptr) return Value::makeObject(nullptr);
                const auto name = javaStringOf(args.size() > 1 ? args[1] : Value::makeString(""));
                // TelephonyManager 用于取 deviceId；其余系统服务同样返回占位对象。
                auto* service = host.newObject(name == "phone" ? kTelephonyManager : kContentResolver);
                if (service == nullptr) return Value::makeObject(nullptr);
                return Value::makeObject(service);
            });
    }

    for (const char* owner : {kContentResolver, kSettingsSecure, kTelephonyManager}) {
        registry.registerMethod(owner, "query",
            [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
                auto* cursor = host.newObject(kCursor);
                if (cursor == nullptr) return Value::makeObject(nullptr);
                return Value::makeObject(cursor);
            });
    }
    // 空游标：所有读取返回默认值，moveToFirst/moveToNext 为 false。
    registry.registerMethod(kCursor, "moveToFirst",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(false);
        });
    registry.registerMethod(kCursor, "moveToNext",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(false);
        });
    registry.registerMethod(kCursor, "getCount",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeInt(0);
        });
    registry.registerMethod(kCursor, "close",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod(kCursor, "isNull",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(true);
        });
    registry.registerMethod(kCursor, "getColumnIndex",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeInt(-1);
        });
    for (const char* getter : {"getString", "getLong", "getInt", "getDouble", "getShort", "getFloat"}) {
        registry.registerMethod(kCursor, getter,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string& method) {
                if (method == "getString") return Value::makeString("");
                if (method == "getLong") return Value::makeLong(0);
                if (method == "getDouble") return Value::makeDouble(0.0);
                if (method == "getFloat") return Value::makeFloat(0.0f);
                return Value::makeInt(0);
            });
    }
    // Settings.Secure.getString(resolver, key)：桌面无该设置，返回空串。
    registry.registerMethod(kSettingsSecure, "getString",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString("");
        });
    registry.registerMethod(kTelephonyManager, "getDeviceId",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString("");
        });
    registry.registerMethod(kTelephonyManager, "getImei",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString("");
        });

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
    registry.registerMethod(kHandler, "post", postRunnable);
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
    for (const bool file_parent : {false, true}) {
        const char* signature = file_parent ? "(Ljava/io/File;Ljava/lang/String;)V"
                                          : "(Ljava/lang/String;Ljava/lang/String;)V";
        registry.registerMethod(std::string(kFile) + "-><init>" + signature,
            [file_parent](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (args[2].isNull()) {
                    host.throwException("Ljava/lang/NullPointerException;", "File child path");
                    return Value();
                }
                const auto child = javaStringOf(args[2]);
                auto path = child;
                if (!args[1].isNull()) {
                    const auto parent = javaStringOf(file_parent ? object(args[1])->getField("path") : args[1]);
                    path = child.empty() ? parent : fsutil::joinPath(parent, child);
                }
                object(args[0])->setField("path", Value::makeString(path));
                return Value();
            });
    }
    for (const char* name : {"getPath", "getAbsolutePath", "toString"}) {
        registry.registerMethod(kFile, name,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto path = object(args[0])->getField("path");
                return name == "getAbsolutePath" ? Value::makeString(fsutil::absolutePath(javaStringOf(path))) : path;
            });
    }
    for (const bool as_file : {false, true}) {
        const char* signature = as_file ? "->getParentFile()Ljava/io/File;" : "->getParent()Ljava/lang/String;";
        registry.registerMethod(std::string(kFile) + signature,
            [as_file](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto path = javaStringOf(object(args[0])->getField("path"));
                auto parent = fsutil::parentPath(path);
                if (!path.empty() && (path.back() == '/' || path.back() == '\\') && parent != path) {
                    path = std::move(parent);
                    parent = fsutil::parentPath(path);
                }
                if (parent.empty() || parent == path) return Value::makeObject(nullptr);
                return as_file ? file(host, parent) : Value::makeString(parent);
            });
    }
    for (const auto& [method, access] : {
            std::pair{"canRead", fsutil::FileAccess::Read},
            std::pair{"canWrite", fsutil::FileAccess::Write},
            std::pair{"canExecute", fsutil::FileAccess::Execute}}) {
        registry.registerMethod(std::string(kFile) + "->" + method + "()Z",
            [mode = access](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto path = javaStringOf(object(args[0])->getField("path"));
                return Value::makeBool(fsutil::checkFileAccess(path, mode));
            });
    }
    // File 的状态查询：JAR 里几乎每个下载/缓存判断都要用，缺一个就让整段逻辑走异常分支。
    registry.registerMethod(std::string(kFile) + "->exists()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::exists(path));
        });
    registry.registerMethod(std::string(kFile) + "->isDirectory()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::isDirectory(path));
        });
    registry.registerMethod(std::string(kFile) + "->isFile()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::exists(path) && !fsutil::isDirectory(path));
        });
    registry.registerMethod(std::string(kFile) + "->length()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeLong(path.empty() ? 0 : static_cast<int64_t>(fsutil::fileSize(path)));
        });
    registry.registerMethod(std::string(kFile) + "->delete()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::removeFile(path));
        });
    registry.registerMethod(std::string(kFile) + "->mkdirs()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::createDirectories(path));
        });
    for (const char* signature : {"->setWritable(Z)Z", "->setWritable(ZZ)Z"}) {
        registry.registerMethod(std::string(kFile) + signature,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto path = javaStringOf(object(args[0])->getField("path"));
                return Value::makeBool(fsutil::setFileWritable(path, args[1].asBool(), args.size() < 3 || args[2].asBool()));
            });
    }
    // setExecutable：加固壳用它给下载好的 Go 代理二进制/.so 打"就绪"标记。
    for (const char* signature : {"->setExecutable(Z)Z", "->setExecutable(ZZ)Z"}) {
        registry.registerMethod(std::string(kFile) + signature,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto path = javaStringOf(object(args[0])->getField("path"));
                return Value::makeBool(fsutil::setFileExecutable(path, args[1].asBool(),
                                                                 args.size() < 3 || args[2].asBool()));
            });
    }
    registry.registerMethod(std::string(kFile) + "->setReadable(Z)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::exists(path) && args[1].asBool());
        });
    registry.registerMethod(std::string(kFile) + "->setReadOnly()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(fsutil::setFileWritable(path, false, true));
        });
    // lastModified / setLastModified：壳用它判断缓存的二进制是否过期。
    registry.registerMethod(std::string(kFile) + "->lastModified()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            int64_t millis = 0;
            return Value::makeLong(fsutil::fileModifiedTime(path, millis) ? millis : 0);
        });
    registry.registerMethod(std::string(kFile) + "->getPath()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeString(javaStringOf(object(args[0])->getField("path")));
        });
    registry.registerMethod(std::string(kFile) + "->getCanonicalPath()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeString(fsutil::absolutePath(javaStringOf(object(args[0])->getField("path"))));
        });
    registry.registerMethod(std::string(kFile) + "->mkdir()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = javaStringOf(object(args[0])->getField("path"));
            return Value::makeBool(!path.empty() && fsutil::createDirectories(path));
        });
    registry.registerMethod(kFile, "exists",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(fsutil::exists(javaStringOf(object(args[0])->getField("path"))));
        });
    registry.registerMethod(kFile, "isDirectory",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(!args.empty() && object(args[0]) != nullptr &&
                                   fsutil::isDirectory(javaStringOf(object(args[0])->getField("path"))));
        });

    for (const char* signature : {"->listFiles()[Ljava/io/File;", "->listFiles(Ljava/io/FilenameFilter;)[Ljava/io/File;"}) {
        registry.registerMethod(std::string(kFile) + signature,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto parent = javaStringOf(object(args[0])->getField("path"));
                std::vector<std::string> names;
                if (!fsutil::directoryNames(parent, names)) return Value::makeObject(nullptr);
                if (args.size() == 2 && object(args[1]) != nullptr) {
                    size_t kept = 0;
                    for (size_t i = 0; i < names.size(); ++i) {
                        const auto accept = host.callInterfaceMethod("Ljava/io/FilenameFilter;", "accept",
                            "(Ljava/io/File;Ljava/lang/String;)Z", {args[1], args[0], Value::makeString(names[i])});
                        if (host.callFailed()) return Value();
                        if (accept.asBool()) names[kept++].swap(names[i]);
                    }
                    names.resize(kept);
                }
                auto* result = host.newArray(ValueType::OBJECT, names.size());
                if (!result) {
                    host.throwException("Ljava/lang/OutOfMemoryError;", "File.listFiles");
                    return Value();
                }
                result->class_name = "[Ljava/io/File;";
                for (size_t i = 0; i < names.size(); ++i) {
                    result->set(i, file(host, fsutil::joinPath(parent, names[i])));
                }
                return Value::makeObject(result);
            });
    }
    registry.registerMethod(std::string(kFile) + "->getName()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto path = javaStringOf(object(args[0])->getField("path"));
            while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.pop_back();
            return Value::makeString(fsutil::fileName(path));
        });
    registry.registerMethod(std::string(kFile) + "->delete()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(fsutil::removeFile(javaStringOf(object(args[0])->getField("path"))));
        });
    registry.registerMethod(std::string(kFile) + "->renameTo(Ljava/io/File;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* destination = object(args[1]);
            if (!destination) {
                host.throwException("Ljava/lang/NullPointerException;", "File.renameTo destination");
                return Value();
            }
            return Value::makeBool(fsutil::renameFile(javaStringOf(object(args[0])->getField("path")),
                                                    javaStringOf(destination->getField("path"))));
        });

    registry.registerMethod(std::string(kFile) + "->mkdirs()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(fsutil::createNewDirectories(javaStringOf(object(args[0])->getField("path"))));
        });
    registry.registerMethod(std::string(kFile) + "->length()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeLong(static_cast<int64_t>(fsutil::fileSize(javaStringOf(object(args[0])->getField("path")))));
        });
    registry.registerMethod(std::string(kFile) + "->createNewFile()Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            std::error_code error;
            const bool created = fsutil::createEmptyFileExclusive(javaStringOf(object(args[0])->getField("path")), error);
            if (error) host.throwException("Ljava/io/IOException;", "Unable to create file");
            return Value::makeBool(created);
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
