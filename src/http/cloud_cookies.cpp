#include "http/cloud_cookies.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "json/json_parser.h"
#include "http/http_request.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {

bool suffix(std::string_view host, std::string_view domain) {
    return host.size() > domain.size() && host[host.size() - domain.size() - 1] == '.' &&
           host.substr(host.size() - domain.size()) == domain;
}

bool providerDomain(std::string_view domain) {
    if (domain.empty() || domain.front() == '.' || domain.back() == '.' ||
        domain.find("..") != domain.npos || domain.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != domain.npos) {
        return false;
    }
    for (std::string_view root : {"quark.cn", "uc.cn", "baidu.com", "115.com", "alipan.com", "aliyundrive.com"}) {
        if (domain == root || suffix(domain, root)) return true;
    }
    return false;
}

} // namespace

thread_local CloudCookies CloudCookieScope::active_;

CloudCookies parseCloudCookies(const std::string& json) {
    if (json.empty() || json == "[]") return {};
    const auto invalid = [] { throw std::invalid_argument("Invalid cloud cookie data"); };
    JsonValue root;
    if (json.size() > 1000000 || !JsonParser::parse(json, root) || !root.isArray() || root.items().size() > 256) invalid();
    auto result = std::make_shared<std::vector<CloudCookie>>();
    for (const auto& row : root.items()) {
        CloudCookie cookie{row.get("name").asString(), row.get("value").asString(), row.get("domain").asString(),
                           row.get("path").asString(), row.get("expires").asDouble()};
        std::string_view domain(cookie.domain);
        if (!domain.empty() && domain.front() == '.') domain.remove_prefix(1);
        if (!row.get("name").isString() || !row.get("value").isString() || !row.get("expires").isNumber() ||
            !std::isfinite(cookie.expires) || cookie.expires < -1 || cookie.expires > 253402300799.0 ||
            cookie.name.empty() || cookie.name.size() + cookie.value.size() > 8192 ||
            cookie.name.find_first_not_of("!#$%&'*+.^_`|~0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-") != cookie.name.npos ||
            !std::all_of(cookie.value.begin(), cookie.value.end(), [](unsigned char ch) {
                return ch >= 33 && ch <= 126 && ch != '"' && ch != ',' && ch != ';' && ch != '\\';
            }) || !providerDomain(domain) || cookie.path.empty() || cookie.path.front() != '/' ||
            !std::all_of(cookie.path.begin(), cookie.path.end(), [](unsigned char ch) { return ch >= 33 && ch <= 126; })) invalid();
        result->push_back(std::move(cookie));
    }
    std::stable_sort(result->begin(), result->end(), [](const auto& left, const auto& right) {
        return left.path.size() > right.path.size();
    });
    return result->empty() ? CloudCookies{} : result;
}

std::string cloudCookieHeader(const CloudCookies& cookies, const std::string& host,
                              const std::string& raw_path, const std::string& existing) {
    if (!cookies) return {};
    const auto now = static_cast<double>(std::time(nullptr));
    const auto path = raw_path.empty() || raw_path.front() != '/' ? "/" : raw_path.substr(0, raw_path.find_first_of("?#"));
    const auto hostname = str::toLower(host);
    const auto folded_path = str::toLower(path);
    if (path.find('\\') != path.npos || folded_path.find("%2e") != path.npos ||
        path.find("/../") != path.npos || path.find("/./") != path.npos ||
        str::endsWith(path, "/..") || str::endsWith(path, "/.")) return {};
    std::unordered_set<std::string> present;
    for (const auto& entry : str::split(existing, ";")) {
        const auto equals = entry.find('=');
        if (equals != entry.npos) present.insert(str::trim(entry.substr(0, equals)));
    }
    std::string result;
    for (const auto& cookie : *cookies) {
        std::string_view domain(cookie.domain);
        const bool subdomains = domain.front() == '.';
        if (subdomains) domain.remove_prefix(1);
        if ((cookie.expires != -1 && cookie.expires <= now) ||
            (hostname != domain && !(subdomains && suffix(hostname, domain))) ||
            (path != cookie.path && (path.compare(0, cookie.path.size(), cookie.path) != 0 ||
              (cookie.path.back() != '/' && path[cookie.path.size()] != '/'))) ||
            present.count(cookie.name)) continue;
        if (existing.size() + result.size() + cookie.name.size() + cookie.value.size() + 4 > 16384) break;
        if (!result.empty()) result += "; ";
        result += cookie.name + '=' + cookie.value;
    }
    return result;
}

std::string mergeCloudCookies(const CloudCookies& cookies, const std::string& host,
                              const std::string& path, const std::string& existing) {
    if (!cookies || existing.size() > 16384) return {};
    if (existing.empty()) return cloudCookieHeader(cookies, host, path, {});
    if (existing.find("null") == existing.npos) {
        const auto extra = cloudCookieHeader(cookies, host, path, existing);
        return extra.empty() ? std::string{} : existing + "; " + extra;
    }
    // Java StringBuilder may serialize a missing field as the literal "null".
    // Ignore that placeholder only if the same cookie can be supplied for this URL.
    std::string retained;
    const auto scoped = cloudCookieHeader(cookies, host, path, "");
    if (scoped.empty()) return {};
    for (const auto& raw : str::split(existing, ";")) {
        const auto item = str::trim(raw);
        if (item.empty() || item == "null") continue;
        const auto eq = item.find('=');
        if (eq != item.npos && str::trim(item.substr(eq + 1)) == "null") {
            const auto key = str::trim(item.substr(0, eq)) + "=";
            if (str::startsWith(scoped, key) || scoped.find("; " + key) != scoped.npos) continue;
        }
        if (!retained.empty()) retained += "; ";
        retained += item;
    }
    if (retained.empty()) return scoped;
    const auto extra = cloudCookieHeader(cookies, host, path, retained);
    return extra.empty() ? std::string{} : retained + "; " + extra;
}

namespace {
// Rebuild only recognized directory reads. Credentials are selected by the
// transport for the new origin. Never carry over source headers or cookies.
bool directoryTarget(HttpRequest& request, std::string url, const char* referer) {
    HttpRequest target(std::move(url));
    target.setVerifySsl(true).setFollowRedirects(false).setTimeoutMs(request.timeoutMs());
    target.setPhaseLimits(request.phaseLimits());
    target.setMaxResponseBytes(request.maxResponseBytes());
    target.disableTransportCookies();
    target.addHeader("Referer", referer).addHeader("Accept", "application/json");
    request = std::move(target);
    return true;
}

bool shareQuery(std::string_view query, bool search) {
    constexpr std::string_view digits = "0123456789";
    constexpr std::string_view code = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    const auto field = [&](std::string_view prefix, std::string_view alphabet, size_t min, size_t max) {
        if (query.substr(0, prefix.size()) != prefix) return false;
        query.remove_prefix(prefix.size());
        const auto length = query.find('&');
        if (length < min || length > max || query.substr(0, length).find_first_not_of(alphabet) != query.npos) return false;
        query.remove_prefix(length);
        return true;
    };
    if (search) return field("&share_code=", code, 1, 32) && field("&receive_code=", code, 0, 8) &&
                       query == "&limit=9999";
    return field("?share_code=", code, 1, 32) && field("&offset=", digits, 1, 10) &&
           field("&receive_code=", code, 0, 8) && field("&cid=", digits, 1, 20) &&
           (query == "&asc=1&o=file_name" || query == "&limit=9999&asc=1&o=file_name");
}
} // namespace

bool normalizeCloudDirectory(HttpRequest& request, const CloudCookies& cookies) {
    constexpr std::string_view snapshot = "https://115cdn.com/webapi/share/snap";
    constexpr std::string_view search = "https://115cdn.com/webapi/share/search?search_value=";
    constexpr std::string_view origin = "https://drive-pc.quark.cn";
    constexpr std::string_view path = "/1/clouddrive/file/sort";
    const std::string_view url = request.url();
    if (!cookies || request.method() != HttpMethod::GET || url.size() > 1024 ||
        !request.body().empty() || !request.params().empty() || !request.proxy().empty() ||
        !request.dnsOverrides().empty()) return false;
    if (url.substr(0, snapshot.size()) == snapshot) {
        const auto query = url.substr(snapshot.size());
        if (!shareQuery(query, false) || cloudCookieHeader(cookies, "webapi.115.com", "/share/snap", {}).empty()) return false;
        return directoryTarget(request, "https://webapi.115.com/share/snap" + std::string(query), "https://115.com/");
    }
    if (url.substr(0, search.size()) == search) {
        const auto query = url.substr(search.size());
        const auto end = query.find('&');
        if (!end || end == query.npos || !shareQuery(query.substr(end), true)) return false;
        // Re-encode the keyword as one value, including spaces and multibyte text.
        const auto term = str::urlDecode(std::string(query.substr(0, end)));
        if (term.size() > 256 || !str::isValidUtf8(term) || std::any_of(term.begin(), term.end(), [](unsigned char c) {
                return c < 32 || c == 127 || c == '#' || c == '&' || c == '%' || c == '\\';
            }) || cloudCookieHeader(cookies, "webapi.115.com", "/share/search", {}).empty()) return false;
        return directoryTarget(request, "https://webapi.115.com/share/search?search_value=" + str::urlEncode(term) +
                               std::string(query.substr(end)), "https://115.com/");
    }
    // UC desktop query joined to the Quark base URL.
    if (url.substr(0, origin.size()) != origin || url.substr(origin.size(), path.size()) != path) return false;
    const auto query = url.substr(origin.size() + path.size());
    constexpr std::string_view prefix = "?pr=UCBrowser&fr=pc&uc_param_str=&pdir_fid=";
    if (query.substr(0, prefix.size()) != prefix) return false;
    auto rest = query.substr(prefix.size());
    const auto endId = rest.find('&');
    if (!endId || endId > 128 || rest.substr(0, endId).find_first_not_of(
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-") != rest.npos) return false;
    rest.remove_prefix(endId);
    if (rest.substr(0, 7) != "&_page=") return false;
    rest.remove_prefix(7);
    const auto endPage = rest.find_first_not_of("0123456789");
    if (!endPage || endPage > 8) return false;
    rest.remove_prefix(endPage);
    constexpr std::string_view sort = "&_size=50&_fetch_total=1&_fetch_sub_dirs=0&_sort=";
    if (rest.substr(0, sort.size()) != sort) return false;
    rest.remove_prefix(sort.size());
    if (rest != "file_type:asc,file_name:asc" && rest != "file_type:asc,file_name:desc" &&
        rest != "updated_at:asc" && rest != "updated_at:desc") return false;
    if (cloudCookieHeader(cookies, "pc-api.uc.cn", std::string(path), {}).empty()) return false;
    return directoryTarget(request, "https://pc-api.uc.cn" + std::string(url.substr(origin.size())), "https://drive.uc.cn/");
}

} // namespace tvbox
