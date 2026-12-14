#pragma once

#include <string>
#include <vector>

#include "http/http_response.h"

namespace tvbox {
namespace http {

// 站点 WAF 拦截判定：403 且正文是短小的拦截提示（例如 "Blocked by WAF rule: ..."，
// 或 CDN 只回 "browser verification required" 但不带挑战参数的短响应）。
bool isWafBlockedResponse(const HttpResponse& response);

// 从被拦的 ajax 搜索请求 URL 里取关键词和页码。
// 只认 path 含 /ajax/ 且 query 带 wd/keyword/searchkey 的请求，其它返回 false。
bool extractSuggestQuery(const std::string& url, std::string& keyword, int& page);

// 生成站内 HTML 搜索结果页的候选地址（按命中概率排序）。
std::vector<std::string> suggestFallbackUrls(const std::string& url, const std::string& keyword, int page);

// 从 HTML 搜索结果页里提取条目，输出与 maccms ajax/suggest 同构的 JSON：
// {"code":1,"msg":"ok","list":[{"vod_id","vod_name","vod_pic","vod_remarks"}]}
// 页面里没有可识别条目时返回 false，调用方保留原始响应。
bool synthesizeSuggestJson(const std::string& html, std::string& json_out);

}  // namespace http
}  // namespace tvbox
