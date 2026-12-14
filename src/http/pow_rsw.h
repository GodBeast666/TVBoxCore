#pragma once

#include <string>

#include "http/http_response.h"

namespace tvbox {
namespace http {

// 「重复平方」（RSW 时间锁）站点校验。
//
// 和 pow_challenge.h 里的 CDN 挑战（403 + SIG/DIFF 前缀哈希 + nonce）是两套协议：
// 这类站点先返回一个自解页面或业务 JSON，里面给出 N/x/t，要求客户端算
// y = x^(2^t) mod N，再把 y 提交回 /res/pow 换验证 cookie。
// 特征：挑战页正文含 window.powChallengeId，或业务响应是 code=419 + worker/core/overlay 的 JSON。
struct RswChallenge {
    std::string n_hex;          // 模数（十六进制，不带 0x）
    std::string x_hex;          // 底数（十六进制）
    std::string challenge_id;   // 提交结果时回传的 id
    unsigned long long iterations = 0;  // t：平方次数
};

// 响应是否是 RSW 校验（页面形态或业务 JSON 形态）。
bool looksLikeRswChallenge(const HttpResponse& response);

// 正文是否是自解页面（含 window.powChallengeId）。
bool looksLikeRswChallengePage(const std::string& body);

// 正文是否是业务 JSON 形态（code=419 且带验证资源字段）。
bool looksLikeRswChallengeJson(const std::string& body);

// 正文是否是「未登录，访问受限」门页：验证已过但会话凭据没带全时站点返回它的静态页。
bool looksLikeRswNologinPage(const std::string& body);

// 从页面正文里取 powChallengeId。
std::string extractRswChallengeId(const std::string& body);

// 解析 /res/pow 下发的挑战 JSON（N/x/t/challenge_id）。
bool parseRswChallenge(const std::string& body, RswChallenge& out);

// 计算 y = x^(2^t) mod N，输出十六进制（小写、无前导零）。
// 迭代次数或模数超出预算时返回 false；耗时按 budget_ms 上限截断。
bool solveRswChallenge(const RswChallenge& challenge, std::string& y_hex, int budget_ms = 60000);

// 从完整 URL 取 "scheme://host[:port]"，用于拼 /res/pow 等站内路径。
std::string originOf(const std::string& url);

// 合并两组 cookie（"a=b; c=d"），同名以 right 为准；空串安全。
std::string mergeCookieStrings(const std::string& left, const std::string& right);

}  // namespace http
}  // namespace tvbox
