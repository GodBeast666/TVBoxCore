#pragma once

#include <string>
#include <vector>

#include "http/http_client.h"
#include "spider/source.h"

namespace tvbox {

// ============================================================================
// CMS 源（苹果CMS / MacCMS 系）
//
// 覆盖 TVBox 配置里 type = 0 / 1 / 4 的源：接口是普通 HTTP 地址，返回 JSON 或 XML。
// 这类源不需要 jar、不需要 DEX 解释器，直接发请求 + 解析即可，
// 是兼容性收益最大的一块（生态里占相当比例）。
//
// 协议要点（与 TVBox / 苹果CMS 对齐）：
//   home      GET {api}                          → 分类列表 + 首页数据
//   category  GET {api}?ac={action}&t={tid}&pg={page}[&f={filters}]
//   detail    GET {api}?ac={action}&ids={id}
//   search    GET {api}?ac={action}&wd={keyword}[&pg={page}]
//   type=0 使用 videolist，type=1/4 使用 detail。
//   实际实现里不硬性区分：按响应正文首字符自动判定 XML('<') 还是 JSON('{')，
//   因为大量源站两种格式混着返回。
// ============================================================================
class CmsSource : public ISource {
public:
    CmsSource();
    ~CmsSource() override;

    CmsSource(const CmsSource&) = delete;
    CmsSource& operator=(const CmsSource&) = delete;

    bool load(const SourceConfig& config, const std::string& user_agent,
              int timeout_ms, bool verify_ssl, std::string* error = nullptr);

    // ---- ISource ----
    const char* kind() const override { return "cms"; }
    std::string homeContent(bool filter) override;
    std::string homeVideoContent() override;
    std::string liveContent(const std::string& url) override;
    std::string categoryContent(const std::string& tid, const std::string& page,
                                bool filter, const std::string& extend_json) override;
    std::string detailContent(const std::vector<std::string>& ids) override;
    std::string searchContent(const std::string& keyword, bool quick,
                              const std::string& page) override;
    std::string playerContent(const std::string& flag, const std::string& id,
                              const std::vector<std::string>& vip_flags) override;

    const SourceConfig& config() const override { return config_; }
    const std::string& lastError() const override { return last_error_; }

private:
    // 把 api 的既有查询参数与 extra 合并后返回完整 URL
    std::string buildUrl(const std::vector<std::pair<std::string, std::string>>& params) const;
    const char* listAction() const;

    // 发 GET 并返回正文；失败写 last_error_ 并返回空串
    std::string fetch(const std::string& url);

    // 把站点返回的 JSON/XML 统一转成 TVBox 契约的 JSON
    //   mode = Home    需要 class 数组
    //   mode = List    只要 list
    //   mode = Detail  需要完整字段（含 vod_play_url）
    enum class Mode { Home, List, Detail };
    std::string normalize(const std::string& body, Mode mode);

    SourceConfig config_;
    HttpClient http_;
    std::string last_error_;
    int timeout_ms_ = 15000;
};

} // namespace tvbox
