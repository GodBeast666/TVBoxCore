#include "http/pow_challenge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "utils/crypto_utils.h"
#include "utils/logger.h"

namespace tvbox {
namespace http {
namespace {

constexpr char kTag[] = "http/pow";

bool isIdentifierChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

// 挑战页的取值形如 `var TS = "1796027600", SIG = "f30d..."`，
// 一行里可能连着多个声明，所以按「标识符 + = + 字面量」逐个扫，而不是按行切。
bool jsStringValue(const std::string& source, std::string_view name, std::string& out) {
    std::size_t pos = 0;
    while ((pos = source.find(name, pos)) != std::string::npos) {
        const std::size_t begin = pos;
        const std::size_t after = begin + name.size();
        pos = after;
        if (begin > 0 && isIdentifierChar(source[begin - 1])) continue;
        if (after < source.size() && isIdentifierChar(source[after])) continue;
        std::size_t cursor = after;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size() || source[cursor] != '=') continue;
        ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size()) continue;
        const char quote = source[cursor];
        if (quote != '"' && quote != '\'') continue;
        const std::size_t end = source.find(quote, cursor + 1);
        if (end == std::string::npos) continue;
        out.assign(source, cursor + 1, end - cursor - 1);
        return true;
    }
    return false;
}

bool jsIntegerValue(const std::string& source, std::string_view name, unsigned long long& out) {
    std::size_t pos = 0;
    while ((pos = source.find(name, pos)) != std::string::npos) {
        const std::size_t begin = pos;
        const std::size_t after = begin + name.size();
        pos = after;
        if (begin > 0 && isIdentifierChar(source[begin - 1])) continue;
        if (after < source.size() && isIdentifierChar(source[after])) continue;
        std::size_t cursor = after;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        if (cursor >= source.size() || source[cursor] != '=') continue;
        ++cursor;
        while (cursor < source.size() && std::isspace(static_cast<unsigned char>(source[cursor])) != 0) ++cursor;
        unsigned long long value = 0;
        const char* first = source.data() + cursor;
        const char* last = source.data() + source.size();
        const auto converted = std::from_chars(first, last, value);
        if (converted.ec != std::errc{} || converted.ptr == first) continue;
        out = value;
        return true;
    }
    return false;
}

int hexDigitValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

bool looksLikePowChallenge(const HttpResponse& response) {
    if (response.statusCode() != 403) return false;
    const std::string marker = response.header("x-cdn-challenge");
    if (!marker.empty()) return true;
    const std::string& body = response.body();
    return body.find("__cdn_pow") != std::string::npos || body.find("powChallengeId") != std::string::npos ||
           (body.find("SIG = ") != std::string::npos && body.find("DIFF = ") != std::string::npos);
}

bool parsePowChallenge(const std::string& body, PowChallenge& out) {
    PowChallenge parsed;
    if (!jsStringValue(body, "SIG", parsed.sig) || !jsStringValue(body, "DIFF", parsed.diff)) return false;
    jsStringValue(body, "TS", parsed.ts);
    jsStringValue(body, "MODE", parsed.mode);
    jsStringValue(body, "POW", parsed.cookie_name);
    jsIntegerValue(body, "EXPECT", parsed.expect);
    jsIntegerValue(body, "MAX_ITER", parsed.max_iter);
    if (parsed.cookie_name.empty()) parsed.cookie_name = "__cdn_pow";
    if (parsed.diff.empty()) return false;
    if (parsed.diff.size() > 64) return false;
    for (const char c : parsed.diff) {
        if (hexDigitValue(c) < 0) return false;
    }
    out = parsed;
    return true;
}

bool solvePowChallenge(const PowChallenge& challenge, int workers, unsigned long long& nonce_out) {
    if (challenge.sig.empty() || challenge.diff.empty()) return false;

    std::vector<int> nibbles;
    nibbles.reserve(challenge.diff.size());
    for (const char c : challenge.diff) nibbles.push_back(hexDigitValue(c));

    unsigned long long limit = challenge.max_iter;
    if (limit == 0) limit = challenge.expect > 0 ? challenge.expect * 32 : (1ull << 21);
    if (limit == 0) return false;

    // 挑战页的 SIG 是定长前缀，中继状态只算一次。
    const crypto::Sha256Prefix state(std::string_view(challenge.sig));

    // 多源并发时可能同时在解多个站点的挑战：按当前活跃求解数切分核心，
    // 避免 N 个挑战各自开满线程把机器压垮（宿主侧并发搜索最多 20 路）。
    static std::atomic<int> active_solvers{0};
    const int concurrent = active_solvers.fetch_add(1, std::memory_order_relaxed) + 1;
    struct SolverGuard {
        ~SolverGuard() { active_solvers.fetch_sub(1, std::memory_order_relaxed); }
    } solver_guard;
    const int hardware = static_cast<int>(std::thread::hardware_concurrency());
    const int budget = std::max(1, (hardware > 0 ? hardware : 4) / concurrent);
    int requested = workers > 0 ? std::min(workers, budget) : budget;
    if (requested <= 0) requested = 1;
    requested = std::min(requested, 32);
    const std::size_t active = static_cast<std::size_t>(
        std::min<unsigned long long>(limit, static_cast<unsigned long long>(requested)));

    // 块级游标：候选按 kChunk 切片，谁空谁领。命中点未知，静态切分会让前段线程空转。
    constexpr unsigned long long kChunk = 16384;
    std::atomic<unsigned long long> cursor{0};
    std::atomic<unsigned long long> best{limit};
    std::atomic<bool> found{false};

    const auto scan = [&]() {
        std::array<char, 32> tail{};
        std::uint8_t digest[32] = {};
        while (!found.load(std::memory_order_relaxed)) {
            const unsigned long long begin = cursor.fetch_add(kChunk, std::memory_order_relaxed);
            if (begin >= limit) return;
            const unsigned long long count = std::min<unsigned long long>(kChunk, limit - begin);
            for (unsigned long long offset = 0; offset < count; ++offset) {
                const unsigned long long candidate = begin + offset;
                const auto converted = std::to_chars(tail.data(), tail.data() + tail.size(), candidate);
                if (converted.ec != std::errc{}) return;
                state.digest(std::string_view(tail.data(),
                                              static_cast<std::size_t>(converted.ptr - tail.data())),
                             digest);
                bool match = true;
                for (std::size_t i = 0; i < nibbles.size(); ++i) {
                    const std::uint8_t byte = digest[i >> 1];
                    const int value = (i % 2 == 0) ? (byte >> 4) : (byte & 0x0f);
                    if (value != nibbles[i]) {
                        match = false;
                        break;
                    }
                }
                if (!match) continue;
                unsigned long long current = best.load(std::memory_order_relaxed);
                while (candidate < current &&
                       !best.compare_exchange_weak(current, candidate, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
                }
                found.store(true, std::memory_order_relaxed);
                return;
            }
        }
    };

    std::vector<std::thread> threads;
    if (active > 1) threads.reserve(active - 1);
    try {
        for (std::size_t worker = 1; worker < active; ++worker) threads.emplace_back(scan);
    } catch (...) {
        found.store(true, std::memory_order_relaxed);
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
        return false;
    }
    scan();
    for (auto& thread : threads) {
        if (thread.joinable()) thread.join();
    }
    if (!found.load(std::memory_order_relaxed)) return false;
    nonce_out = best.load(std::memory_order_relaxed);
    return true;
}

std::string buildPowCookieValue(const PowChallenge& challenge, unsigned long long nonce) {
    std::string value = challenge.ts;
    value += '_';
    value += challenge.mode;
    value += '_';
    value += std::to_string(nonce);
    value += '_';
    value += challenge.sig;
    return value;
}

namespace {

struct PowCookieEntry {
    std::string value;
    std::chrono::steady_clock::time_point expires;
};

std::mutex& powCookieMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, PowCookieEntry>& powCookieStore() {
    static std::unordered_map<std::string, PowCookieEntry> store;
    return store;
}

constexpr auto kPowCookieTtl = std::chrono::minutes(10);
constexpr std::size_t kPowCookieCapacity = 64;

std::string trimCopy(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
    return std::string(text.substr(begin, end - begin));
}

bool equalsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(left[i])) !=
            std::tolower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

void parseCookiePairs(std::string_view header, std::vector<std::pair<std::string, std::string>>& pairs) {
    std::size_t pos = 0;
    while (pos <= header.size()) {
        const std::size_t end = header.find(';', pos);
        const std::string item = trimCopy(header.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos));
        if (!item.empty()) {
            const std::size_t eq = item.find('=');
            if (eq != std::string::npos && eq > 0) pairs.emplace_back(trimCopy(item.substr(0, eq)), trimCopy(item.substr(eq + 1)));
        }
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
}

}  // namespace

std::string powCookieHost(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return std::string();
    const std::size_t begin = scheme + 3;
    const std::size_t end = url.find_first_of("/?#", begin);
    std::string host = url.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
    const std::size_t at = host.rfind('@');
    if (at != std::string::npos) host = host.substr(at + 1);
    return host;
}

std::string loadCachedPowCookie(const std::string& host) {
    if (host.empty()) return std::string();
    std::lock_guard<std::mutex> lock(powCookieMutex());
    auto& store = powCookieStore();
    const auto it = store.find(host);
    if (it == store.end()) return std::string();
    if (std::chrono::steady_clock::now() >= it->second.expires) {
        store.erase(it);
        return std::string();
    }
    return it->second.value;
}

void storeCachedPowCookie(const std::string& host, const std::string& cookie) {
    if (host.empty() || cookie.empty()) return;
    std::lock_guard<std::mutex> lock(powCookieMutex());
    auto& store = powCookieStore();
    const auto now = std::chrono::steady_clock::now();
    const auto existing = store.find(host);
    // 挑战 cookie 与放行后下发的会话 cookie（__cdn_verified 之类）要并存，
    // 直接覆盖会让下个请求只剩半套凭证。
    const std::string merged = (existing != store.end() && now < existing->second.expires)
                                   ? mergeCookieHeader(existing->second.value, cookie)
                                   : cookie;
    if (store.size() >= kPowCookieCapacity && existing == store.end()) {
        for (auto it = store.begin(); it != store.end();) {
            it = now >= it->second.expires ? store.erase(it) : std::next(it);
        }
        if (store.size() >= kPowCookieCapacity) store.erase(store.begin());
    }
    store[host] = PowCookieEntry{merged, now + kPowCookieTtl};
}

std::string mergeCookieHeader(const std::string& base, const std::string& extra) {
    std::vector<std::pair<std::string, std::string>> pairs;
    parseCookiePairs(base, pairs);
    parseCookiePairs(extra, pairs);
    // 同名后写覆盖：pairs 里 base 在前、extra 在后，合并时保留最后一次出现的值。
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

std::string responseCookies(const HttpResponse& response) {
    std::string cookies;
    for (const auto& header : response.headers()) {
        if (!equalsIgnoreCase(header.first, "set-cookie")) continue;
        const std::size_t semicolon = header.second.find(';');
        const std::string pair = trimCopy(std::string_view(header.second).substr(0, semicolon));
        if (pair.find('=') == std::string::npos) continue;
        cookies = mergeCookieHeader(cookies, pair);
    }
    return cookies;
}

std::mutex& powSolveMutex(const std::string& host) {
    // shared_ptr 保证 mutex 地址稳定：unordered_map 扩容搬动的是指针，不是被锁对象。
    // 条目按 host 常驻不回收，规模受实际访问站点数约束。
    static std::mutex map_mutex;
    static std::unordered_map<std::string, std::shared_ptr<std::mutex>> mutexes;
    std::lock_guard<std::mutex> lock(map_mutex);
    auto& slot = mutexes[host];
    if (!slot) slot = std::make_shared<std::mutex>();
    return *slot;
}

}  // namespace http
}  // namespace tvbox
