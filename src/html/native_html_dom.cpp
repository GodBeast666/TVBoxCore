#include "html/native_html_dom.h"

#include <cctype>
#include <regex>
#include <string_view>

#include "json/json_parser.h"
#include "utils/string_utils.h"
#include "lexbor/css/parser.h"
#include "lexbor/css/selectors/selectors.h"
#include "lexbor/css/syntax/tokenizer.h"
#include "lexbor/dom/interfaces/attr.h"
#include "lexbor/dom/interfaces/element.h"
#include "lexbor/dom/interfaces/node.h"
#include "lexbor/dom/interfaces/text.h"
#include "lexbor/html/interfaces/document.h"
#include "lexbor/html/parser.h"
#include "lexbor/html/serialize.h"
#include "lexbor/selectors/selectors.h"

namespace tvbox {
namespace {

lxb_status_t appendMatch(lxb_dom_node_t* node, lxb_css_selector_specificity_t, void* context) {
    static_cast<std::vector<lxb_dom_node_t*>*>(context)->push_back(node);
    return LXB_STATUS_OK;
}

std::string_view textData(lxb_dom_node_t* node) {
    const auto& data = lxb_dom_interface_text(node)->char_data.data;
    return data.length == 0 ? std::string_view{} :
        std::string_view(reinterpret_cast<const char*>(data.data), data.length);
}

bool htmlWhitespace(char value) {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f';
}

std::string closeMalformedJsonLd(const std::string& html) {
    const auto folded = str::toLower(html);
    std::string repaired;
    size_t copied = 0;
    size_t cursor = 0;
    while ((cursor = folded.find("<script", cursor)) != std::string::npos) {
        const auto open_end = folded.find('>', cursor + 7);
        if (open_end == std::string::npos) break;
        const std::string_view opening(folded.data() + cursor, open_end - cursor);
        cursor = open_end + 1;
        if (opening.find("type=\"application/ld+json\"") == std::string_view::npos &&
            opening.find("type='application/ld+json'") == std::string_view::npos) continue;

        const auto script_end = folded.find("</script", cursor);
        const auto div_end = folded.find("</div>", cursor);
        if (div_end == std::string::npos || div_end >= script_end) continue;
        const auto next_div = folded.find("<div", div_end + 6);
        if (next_div == std::string::npos || next_div >= script_end) continue;

        // JSON-LD may legitimately contain HTML in strings. Preserve a complete JSON value.
        JsonValue metadata;
        if (JsonParser::parsePrefix(html.substr(cursor, script_end - cursor), metadata)) continue;
        // Recover only when ordinary markup is already visible inside the broken script.
        const auto span = folded.find("<span", cursor);
        const auto span_end = folded.find("</span>", span);
        if (span >= div_end || span_end >= div_end) continue;
        repaired.append(html, copied, span - copied);
        repaired.append("</script>");
        copied = span;
        cursor = next_div;
    }
    if (copied == 0) return {};
    repaired.append(html, copied, std::string::npos);
    return repaired;
}

std::string textContent(lxb_dom_node_t* node) {
    size_t length = 0;
    if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT) {
        node = lxb_dom_interface_node(lxb_dom_interface_document(node)->element);
        if (node == nullptr) return {};
    }
    lxb_char_t* value = lxb_dom_node_text_content(node, &length);
    if (value == nullptr) return {};
    std::string text(reinterpret_cast<const char*>(value), length);
    lxb_dom_document_destroy_text(node->owner_document, value);
    std::string normalized;
    normalized.reserve(text.size());
    bool pending_space = true;
    for (unsigned char character : text) {
        if (std::isspace(character)) { pending_space = true; continue; }
        if (pending_space && !normalized.empty()) normalized.push_back(' ');
        normalized.push_back(static_cast<char>(character));
        pending_space = false;
    }
    return normalized;
}

} // namespace

NativeHtmlTree::NativeHtmlTree() {
    document_ = lxb_html_document_create();
    if (document_ == nullptr) return;
    selectors_ = lxb_selectors_create();
    css_tokenizer_ = lxb_css_syntax_tokenizer_create();
    css_parser_ = lxb_css_parser_create();
    if (selectors_ == nullptr || css_tokenizer_ == nullptr || css_parser_ == nullptr ||
        lxb_selectors_init(selectors_) != LXB_STATUS_OK ||
        lxb_css_syntax_tokenizer_init(css_tokenizer_) != LXB_STATUS_OK ||
        lxb_css_parser_init(css_parser_, css_tokenizer_) != LXB_STATUS_OK) return;
    lxb_selectors_opt_set(selectors_, static_cast<lxb_selectors_opt_t>(
        LXB_SELECTORS_OPT_MATCH_ROOT | LXB_SELECTORS_OPT_MATCH_FIRST));
    ready_ = true;
}

NativeHtmlTree::~NativeHtmlTree() {
    if (selectors_ != nullptr) lxb_selectors_destroy(selectors_, true);
    if (css_parser_ != nullptr) lxb_css_parser_destroy(css_parser_, true);
    if (css_tokenizer_ != nullptr) lxb_css_syntax_tokenizer_destroy(css_tokenizer_);
    if (document_ != nullptr) lxb_html_document_destroy(document_);
}

std::shared_ptr<NativeHtmlTree> NativeHtmlTree::parse(const std::string& html,
                                                       const std::string& base_url) {
    auto tree = std::shared_ptr<NativeHtmlTree>(new NativeHtmlTree());
    if (!tree->ready_) return {};
    tree->base_url_ = base_url;
    const auto repaired = html.find("application/ld+json") != std::string::npos
        ? closeMalformedJsonLd(html) : std::string();
    const auto& input = repaired.empty() ? html : repaired;
    const auto* bytes = reinterpret_cast<const lxb_char_t*>(input.data());
    if (lxb_html_document_parse(tree->document_, bytes, input.size()) != LXB_STATUS_OK) return {};
    return tree;
}

lxb_dom_node* NativeHtmlTree::root() const {
    return document_ != nullptr ? lxb_dom_interface_node(document_) : nullptr;
}

lxb_dom_node* NativeHtmlTree::parent(lxb_dom_node* node) const {
    return node != nullptr ? node->parent : nullptr;
}

lxb_dom_node* NativeHtmlTree::child(lxb_dom_node* node, size_t index) const {
    if (node == nullptr) return nullptr;
    auto* current = node->first_child;
    while (current != nullptr && index != 0) { current = current->next; --index; }
    return current;
}

lxb_dom_node* NativeHtmlTree::nextSibling(lxb_dom_node* node) const {
    return node != nullptr ? node->next : nullptr;
}

size_t NativeHtmlTree::childCount(lxb_dom_node* node) const {
    size_t count = 0;
    if (node != nullptr) for (auto* current = node->first_child; current != nullptr; current = current->next) ++count;
    return count;
}

size_t NativeHtmlTree::siblingIndex(lxb_dom_node* node) const {
    if (node == nullptr || node->parent == nullptr) return 0;
    size_t index = 0;
    for (auto* current = node->parent->first_child; current != nullptr && current != node; current = current->next) ++index;
    return index;
}

std::vector<lxb_dom_node*> NativeHtmlTree::select(lxb_dom_node* context,
                                                   const std::string& css) {
    std::lock_guard<std::mutex> lock(selectors_mutex_);
    std::vector<lxb_dom_node*> matches;
    if (context == nullptr || selectors_ == nullptr || css_parser_ == nullptr || css.empty()) return matches;
    const auto* bytes = reinterpret_cast<const lxb_char_t*>(css.data());
    lxb_css_selector_list_t* list = lxb_css_selectors_parse(css_parser_, bytes, css.size());
    if (list == nullptr && css.find('[') != std::string::npos) {
        // Jsoup also accepts unquoted attribute values containing a literal colon.
        static const std::regex colon_attribute(
            R"((\[[-_a-zA-Z0-9]+\s*[~|^$*]?=\s*)([-_a-zA-Z0-9]+(?::[-_a-zA-Z0-9]+)+)(\s*\]))");
        const auto quoted = std::regex_replace(css, colon_attribute, "$1\"$2\"$3");
        if (quoted != css) {
            list = lxb_css_selectors_parse(css_parser_, reinterpret_cast<const lxb_char_t*>(quoted.data()),
                                           quoted.size());
        }
    }
    if (list == nullptr) return matches;
    lxb_selectors_find(selectors_, context, list, appendMatch, &matches);
    lxb_css_selector_list_destroy_memory(list);
    return matches;
}

std::string NativeHtmlTree::attribute(lxb_dom_node* node, const std::string& name) const {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return {};
    auto* attribute = lxb_dom_element_attr_by_name(lxb_dom_interface_element(node),
        reinterpret_cast<const lxb_char_t*>(name.data()), name.size());
    if (attribute == nullptr) return {};
    size_t length = 0;
    const lxb_char_t* value = lxb_dom_attr_value(attribute, &length);
    return value != nullptr ? std::string(reinterpret_cast<const char*>(value), length) : std::string();
}

std::string NativeHtmlTree::text(lxb_dom_node* node) const {
    return node != nullptr ? textContent(node) : std::string();
}

std::string NativeHtmlTree::innerHtml(lxb_dom_node* node) const {
    if (node == nullptr) return {};
    std::string html;
    const auto append = [](const lxb_char_t* bytes, size_t size, void* context) -> lxb_status_t {
        static_cast<std::string*>(context)->append(reinterpret_cast<const char*>(bytes), size);
        return LXB_STATUS_OK;
    };
    if (lxb_html_serialize_deep_cb(node, append, &html) != LXB_STATUS_OK) return {};

    // The relocated Element.html() uses HTML output settings with pretty printing enabled.
    size_t begin = 0;
    size_t end = html.size();
    while (begin < end && static_cast<unsigned char>(html[begin]) <= 0x20) ++begin;
    while (begin < end && static_cast<unsigned char>(html[end - 1]) <= 0x20) --end;
    return html.substr(begin, end - begin);
}

std::string NativeHtmlTree::ownText(lxb_dom_node* node) const {
    std::string result;
    bool space = false;
    for (auto* child = node ? node->first_child : nullptr; child; child = child->next) {
        if (child->type == LXB_DOM_NODE_TYPE_ELEMENT && child->local_name == LXB_TAG_BR) {
            space = true;
        }
        if (child->type != LXB_DOM_NODE_TYPE_TEXT) continue;
        for (char value : textData(child)) {
            if (htmlWhitespace(value)) {
                space = true;
                continue;
            }
            if (space && !result.empty()) result.push_back(' ');
            result.push_back(value);
            space = false;
        }
    }
    return result;
}

bool NativeHtmlTree::hasText(lxb_dom_node* node) const {
    auto* current = node ? node->first_child : nullptr;
    while (current) {
        if (current->type == LXB_DOM_NODE_TYPE_TEXT) {
            for (char value : textData(current)) {
                if (!htmlWhitespace(value)) return true;
            }
        }
        if (current->type == LXB_DOM_NODE_TYPE_ELEMENT && current->first_child) {
            current = current->first_child;
            continue;
        }
        while (current != node && !current->next) current = current->parent;
        if (current == node) break;
        current = current->next;
    }
    return false;
}

bool NativeHtmlTree::hasAttribute(lxb_dom_node* node, const std::string& name) const {
    return node && node->type == LXB_DOM_NODE_TYPE_ELEMENT &&
        lxb_dom_element_attr_by_name(lxb_dom_interface_element(node),
            reinterpret_cast<const lxb_char_t*>(name.data()), name.size()) != nullptr;
}

std::string NativeHtmlTree::tagName(lxb_dom_node* node) const {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return {};
    size_t length = 0;
    const auto* value = lxb_dom_element_qualified_name(lxb_dom_interface_element(node), &length);
    return value != nullptr ? std::string(reinterpret_cast<const char*>(value), length) : std::string();
}

} // namespace tvbox
