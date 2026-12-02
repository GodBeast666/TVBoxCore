#pragma once

#include <string>
#include <vector>

// ============================================================================
// 统一源接口
//
// TVBox 生态里的源种类很多，接入方式差异极大：
//
//   type 0 / 1 / 4   CMS（苹果CMS / MacCMS）JSON+XML 接口，纯 HTTP，不需要 jar
//   type 3           Spider：csp_XXX / .jar / .dex  →  DEX 解释器
//                    Spider：.js / .py              →  脚本引擎
//   type 5           Kazumi 规则源
//   type 2           Android 专属，无法移植
//
// 无论底层是 HTTP JSON、DEX 字节码还是脚本，对外都返回同样形状的 JSON 文本，
// 上层（Engine / C API / 壳软件）完全不需要感知源的实现方式。
// ============================================================================

namespace tvbox {

// TVBox 源配置（对应配置 JSON 里 sites 数组的一个元素）
struct SourceConfig {
    std::string key;            // 源标识
    std::string name;           // 显示名称
    std::string api;            // 原始 api（本地路径或远程地址）
    std::string ext;            // 扩展参数，通常是 JSON
    std::string jar_path;       // 已下载到本地的 jar 路径
    std::string class_hint;     // 类名提示（csp_XXX 的 XXX），为空则自动挑选

    int type = 3;               // 0/1/4=CMS  3=Spider  5=Kazumi
    bool searchable = true;
    bool quick_search = false;
};

class ISource {
public:
    virtual ~ISource() = default;

    // 源类型标识，用于日志与诊断："cms" / "jar" / "js" / "py"
    virtual const char* kind() const = 0;

    // 业务方法返回原文；失败返回空串并把原因写入 lastError()
    virtual std::string homeContent(bool filter) = 0;
    virtual std::string homeVideoContent() = 0;
    virtual std::string liveContent(const std::string& url) = 0;
    virtual std::string categoryContent(const std::string& tid, const std::string& page,
                                        bool filter, const std::string& extend_json) = 0;
    virtual std::string detailContent(const std::vector<std::string>& ids) = 0;
    virtual std::string searchContent(const std::string& keyword, bool quick,
                                      const std::string& page) = 0;
    virtual std::string playerContent(const std::string& flag, const std::string& id,
                                      const std::vector<std::string>& vip_flags) = 0;

    virtual const SourceConfig& config() const = 0;
    virtual const std::string& lastError() const = 0;
};

} // namespace tvbox
