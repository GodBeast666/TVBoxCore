#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct lxb_dom_node;
struct lxb_html_document;
struct lxb_selectors;
struct lxb_css_parser;
struct lxb_css_syntax_tokenizer;

namespace tvbox {

class NativeHtmlTree final {
public:
    static std::shared_ptr<NativeHtmlTree> parse(const std::string& html,
                                                 const std::string& base_url);
    ~NativeHtmlTree();

    NativeHtmlTree(const NativeHtmlTree&) = delete;
    NativeHtmlTree& operator=(const NativeHtmlTree&) = delete;

    lxb_dom_node* root() const;
    lxb_dom_node* parent(lxb_dom_node* node) const;
    lxb_dom_node* child(lxb_dom_node* node, size_t index) const;
    lxb_dom_node* nextSibling(lxb_dom_node* node) const;
    size_t childCount(lxb_dom_node* node) const;
    size_t siblingIndex(lxb_dom_node* node) const;
    std::vector<lxb_dom_node*> select(lxb_dom_node* context, const std::string& css);
    std::string attribute(lxb_dom_node* node, const std::string& name) const;
    bool hasAttribute(lxb_dom_node* node, const std::string& name) const;
    std::string text(lxb_dom_node* node) const;
    std::string innerHtml(lxb_dom_node* node) const;
    std::string ownText(lxb_dom_node* node) const;
    bool hasText(lxb_dom_node* node) const;
    std::string tagName(lxb_dom_node* node) const;
    std::string baseUrl() const { return base_url_; }

private:
    NativeHtmlTree();
    bool ready_ = false;
    lxb_html_document* document_ = nullptr;
    lxb_selectors* selectors_ = nullptr;
    lxb_css_parser* css_parser_ = nullptr;
    lxb_css_syntax_tokenizer* css_tokenizer_ = nullptr;
    std::string base_url_;
    std::mutex selectors_mutex_;
};

struct NativeHtmlNodeHandle {
    std::shared_ptr<NativeHtmlTree> tree;
    lxb_dom_node* node = nullptr;
};

} // namespace tvbox
