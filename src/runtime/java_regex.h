#pragma once

#include <cstddef>
#include <regex>
#include <string>
#include <vector>

#include "runtime/builtin_methods.h"

namespace tvbox {

// java.util.regex.Pattern 的宿主实现
class JavaPattern : public JavaObject {
public:
    explicit JavaPattern(const std::string& regex_text);
    Value replace(InterpreterHost& host, const std::string& input,
                  const std::string& replacement, bool first_only) const;

    std::string regex_text;
    std::regex compiled;
    bool valid = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaPattern);
    }
};

// java.util.regex.Matcher 的宿主实现
class JavaMatcher : public JavaObject {
public:
    JavaMatcher(JavaPattern* pattern, const std::string& input);

    JavaPattern* pattern = nullptr;
    std::string input;
    std::vector<std::string> groups;
    std::vector<std::pair<size_t, size_t>> spans;
    bool matched = false;
    size_t match_start = 0;
    size_t match_end = 0;
    size_t append_position = 0;

    bool doFind();
    bool doMatches();

private:
    void capture(const std::smatch& result);
    size_t next_match_offset_ = 0;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(pattern);
        return typeid(*this) == typeid(JavaMatcher);
    }
};

// 注册 Pattern / Matcher 的内置方法
void registerRegexBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
