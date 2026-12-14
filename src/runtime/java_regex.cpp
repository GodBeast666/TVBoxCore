#include "runtime/java_regex.h"

#include <string_view>

#include "runtime/java_string.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

std::string text(const Value& value) {
    return javaStringOf(value);
}

bool isDigit(char character) {
    return character >= '0' && character <= '9';
}

template <class AppendGroup>
bool appendReplacement(InterpreterHost& host, std::string& output,
                       const std::string& replacement, size_t count, AppendGroup append_group) {
    for (size_t i = 0; i < replacement.size(); ++i) {
        const char character = replacement[i];
        if (character == '\\') {
            if (++i == replacement.size()) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Missing escaped replacement character");
                return false;
            }
            output += replacement[i];
        } else if (character == '$') {
            if (++i == replacement.size() || !isDigit(replacement[i])) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid replacement group reference");
                return false;
            }
            size_t group = replacement[i] - '0';
            if (group >= count) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Missing replacement group");
                return false;
            }
            while (i + 1 < replacement.size() && isDigit(replacement[i + 1])) {
                const size_t next = group * 10 + (replacement[i + 1] - '0');
                if (next >= count) break;
                group = next;
                ++i;
            }
            append_group(group);
        } else {
            output += character;
        }
    }
    return true;
}

} // namespace

JavaPattern::JavaPattern(const std::string& regex_text)
    : JavaObject("Ljava/util/regex/Pattern;"), regex_text(regex_text) {
    try {
        auto flags = std::regex::ECMAScript;
        size_t start = 0;
        bool dotall = false;
        while (regex_text.compare(start, 2, "(?") == 0) {
            const auto end = regex_text.find_first_not_of("is", start + 2);
            if (end == std::string::npos || end == start + 2 || regex_text[end] != ')') break;
            const auto modifiers = std::string_view(regex_text).substr(start + 2, end - start - 2);
            if (modifiers.find('i') != std::string_view::npos) flags |= std::regex::icase;
            if (modifiers.find('s') != std::string_view::npos) dotall = true;
            start = end + 1;
        }
        std::string expression = regex_text.substr(start);
        if (dotall) {
            expression.clear();
            bool in_class = false;
            for (size_t i = start; i < regex_text.size(); ++i) {
                const char character = regex_text[i];
                if (character == '.' && !in_class) {
                    expression += R"([\s\S])";
                    continue;
                }
                expression += character;
                if (character == '\\' && i + 1 < regex_text.size()) expression += regex_text[++i];
                else if (character == '[') in_class = true;
                else if (character == ']') in_class = false;
            }
        }
        compiled = std::regex(expression, flags);
        valid = true;
    } catch (const std::regex_error& error) {
        valid = false;
        TVBOX_LOGD("regex", "Invalid pattern (length=%zu, code=%d)",
                   regex_text.size(), static_cast<int>(error.code()));
    }
}

Value JavaPattern::replace(InterpreterHost& host, const std::string& input,
                           const std::string& replacement, bool first_only) const {
    std::string output;
    auto cursor = input.cbegin();
    for (auto it = std::sregex_iterator(input.begin(), input.end(), compiled);
         it != std::sregex_iterator(); ++it) {
        const auto& match = *it;
        output.append(cursor, match[0].first);
        if (!appendReplacement(host, output, replacement, match.size(), [&](size_t i) {
            output.append(match[i].first, match[i].second);
        })) return Value();
        cursor = match[0].second;
        if (first_only) break;
    }
    output.append(cursor, input.cend());
    return Value::makeString(std::move(output));
}

JavaMatcher::JavaMatcher(JavaPattern* pattern, const std::string& input)
    : JavaObject("Ljava/util/regex/Matcher;"), pattern(pattern), input(input) {}

void JavaMatcher::capture(const std::smatch& result) {
    matched = true;
    match_start = result[0].first - input.cbegin();
    match_end = result[0].second - input.cbegin();
    next_match_offset_ = match_end;
    spans.clear();
    for (const auto& group : result) {
        groups.push_back(group.str());
        if (group.matched) spans.emplace_back(group.first - input.cbegin(), group.second - input.cbegin());
        else spans.emplace_back(input.npos, input.npos);
    }
}

bool JavaMatcher::doFind() {
    if (pattern == nullptr || !pattern->valid) return false;

    matched = false;
    groups.clear();
    if (next_match_offset_ > input.size()) return false;

    try {
        std::smatch result;
        const auto start = input.cbegin() + next_match_offset_;
        const auto flags = next_match_offset_ == 0 ? std::regex_constants::match_default
                                                  : std::regex_constants::match_prev_avail;
        if (std::regex_search(start, input.cend(), result, pattern->compiled, flags)) {
            capture(result);
            if (result[0].first == result[0].second) {
                ++next_match_offset_;
                while (next_match_offset_ < input.size() &&
                       (static_cast<unsigned char>(input[next_match_offset_]) & 0xc0) == 0x80) {
                    ++next_match_offset_;
                }
            }
        }
    } catch (const std::regex_error&) {
        matched = false;
    }
    if (!matched) next_match_offset_ = input.size() + 1;
    return matched;
}

bool JavaMatcher::doMatches() {
    if (pattern == nullptr || !pattern->valid) return false;

    matched = false;
    groups.clear();

    try {
        std::smatch result;
        if (std::regex_match(input, result, pattern->compiled)) {
            capture(result);
            if (input.empty()) ++next_match_offset_;
        }
    } catch (const std::regex_error&) {
        matched = false;
    }
    return matched;
}

void registerRegexBuiltins(BuiltinRegistry& registry) {
    const std::string kPattern = "Ljava/util/regex/Pattern;";
    const std::string kMatcher = "Ljava/util/regex/Matcher;";

    registry.registerMethod(kPattern, "compile", [](InterpreterHost& host,
                                                    const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        // 静态方法：args[0] 即正则字符串
        const std::string regex_text = text(arg(args, 0));
        return Value::makeObject(host.heap().create<JavaPattern>(regex_text));
    });

    // Pattern.quote(String)：把文本转成可安全嵌入正则的字面量（\\Q...\\E）。
    registry.registerMethod(kPattern + "->quote(Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto literal = text(arg(args, 0));
            std::string escaped;
            escaped.reserve(literal.size() + 4);
            escaped += "\\Q";
            for (size_t i = 0; i < literal.size(); ++i) {
                escaped += literal[i];
                // 字面量里的 \E 必须拆开，防止提前结束引用块
                if (literal.compare(i, 2, "\\E") == 0) {
                    escaped += "\\E\\\\Q";
                    ++i;
                }
            }
            escaped += "\\E";
            return Value::makeString(escaped);
        });

    registry.registerMethod(kPattern, "matcher", [](InterpreterHost& host,
                                                    const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        auto* pattern = dynamic_cast<JavaPattern*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        const std::string input = text(arg(args, 1));
        return Value::makeObject(host.heap().create<JavaMatcher>(pattern, input));
    });

    registry.registerMethod(kPattern, "pattern", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        auto* pattern = dynamic_cast<JavaPattern*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeString(pattern != nullptr ? pattern->regex_text : std::string());
    });

    registry.registerMethod(kPattern, "split", [](InterpreterHost& host,
                                                  const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        auto* pattern = dynamic_cast<JavaPattern*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        const std::string input = text(arg(args, 1));

        std::vector<std::string> parts;
        if (pattern != nullptr && pattern->valid) {
            try {
                std::sregex_token_iterator it(input.begin(), input.end(), pattern->compiled, -1);
                std::sregex_token_iterator end;
                for (; it != end; ++it) parts.push_back(*it);
            } catch (const std::regex_error&) {
                parts.push_back(input);
            }
        } else {
            parts.push_back(input);
        }

        auto* array = host.newArray(ValueType::OBJECT, parts.size());
        if (array == nullptr) return Value::makeObject(nullptr);
        array->class_name = "[Ljava/lang/String;";
        for (size_t i = 0; i < parts.size(); ++i) {
            array->elements[i] = Value::makeString(parts[i]);
        }
        return Value::makeArray(array);
    });

    registry.registerMethod(kMatcher, "find", [](InterpreterHost&, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeBool(matcher != nullptr && matcher->doFind());
    });

    registry.registerMethod(kMatcher, "matches", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeBool(matcher != nullptr && matcher->doMatches());
    });

    for (const char* signature : {"start()I", "end()I", "start(I)I", "end(I)I"}) {
        registry.registerMethod(kMatcher + "->" + signature, [](InterpreterHost& host, const std::vector<Value>& args,
                                                                  const std::string&, const std::string& name) {
            auto* matcher = dynamic_cast<JavaMatcher*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!matcher || !matcher->matched) {
                host.throwException("Ljava/lang/IllegalStateException;", "No match available");
                return Value();
            }
            const size_t index = args.size() == 1 ? 0 : arg(args, 1).asInt();
            if (index >= matcher->spans.size()) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Invalid regex group");
                return Value();
            }
            const auto span = matcher->spans[index];
            const auto pos = name == "start" ? span.first : span.second;
            return Value::makeInt(pos == std::string::npos ? -1 : static_cast<int32_t>(str::utf16Length(matcher->input.substr(0, pos))));
        });
    }
    registry.registerMethod(kMatcher, "group", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (matcher == nullptr || !matcher->matched) return Value::makeString("");

        const int32_t index = args.size() > 1 ? arg(args, 1).asInt() : 0;
        if (index < 0 || static_cast<size_t>(index) >= matcher->groups.size()) {
            return Value::makeString("");
        }
        if (matcher->spans[index].first == std::string::npos) return Value::makeObject(nullptr);
        return Value::makeString(matcher->groups[static_cast<size_t>(index)]);
    });

    registry.registerMethod(kMatcher, "groupCount", [](InterpreterHost&,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeInt(matcher && matcher->pattern ? matcher->pattern->compiled.mark_count() : 0);
    });

    for (const std::string builder : {"Ljava/lang/StringBuffer;", "Ljava/lang/StringBuilder;"}) {
        registry.registerMethod(kMatcher + "->appendReplacement(" + builder + "Ljava/lang/String;)" + kMatcher,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* matcher = dynamic_cast<JavaMatcher*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                auto* output = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
                if (!matcher || !output) {
                    host.throwException("Ljava/lang/NullPointerException;", "Missing matcher or destination");
                    return Value();
                }
                if (!matcher->matched || matcher->append_position > matcher->match_start) {
                    host.throwException("Ljava/lang/IllegalStateException;", "No match available to append");
                    return Value();
                }
                std::string expanded;
                if (!appendReplacement(host, expanded, text(arg(args, 2)), matcher->groups.size(),
                                       [&](size_t i) { expanded += matcher->groups[i]; })) return Value();
                output->buffer.append(matcher->input, matcher->append_position,
                                      matcher->match_start - matcher->append_position);
                output->buffer += expanded;
                matcher->append_position = matcher->match_end;
                return arg(args, 0);
            });
        registry.registerMethod(kMatcher + "->appendTail(" + builder + ")" + builder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* matcher = dynamic_cast<JavaMatcher*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                auto* output = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
                if (!matcher || !output) {
                    host.throwException("Ljava/lang/NullPointerException;", "Missing matcher or destination");
                    return Value();
                }
                output->buffer.append(matcher->input, matcher->append_position, std::string::npos);
                return arg(args, 1);
            });
    }

    registry.registerMethod(kMatcher, "replaceAll", [](InterpreterHost& host,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        const std::string replacement = text(arg(args, 1));

        if (matcher == nullptr || matcher->pattern == nullptr || !matcher->pattern->valid) {
            return Value::makeString(matcher != nullptr ? matcher->input : std::string());
        }
        try {
            return matcher->pattern->replace(host, matcher->input, replacement, false);
        } catch (const std::regex_error&) {
            return Value::makeString(matcher->input);
        }
    });
}

} // namespace tvbox
