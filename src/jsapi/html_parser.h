#pragma once

#include <string>
#include <vector>
#include <memory>
#include <unordered_map>

namespace tvbox {

// ----------------------------------------------------------------
// HtmlNode — DOM 树节点
// ----------------------------------------------------------------
struct HtmlNode {
    enum class Type { Element, Text, Comment, Document };

    Type                                          type   = Type::Element;
    std::string                                   tag;        // 小写，如 "div"
    std::unordered_map<std::string, std::string>  attrs;      // 属性，key 小写
    std::string                                   text;       // Type::Text / Comment
    std::vector<std::shared_ptr<HtmlNode>>        children;
    HtmlNode*                                     parent = nullptr;

    // 便捷取属性，缺省返回空串
    const std::string& attr(const std::string& name) const;

    // outerHTML / innerHTML 序列化
    std::string outerHtml() const;
    std::string innerHTML() const;

    // 文本内容（递归拼接所有 Text 子节点）
    std::string textContent() const;
};

using HtmlNodePtr  = std::shared_ptr<HtmlNode>;
using HtmlNodeList = std::vector<HtmlNodePtr>;

// ----------------------------------------------------------------
// HtmlParser — 宽容解析器（参照浏览器行为处理常见畸形 HTML）
// ----------------------------------------------------------------
class HtmlParser {
public:
    // 解析完整 HTML 文档或片段，返回虚拟根节点（type=Document）
    static HtmlNodePtr parse(const std::string& html);
};

// ----------------------------------------------------------------
// CssSelector — CSS 选择器子集
//
// 支持的语法（足以覆盖 95% TVBox spider 写法）：
//   tag          元素名，如 div
//   .class       类选择器（匹配 class 属性含该词）
//   #id          id 选择器
//   [attr]       属性存在
//   [attr=val]   属性等值
//   [attr*=val]  属性包含
//   [attr^=val]  属性前缀
//   [attr$=val]  属性后缀
//   A B          后代（空格分隔）
//   A>B          直接子代
//
// 组合：多个简单选择器可在同一节拍拼接，如 div.card>a[href]
// ----------------------------------------------------------------
class CssSelector {
public:
    // 在 root 下查找所有匹配节点（DFS，不含 root 自身）
    static HtmlNodeList query(const HtmlNodePtr& root, const std::string& selector);

    // 仅返回第一个匹配节点，nullptr 表示未找到
    static HtmlNodePtr queryOne(const HtmlNodePtr& root, const std::string& selector);
};

// ----------------------------------------------------------------
// SpiderRule — TVBox 链式规则解析与执行
//
// 规则格式（与 JS 端 pdfh/pdfa 完全相同）：
//   "selector&&attr"         取属性值
//   "selector&&Text"         取文本内容
//   "selector&&Html"         取 innerHTML
//   "selector&&OuterHtml"    取 outerHTML
//   "selector"               无 && 时默认取 outerHTML（pdfa 返回数组）
//
// 链式：多个 && 时，第一段是 CSS 选择器，后续段依次对结果再取属性/文本
// ----------------------------------------------------------------
class SpiderRule {
public:
    // pdfh：在 html 片段上执行规则，返回第一个结果字符串
    static std::string pdfh(const std::string& html, const std::string& rule);

    // pdfa：返回所有匹配节点按规则提取后的字符串数组
    static std::vector<std::string> pdfa(const std::string& html, const std::string& rule);

    // pdfi：等价 pdfh 但强制返回 innerHTML（无视 && 后的属性段）
    static std::string pdfi(const std::string& html, const std::string& rule);

    // pdfj：从 html 中用正则提取内嵌 JSON 片段，rule 为变量名或正则
    //        如 rule="var searchResult" 会提取 "var searchResult = {...}" 中的 JSON
    static std::string pdfj(const std::string& html, const std::string& rule);
};

} // namespace tvbox
