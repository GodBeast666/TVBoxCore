#include "runtime/java_regex.h"

#include "runtime/java_string.h"
#include "utils/logger.h"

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

bool appendReplacement(InterpreterHost& host, std::string& output,
                       const std::string& replacement, const std::smatch& match) {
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
            if (group >= match.size()) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Missing replacement group");
                return false;
            }
            while (i + 1 < replacement.size() && isDigit(replacement[i + 1])) {
                const size_t next = group * 10 + (replacement[i + 1] - '0');
                if (next >= match.size()) break;
                group = next;
                ++i;
            }
            output.append(match[group].first, match[group].second);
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
        if (regex_text.compare(0, 4, "(?i)") == 0) {
            flags |= std::regex::icase;
            start = 4;
        }
        compiled = std::regex(regex_text.substr(start), flags);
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
        if (!appendReplacement(host, output, replacement, match)) return Value();
        cursor = match[0].second;
        if (first_only) break;
    }
    output.append(cursor, input.cend());
    return Value::makeString(std::move(output));
}

JavaMatcher::JavaMatcher(JavaPattern* pattern, const std::string& input)
    : JavaObject("Ljava/util/regex/Matcher;"), pattern(pattern), input(input) {}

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
            matched = true;
            next_match_offset_ = static_cast<size_t>(result[0].second - input.cbegin());
            if (result[0].first == result[0].second) {
                ++next_match_offset_;
                while (next_match_offset_ < input.size() &&
                       (static_cast<unsigned char>(input[next_match_offset_]) & 0xc0) == 0x80) {
                    ++next_match_offset_;
                }
            }
            for (size_t i = 0; i < result.size(); ++i) {
                groups.push_back(result[i].str());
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
            matched = true;
            next_match_offset_ = input.size() + (input.empty() ? 1 : 0);
            for (const auto& group : result) groups.push_back(group.str());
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

    registry.registerMethod(kMatcher, "group", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (matcher == nullptr || !matcher->matched) return Value::makeString("");

        const int32_t index = args.size() > 1 ? arg(args, 1).asInt() : 0;
        if (index < 0 || static_cast<size_t>(index) >= matcher->groups.size()) {
            return Value::makeString("");
        }
        return Value::makeString(matcher->groups[static_cast<size_t>(index)]);
    });

    registry.registerMethod(kMatcher, "groupCount", [](InterpreterHost&,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        auto* matcher = dynamic_cast<JavaMatcher*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (matcher == nullptr) return Value::makeInt(0);
        return Value::makeInt(static_cast<int32_t>(
            matcher->groups.empty() ? 0 : matcher->groups.size() - 1));
    });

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
