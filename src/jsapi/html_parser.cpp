#include "jsapi/html_parser.h"
#include "utils/string_utils.h"

// Gumbo-parser (Google, Apache 2.0) — vendored
#include "gumbo.h"

#include <algorithm>
#include <cctype>
#include <regex>
#include <string>
#include <vector>

namespace tvbox {

// ================================================================
// HtmlNode helpers
// ================================================================

static const std::string kEmpty;

const std::string& HtmlNode::attr(const std::string& name) const {
    auto it = attrs.find(name);
    return it != attrs.end() ? it->second : kEmpty;
}

std::string HtmlNode::textContent() const {
    if (type == Type::Text) return text;
    std::string result;
    for (auto& c : children) result += c->textContent();
    return result;
}

std::string HtmlNode::innerHTML() const {
    std::string result;
    for (auto& c : children) result += c->outerHtml();
    return result;
}

static const std::vector<std::string> VOID_TAGS = {
    "area","base","br","col","embed","hr","img","input",
    "link","meta","param","source","track","wbr"
};
static bool isVoidTag(const std::string& tag) {
    return std::find(VOID_TAGS.begin(), VOID_TAGS.end(), tag) != VOID_TAGS.end();
}

std::string HtmlNode::outerHtml() const {
    if (type == Type::Text)     return text;
    if (type == Type::Comment)  return "<!--" + text + "-->";
    if (type == Type::Document) return innerHTML();

    std::string result = "<" + tag;
    for (auto& [k, v] : attrs) {
        result += " " + k;
        if (!v.empty()) result += "=\"" + v + "\"";
    }
    if (isVoidTag(tag)) { result += ">"; return result; }
    result += ">" + innerHTML() + "</" + tag + ">";
    return result;
}

// ================================================================
// Gumbo → HtmlNode 转换
// ================================================================

static HtmlNodePtr convertNode(GumboNode* gnode, HtmlNode* parent) {
    if (!gnode) return nullptr;

    auto node = std::make_shared<HtmlNode>();
    node->parent = parent;

    switch (gnode->type) {
    case GUMBO_NODE_DOCUMENT:
        node->type = HtmlNode::Type::Document;
        break;

    case GUMBO_NODE_ELEMENT: {
        node->type = HtmlNode::Type::Element;

        // tag name: use Gumbo's normalized name for known tags,
        // fall back to original for custom/unknown
        GumboElement& el = gnode->v.element;
        if (el.tag != GUMBO_TAG_UNKNOWN) {
            node->tag = gumbo_normalized_tagname(el.tag);
        } else {
            GumboStringPiece& orig = el.original_tag;
            if (orig.data && orig.length > 0) {
                // original_tag includes "<tagname..." — extract just the name
                std::string raw(orig.data, orig.length);
                size_t s = (raw[0] == '<') ? 1 : 0;
                size_t e = s;
                while (e < raw.size() && !std::isspace((unsigned char)raw[e])
                       && raw[e] != '>' && raw[e] != '/') ++e;
                node->tag = str::toLower(raw.substr(s, e - s));
            }
        }

        // attributes
        GumboVector& gattrs = el.attributes;
        for (unsigned i = 0; i < gattrs.length; ++i) {
            auto* ga = static_cast<GumboAttribute*>(gattrs.data[i]);
            node->attrs[ga->name] = ga->value ? ga->value : "";
        }

        // children
        GumboVector& children = el.children;
        for (unsigned i = 0; i < children.length; ++i) {
            auto child = convertNode(static_cast<GumboNode*>(children.data[i]), node.get());
            if (child) node->children.push_back(child);
        }
        break;
    }

    case GUMBO_NODE_TEXT:
    case GUMBO_NODE_WHITESPACE:
        node->type = HtmlNode::Type::Text;
        node->text = gnode->v.text.text ? gnode->v.text.text : "";
        break;

    case GUMBO_NODE_COMMENT:
        node->type = HtmlNode::Type::Comment;
        node->text = gnode->v.text.text ? gnode->v.text.text : "";
        break;

    default:
        return nullptr;
    }

    return node;
}

// ================================================================
// HtmlParser
// ================================================================

HtmlNodePtr HtmlParser::parse(const std::string& html) {
    GumboOutput* output = gumbo_parse(html.c_str());

    auto root = std::make_shared<HtmlNode>();
    root->type = HtmlNode::Type::Document;

    if (output && output->root) {
        // Gumbo wraps everything in an html/head/body structure.
        // Walk the root element's children and attach them to our document root.
        GumboNode* groot = output->root;
        if (groot->type == GUMBO_NODE_ELEMENT) {
            GumboVector& children = groot->v.element.children;
            for (unsigned i = 0; i < children.length; ++i) {
                auto child = convertNode(static_cast<GumboNode*>(children.data[i]), root.get());
                if (child) root->children.push_back(child);
            }
        }
    }

    if (output) gumbo_destroy_output(&kGumboDefaultOptions, output);
    return root;
}

// ================================================================
// CssSelector
// ================================================================

struct SimpleSelector {
    std::string tag;
    std::string id;
    std::vector<std::string> classes;
    struct AttrTest { std::string name, op, value; };
    std::vector<AttrTest> attrs;
};

struct SelectorStep {
    char combinator = ' ';  // ' '=descendant, '>'=child
    SimpleSelector sel;
};

static SimpleSelector parseSimple(const std::string& s) {
    SimpleSelector ss;
    size_t i = 0, n = s.size();
    while (i < n && s[i] != '.' && s[i] != '#' && s[i] != '[') ++i;
    ss.tag = str::toLower(s.substr(0, i));
    while (i < n) {
        if (s[i] == '.') {
            ++i; size_t start = i;
            while (i < n && s[i] != '.' && s[i] != '#' && s[i] != '[') ++i;
            ss.classes.push_back(s.substr(start, i - start));
        } else if (s[i] == '#') {
            ++i; size_t start = i;
            while (i < n && s[i] != '.' && s[i] != '#' && s[i] != '[') ++i;
            ss.id = s.substr(start, i - start);
        } else if (s[i] == '[') {
            ++i; size_t start = i;
            while (i < n && s[i] != ']') ++i;
            std::string inner = s.substr(start, i - start);
            if (i < n) ++i;
            SimpleSelector::AttrTest at;
            for (auto& op : {"*=", "^=", "$=", "="}) {
                size_t p = inner.find(op);
                if (p != std::string::npos) {
                    at.name = inner.substr(0, p);
                    at.op   = op;
                    std::string v = inner.substr(p + strlen(op));
                    if (!v.empty() && (v.front()=='"'||v.front()=='\''))
                        v = v.substr(1, v.size() - 2);
                    at.value = v;
                    goto attr_done;
                }
            }
            at.name = inner; at.op = "";
            attr_done:
            ss.attrs.push_back(std::move(at));
        } else ++i;
    }
    return ss;
}

static std::vector<SelectorStep> parseSelector(const std::string& sel) {
    std::vector<SelectorStep> steps;
    std::string s = str::trim(sel);
    size_t i = 0, n = s.size();
    char pending = ' ';
    while (i < n) {
        while (i < n && std::isspace((unsigned char)s[i])) { pending = ' '; ++i; }
        if (i < n && s[i] == '>') { pending = '>'; ++i; continue; }
        size_t start = i;
        while (i < n && s[i] != ' ' && s[i] != '>') ++i;
        std::string token = s.substr(start, i - start);
        if (!token.empty()) {
            SelectorStep step;
            step.combinator = pending;
            step.sel = parseSimple(token);
            steps.push_back(std::move(step));
            pending = ' ';
        }
    }
    return steps;
}

static bool matchesSimple(const HtmlNode& node, const SimpleSelector& ss) {
    if (node.type != HtmlNode::Type::Element) return false;
    if (!ss.tag.empty() && ss.tag != "*" && node.tag != ss.tag) return false;
    if (!ss.id.empty() && node.attr("id") != ss.id) return false;
    for (auto& cls : ss.classes) {
        const std::string& cv = node.attr("class");
        bool found = false;
        size_t p = 0;
        while ((p = cv.find(cls, p)) != std::string::npos) {
            bool pre  = (p == 0 || std::isspace((unsigned char)cv[p-1]));
            bool post = (p+cls.size() >= cv.size() ||
                         std::isspace((unsigned char)cv[p+cls.size()]));
            if (pre && post) { found = true; break; }
            p += cls.size();
        }
        if (!found) return false;
    }
    for (auto& at : ss.attrs) {
        auto it = node.attrs.find(at.name);
        if (it == node.attrs.end()) return false;
        if (at.op.empty()) continue;
        const std::string& v = it->second;
        if      (at.op == "=")  { if (v != at.value) return false; }
        else if (at.op == "*=") { if (v.find(at.value) == std::string::npos) return false; }
        else if (at.op == "^=") { if (v.rfind(at.value,0) != 0) return false; }
        else if (at.op == "$=") {
            if (v.size() < at.value.size() ||
                v.substr(v.size()-at.value.size()) != at.value) return false;
        }
    }
    return true;
}

static void allDescendants(const HtmlNodePtr& node, HtmlNodeList& out) {
    for (auto& c : node->children) {
        if (c->type == HtmlNode::Type::Element) {
            out.push_back(c);
            allDescendants(c, out);
        }
    }
}

static HtmlNodeList applyStep(const HtmlNodeList& contexts, const SelectorStep& step) {
    HtmlNodeList candidates;
    if (step.combinator == '>') {
        for (auto& ctx : contexts)
            for (auto& c : ctx->children)
                if (c->type == HtmlNode::Type::Element)
                    candidates.push_back(c);
    } else {
        for (auto& ctx : contexts)
            allDescendants(ctx, candidates);
    }
    HtmlNodeList out;
    for (auto& c : candidates)
        if (matchesSimple(*c, step.sel))
            out.push_back(c);
    return out;
}

HtmlNodeList CssSelector::query(const HtmlNodePtr& root, const std::string& selector) {
    if (!root || selector.empty()) return {};
    auto steps = parseSelector(selector);
    if (steps.empty()) return {};

    HtmlNodeList all;
    allDescendants(root, all);
    HtmlNodeList current;
    for (auto& n : all)
        if (matchesSimple(*n, steps[0].sel))
            current.push_back(n);

    for (size_t i = 1; i < steps.size(); ++i)
        current = applyStep(current, steps[i]);

    return current;
}

HtmlNodePtr CssSelector::queryOne(const HtmlNodePtr& root, const std::string& selector) {
    auto list = query(root, selector);
    return list.empty() ? nullptr : list[0];
}

// ================================================================
// SpiderRule
// ================================================================

static std::vector<std::string> splitRule(const std::string& rule) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t p = rule.find("&&", start);
        if (p == std::string::npos) { parts.push_back(str::trim(rule.substr(start))); break; }
        parts.push_back(str::trim(rule.substr(start, p - start)));
        start = p + 2;
    }
    return parts;
}

static std::string extractFromNode(const HtmlNodePtr& node, const std::string& directive) {
    if (!node) return {};
    std::string d = str::trim(directive);
    if (d.empty() || d == "OuterHtml" || d == "outerHtml") return node->outerHtml();
    if (d == "Html" || d == "innerHTML" || d == "html")    return node->innerHTML();
    if (d == "Text" || d == "text" || d == "textContent")  return node->textContent();
    return node->attr(str::toLower(d));
}

std::string SpiderRule::pdfh(const std::string& html, const std::string& rule) {
    auto parts = splitRule(rule);
    if (parts.empty()) return {};
    auto root = HtmlParser::parse(html);
    auto node = CssSelector::queryOne(root, parts[0]);
    if (!node) return {};
    if (parts.size() == 1) return node->outerHtml();
    return extractFromNode(node, parts[1]);
}

std::vector<std::string> SpiderRule::pdfa(const std::string& html, const std::string& rule) {
    auto parts = splitRule(rule);
    if (parts.empty()) return {};
    auto root  = HtmlParser::parse(html);
    auto nodes = CssSelector::query(root, parts[0]);
    std::string directive = (parts.size() > 1) ? parts[1] : "OuterHtml";
    std::vector<std::string> result;
    result.reserve(nodes.size());
    for (auto& n : nodes) result.push_back(extractFromNode(n, directive));
    return result;
}

std::string SpiderRule::pdfi(const std::string& html, const std::string& rule) {
    auto parts = splitRule(rule);
    if (parts.empty()) return {};
    auto root = HtmlParser::parse(html);
    auto node = CssSelector::queryOne(root, parts[0]);
    return node ? node->innerHTML() : std::string{};
}

std::string SpiderRule::pdfj(const std::string& html, const std::string& rule) {
    std::string r = str::trim(rule);
    std::smatch m;

    if (r.rfind("var ",   0) == 0 || r.rfind("const ", 0) == 0 ||
        r.rfind("let ",   0) == 0) {
        std::string esc = std::regex_replace(
            r, std::regex(R"([-[\]{}()*+?.,\\^$|#\s])"), R"(\$&)");
        try {
            std::regex re(esc + R"(\s*=\s*(\{[\s\S]*?\}|\[[\s\S]*?\]))",
                          std::regex::ECMAScript);
            if (std::regex_search(html, m, re) && m.size() > 1) return m[1].str();
        } catch (...) {}
        return {};
    }
    try {
        std::regex re(r, std::regex::ECMAScript);
        if (std::regex_search(html, m, re))
            return m.size() > 1 ? m[1].str() : m[0].str();
    } catch (...) {}
    return {};
}

} // namespace tvbox
