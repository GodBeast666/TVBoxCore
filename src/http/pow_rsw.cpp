#include "http/pow_rsw.h"

#include <chrono>
#include <cctype>
#include <cstddef>
#include <string_view>
#include <vector>

#include <tommath.h>

#include "utils/logger.h"

namespace tvbox {
namespace http {
namespace {

constexpr char kTag[] = "http/pow-rsw";

// 单次挑战的迭代上限：正常站点在 2e5~1e6 量级，超过这里的值按不可信处理，
// 避免远端用超大 t 把宿主线程长时间占住。
constexpr unsigned long long kMaxIterations = 20ull * 1000ull * 1000ull;

bool isIdentifierChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

// 在 JSON / 页面正文里取 "name":"value"（也接受 name = "value" 的页面写法）。
bool jsonStringValue(std::string_view source, std::string_view name, std::string& out) {
    std::size_t pos = 0;
    while ((pos = source.find(name, pos)) != std::string_view::npos) {
        const std::size_t begin = pos;
        const std::size_t after = begin + name.size();
        pos = after;
        if (begin > 0 && isIdentifierChar(source[begin - 1])) continue;
        if (after < source.size() && isIdentifierChar(source[after])) continue;
        std::size_t cursor = after;
        // JSON 形态是 "name":"value"：键有闭合引号，页面形态是 name = "value"。
        if (begin > 0 && source[begin - 1] == '"' && cursor < source.size() && source[cursor] == '"') ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size() || (source[cursor] != ':' && source[cursor] != '=')) continue;
        ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size()) continue;
        const char quote = source[cursor];
        if (quote != '"' && quote != '\'') continue;
        const std::size_t end = source.find(quote, cursor + 1);
        if (end == std::string_view::npos) continue;
        out.assign(source.substr(cursor + 1, end - cursor - 1));
        return true;
    }
    return false;
}

bool jsonIntegerValue(std::string_view source, std::string_view name, unsigned long long& out) {
    std::size_t pos = 0;
    while ((pos = source.find(name, pos)) != std::string_view::npos) {
        const std::size_t begin = pos;
        const std::size_t after = begin + name.size();
        pos = after;
        if (begin > 0 && isIdentifierChar(source[begin - 1])) continue;
        if (after < source.size() && isIdentifierChar(source[after])) continue;
        std::size_t cursor = after;
        if (begin > 0 && source[begin - 1] == '"' && cursor < source.size() && source[cursor] == '"') ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size() || (source[cursor] != '=' && source[cursor] != ':')) continue;
        ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        unsigned long long value = 0;
        bool digits = false;
        while (cursor < source.size() && std::isdigit(static_cast<unsigned char>(source[cursor])) != 0) {
            const unsigned long long digit = static_cast<unsigned long long>(source[cursor] - '0');
            if (value > (0xFFFFFFFFFFFFFFFFull - digit) / 10ull) return false;
            value = value * 10ull + digit;
            digits = true;
            ++cursor;
        }
        if (!digits) continue;
        out = value;
        return true;
    }
    return false;
}

bool containsAll(std::string_view source, const std::vector<std::string_view>& needles) {
    for (const auto needle : needles) {
        if (source.find(needle) == std::string_view::npos) return false;
    }
    return true;
}

struct MpInts {
    mp_int modulus{}, value{}, temp{}, rmod{}, r2{};
    mp_digit rho = 0;
    bool ready = false;
    ~MpInts() {
        if (!ready) return;
        mp_clear_multi(&modulus, &value, &temp, &rmod, &r2, nullptr);
    }
};

}  // namespace

bool looksLikeRswChallengePage(const std::string& body) {
    if (body.empty()) return false;
    return body.find("powChallengeId") != std::string::npos;
}

bool looksLikeRswChallengeJson(const std::string& body) {
    if (body.empty() || body.front() != '{') return false;
    // 站点在验证缺失时返回业务 JSON：code=419，并附带验证器资源路径。
    if (body.find("\"code\":419") == std::string::npos && body.find("\"code\": 419") == std::string::npos) {
        return false;
    }
    return body.find("\"worker\"") != std::string::npos || body.find("\"overlay\"") != std::string::npos ||
           body.find("\"core\"") != std::string::npos;
}

bool looksLikeRswNologinPage(const std::string& body) {
    if (body.empty() || body.size() > 64 * 1024) return false;
    return body.find("未登录，访问受限") != std::string::npos ||
           body.find("_BT.PC.HTML('nologin')") != std::string::npos ||
           body.find("_BT.PC.HTML(\"nologin\")") != std::string::npos;
}

bool looksLikeRswChallenge(const HttpResponse& response) {
    if (response.hasError()) return false;
    if (response.statusCode() != 200) return false;
    const std::string& body = response.body();
    // 页面形态（HTML 里的 powChallengeId）与业务形态（419 JSON）都接管：
    // 原生只需一次验证就能把结果留在 host cookie 池里，JAR 后续请求直接复用。
    // 「未登录」门页同样要走一遍：验证 cookie 是签给当时那套凭据的，缺了它内容页进不去。
    return looksLikeRswChallengePage(body) || looksLikeRswChallengeJson(body) ||
           looksLikeRswNologinPage(body);
}

std::string extractRswChallengeId(const std::string& body) {
    std::string id;
    if (jsonStringValue(body, "powChallengeId", id)) return id;
    return std::string();
}

bool parseRswChallenge(const std::string& body, RswChallenge& out) {
    RswChallenge parsed;
    if (!jsonStringValue(body, "N", parsed.n_hex) || !jsonStringValue(body, "x", parsed.x_hex)) {
        TVBOX_LOGD(kTag, "RSW challenge missing N/x");
        return false;
    }
    if (!jsonIntegerValue(body, "t", parsed.iterations) || parsed.iterations == 0) {
        TVBOX_LOGD(kTag, "RSW challenge missing t");
        return false;
    }
    jsonStringValue(body, "challenge_id", parsed.challenge_id);
    if (parsed.n_hex.empty() || parsed.n_hex.size() > 4096 || parsed.x_hex.empty() || parsed.x_hex.size() > 4096) {
        TVBOX_LOGD(kTag, "RSW challenge operand size rejected n=%zu x=%zu", parsed.n_hex.size(), parsed.x_hex.size());
        return false;
    }
    for (const char c : parsed.n_hex) {
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0) return false;
    }
    for (const char c : parsed.x_hex) {
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0) return false;
    }
    if (parsed.iterations > kMaxIterations) {
        TVBOX_LOGW(kTag, "RSW challenge iterations %llu over budget", parsed.iterations);
        return false;
    }
    out = parsed;
    return true;
}

bool solveRswChallenge(const RswChallenge& challenge, std::string& y_hex, int budget_ms) {
    y_hex.clear();
    if (challenge.n_hex.empty() || challenge.x_hex.empty() || challenge.iterations == 0) return false;
    if (challenge.iterations > kMaxIterations) return false;

    MpInts ints;
    if (mp_init_multi(&ints.modulus, &ints.value, &ints.temp, &ints.rmod, &ints.r2, nullptr) != MP_OKAY) {
        return false;
    }
    ints.ready = true;
    if (mp_read_radix(&ints.modulus, challenge.n_hex.c_str(), 16) != MP_OKAY) return false;
    if (mp_read_radix(&ints.value, challenge.x_hex.c_str(), 16) != MP_OKAY) return false;
    if (mp_iszero(&ints.modulus)) return false;
    if (mp_isneg(&ints.modulus)) return false;

    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::milliseconds(budget_ms > 0 ? budget_ms : 60000);
    // 这条链是 y = (...((x^2)^2)...)^2 的串行时间锁，步与步之间是强依赖，多线程拆分拿不到并行度。
    // 能压的是单步代价：转到 Montgomery 域后每步只做一次大整数平方 + 一次归约，
    // 比 mp_sqrmod（每步都要做一次完整除法取模）快数倍。
    bool montgomery = mp_montgomery_setup(&ints.modulus, &ints.rho) == MP_OKAY;
    if (montgomery) {
        if (mp_2expt(&ints.rmod, ints.modulus.used * MP_DIGIT_BIT) != MP_OKAY) return false;
        if (mp_mod(&ints.rmod, &ints.modulus, &ints.rmod) != MP_OKAY) return false;
        if (mp_sqrmod(&ints.rmod, &ints.modulus, &ints.r2) != MP_OKAY) return false;
        if (mp_mulmod(&ints.value, &ints.r2, &ints.modulus, &ints.temp) != MP_OKAY) return false;
        if (mp_montgomery_reduce(&ints.temp, &ints.modulus, ints.rho) != MP_OKAY) return false;
        mp_exch(&ints.value, &ints.temp);
    }
    for (unsigned long long i = 0; i < challenge.iterations; ++i) {
        if (montgomery) {
            if (mp_sqr(&ints.value, &ints.temp) != MP_OKAY) return false;
            if (mp_montgomery_reduce(&ints.temp, &ints.modulus, ints.rho) != MP_OKAY) return false;
        } else if (mp_sqrmod(&ints.value, &ints.modulus, &ints.temp) != MP_OKAY) {
            return false;
        }
        mp_exch(&ints.value, &ints.temp);
        // 每 16384 次看一次时钟：既不超过预算，也不让时间检查本身成为热点。
        if ((i & 0x3FFFull) == 0x3FFFull && std::chrono::steady_clock::now() > deadline) {
            TVBOX_LOGW(kTag, "RSW solve exceeded budget at %llu/%llu", i + 1, challenge.iterations);
            return false;
        }
    }
    // 出 Montgomery 域：再归约一次就得到真正的 y（值乘以 R^-1）。
    if (montgomery && mp_montgomery_reduce(&ints.value, &ints.modulus, ints.rho) != MP_OKAY) return false;

    const int radix = 16;
    const std::size_t capacity = static_cast<std::size_t>(mp_count_bits(&ints.value)) / 4u + 4u;
    std::vector<char> buffer(capacity, '\0');
    std::size_t written = 0;
    if (mp_to_radix(&ints.value, buffer.data(), buffer.size(), &written, radix) != MP_OKAY) return false;
    // 只按 NUL 之前的字符构造：mp_to_radix 的 written 长度口径在不同版本里不同，
    // 一旦把结尾 NUL 也算进字符串，提交的 y 就会带上 \0，服务端只回 success=false。
    y_hex.assign(buffer.data());
    // 站点用 JS 的 Number/BigInt toString(16) 生成十六进制（小写），提交时要逐字符一致。
    for (char& c : y_hex) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    TVBOX_LOGD(kTag, "RSW solved t=%llu in %lld ms", challenge.iterations,
               static_cast<long long>(elapsed.count()));
    return !y_hex.empty();
}

std::string originOf(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return std::string();
    const std::size_t begin = scheme + 3;
    const std::size_t end = url.find_first_of("/?#", begin);
    std::string host = url.substr(0, end == std::string::npos ? std::string::npos : end);
    if (host.size() <= begin) return std::string();
    return host;
}

std::string mergeCookieStrings(const std::string& left, const std::string& right) {
    std::vector<std::pair<std::string, std::string>> pairs;
    const auto absorb = [&](const std::string& header) {
        std::size_t pos = 0;
        while (pos < header.size()) {
            std::size_t end = header.find(';', pos);
            if (end == std::string::npos) end = header.size();
            std::string item = header.substr(pos, end - pos);
            const std::size_t first = item.find_first_not_of(" \t");
            const std::size_t last = item.find_last_not_of(" \t");
            std::string pair;
            if (first != std::string::npos) pair = item.substr(first, last - first + 1);
            const std::size_t equals = pair.find('=');
            if (equals != std::string::npos && equals > 0) {
                pairs.emplace_back(pair.substr(0, equals), pair.substr(equals + 1));
            }
            pos = end + 1;
        }
    };
    absorb(left);
    absorb(right);
    std::vector<std::pair<std::string, std::string>> merged;
    for (const auto& pair : pairs) {
        bool replaced = false;
        for (auto& slot : merged) {
            if (slot.first == pair.first) {
                slot.second = pair.second;
                replaced = true;
                break;
            }
        }
        if (!replaced) merged.push_back(pair);
    }
    std::string header;
    for (const auto& pair : merged) {
        if (!header.empty()) header += "; ";
        header += pair.first;
        header += '=';
        header += pair.second;
    }
    return header;
}

}  // namespace http
}  // namespace tvbox