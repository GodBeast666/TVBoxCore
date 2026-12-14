#include "http/cloud_cookies.h"
#include "http/http_request.h"
#include "http/http_response.h"
#include "http/transfer_audit.h"
#include "utils/crypto_utils.h"

#include <future>
#include <stdexcept>

static int auditProbe() {
    using namespace tvbox;
    using Step = TransferAudit::Step;
    const std::string root = "https://drive-pc.quark.cn/1/clouddrive/";
    const std::string salt(32, 'a');
    const std::string baseline = salt + crypto::sha256Hex(salt + "existing");
    TransferAudit run(baseline), other(baseline), invalid("invalid");
    HttpRequest save(root + "share/sharepage/save?pr=ucpro&fr=pc");
    save.setMethod(HttpMethod::POST).setBody(R"({"fid_list":["shared"],"pdir_fid":"0"})");
    HttpRequest poll(root + "task?pr=ucpro&fr=pc&task_id=task1&retry_index=0");
    HttpRequest cleanup(root + "file/delete?pr=ucpro&fr=pc");
    cleanup.setMethod(HttpMethod::POST).setBody(R"({"action_type":2,"filelist":["copy"],"exclude_fids":[]})");
    const auto send = [](HttpRequest r, TransferAudit* audit) {
        auto step = TransferAudit::prepare(r, audit);
        if (step != Step::Ignore && r.followRedirects()) throw std::runtime_error("redirect enabled");
        return step;
    };
    const auto reply = [](TransferAudit& audit, Step step, const std::string& data, int status = 200) {
        HttpResponse response;
        response.setStatusCode(status);
        response.setBody(R"({"status":200,"code":0,"data":)" + data + "}");
        audit.observe(step, response);
    };
    if (send(save, nullptr) != Step::Block || send(save, &invalid) != Step::Block ||
        send(cleanup, &run) != Step::Block || send(poll, &run) != Step::Block) return 20;
    for (auto* audit : {&run, &other}) {
        if (send(save, audit) != Step::Save || send(save, audit) != Step::Block) return 21;
        reply(*audit, Step::Save, R"({"task_id":"task1"})");
        if (send(poll, audit) != Step::Poll) return 22;
    }
    HttpRequest wrong(poll.url() + "&task_id=other");
    if (send(wrong, &run) != Step::Block) return 23;
    const std::string complete = R"({"status":2,"task_id":"task1","save_as":{"save_as_top_fids":["copy"]}})";
    reply(other, Step::Poll, R"({"status":2,"save_as":{"save_as_top_fids":["existing"]}})");
    HttpRequest existing = cleanup;
    existing.setBody(R"({"action_type":2,"filelist":["existing"],"exclude_fids":[]})");
    if (send(existing, &other) != Step::Block) return 24;
    reply(run, Step::Poll, complete, 400);
    reply(run, Step::Poll, R"({"status":2,"task_id":"wrong","save_as":{"save_as_top_fids":["copy"]}})");
    reply(run, Step::Poll, R"({"status":1,"save_as":{"save_as_top_fids":["copy"]}})");
    if (send(cleanup, &run) != Step::Block || send(poll, &run) != Step::Poll) return 25;
    reply(run, Step::Poll, complete);
    if (send(cleanup, &other) != Step::Block || send(existing, &run) != Step::Block) return 26;
    for (const auto* body : {R"({"action_type":2,"filelist":["copy","other"],"exclude_fids":[]})",
                             R"({"action_type":2,"filelist":["other"],"filelist":["copy"],"exclude_fids":[]})",
                             R"({"action_type":2,"filelist":["copy"],"exclude_fids":["other"]})"}) {
        auto bad = cleanup;
        if (send(bad.setBody(body), &run) != Step::Block) return 27;
    }
    auto worker = std::async(std::launch::async, [&] { return send(cleanup, &run); });
    const auto first = send(cleanup, &run), second = worker.get();
    if ((first == Step::Cleanup) == (second == Step::Cleanup)) return 28;
    reply(run, Step::Cleanup, "{}", 400);
    if (send(cleanup, &run) != Step::Block || send(poll, &run) != Step::Block) return 29;
    return 0;
}

int main() {
    if (const int code = auditProbe()) return code;
    using namespace tvbox;
    const auto jar = parseCloudCookies(R"([
        {"name":"session","value":"example","domain":".quark.cn","path":"/api","expires":-1},
        {"name":"host","value":"only","domain":"drive.uc.cn","path":"/","expires":-1},
        {"name":"expired","value":"no","domain":".quark.cn","path":"/","expires":10}
    ])");
    if (cloudCookieHeader(jar, "pan.quark.cn", "/api/item?a=1", "") != "session=example" ||
        cloudCookieHeader(jar, "drive.uc.cn", "/", "") != "host=only") return 1;
    if (!cloudCookieHeader(jar, "pan.quark.cn", "/api/item", "foo=1; session=explicit").empty() ||
        !cloudCookieHeader(jar, "pan.quark.cn", "/apix", "").empty() ||
        !cloudCookieHeader(jar, "pan.quark.cn", "/api/../other", "").empty() ||
        !cloudCookieHeader(jar, "pan.quark.cn.evil.test", "/api", "").empty() ||
        !cloudCookieHeader(jar, "x.drive.uc.cn", "/", "").empty()) return 2;
    {
        const CloudCookieScope scope(jar);
        auto worker = std::async(std::launch::async, [] { return CloudCookieScope::current(); });
        if (CloudCookieScope::current() != jar || worker.get()) return 3;
    }
    if (CloudCookieScope::current()) return 4;
    if (mergeCloudCookies(jar, "pan.quark.cn", "/api", "null; session=null; lang=zh") != "lang=zh; session=example" ||
        mergeCloudCookies(jar, "pan.quark.cn", "/api", "other=null") != "other=null; session=example" ||
        !mergeCloudCookies(jar, "pan.quark.cn", "/api", "session=explicit; session=null").empty() ||
        !mergeCloudCookies(jar, "pan.quark.cn", "/api", "session=").empty() ||
        !mergeCloudCookies(jar, "other.test", "/api", "session=null").empty()) return 6;
    const auto uc = parseCloudCookies(R"([{"name":"test","value":"scoped","domain":".uc.cn","path":"/","expires":-1}])");
    const std::string query = "/1/clouddrive/file/sort?pr=UCBrowser&fr=pc&uc_param_str=&pdir_fid=0"
                              "&_page=1&_size=50&_fetch_total=1&_fetch_sub_dirs=0&_sort=file_type:asc,file_name:asc";
    const std::string address = "https://drive-pc.quark.cn" + query;
    HttpRequest request(address);
    request.setTimeoutMs(1234).setMaxResponseBytes(8192).addHeader("Cookie", "first=example");
    if (normalizeCloudDirectory(request, jar) || !normalizeCloudDirectory(request, uc) ||
        request.url() != "https://pc-api.uc.cn" + query || !request.verifySsl() || request.followRedirects() ||
        request.timeoutMs() != 1234 || request.maxResponseBytes() != 8192 || !request.cookie().empty()) return 7;
    for (const auto& field : request.headers()) if (field.first == "Cookie") return 8;
    for (const auto& target : {address + "&redirect=x", "https://other.test" + query, "http://drive-pc.quark.cn" + query}) {
        HttpRequest unchanged(target);
        if (normalizeCloudDirectory(unchanged, uc) || unchanged.url() != target) return 9;
    }
    HttpRequest post(address);
    post.setMethod(HttpMethod::POST);
    if (normalizeCloudDirectory(post, uc)) return 10;
    const auto pan = parseCloudCookies(R"([{"name":"test","value":"example","domain":".115.com","path":"/share","expires":-1}])");
    const std::string snap = "https://115cdn.com/webapi/share/snap";
    const std::string page = "?share_code=abc123&offset=0&receive_code=AB12&cid=0&asc=1&o=file_name";
    for (const auto& suffix : {page, std::string("?share_code=x&offset=100&receive_code=&cid=123&limit=9999&asc=1&o=file_name")}) {
        HttpRequest read(snap + suffix);
        read.setTimeoutMs(1599).setMaxResponseBytes(65536).addHeader("Cookie", "other=x").addHeader("Authorization", "example");
        if (normalizeCloudDirectory(read, uc) || !normalizeCloudDirectory(read, pan) ||
            read.url() != "https://webapi.115.com/share/snap" + suffix || !read.verifySsl() || read.followRedirects() ||
            read.transportCookiesEnabled() || read.timeoutMs() != 1599 || read.maxResponseBytes() != 65536) return 11;
        for (const auto& field : read.headers()) if (field.first != "Referer" && field.first != "Accept") return 12;
    }
    for (const auto& url : {snap + page + "&next=y", snap + page + "#x", snap + page.substr(0, 33),
                            snap + "?share_code=&offset=0&receive_code=&cid=0&asc=1&o=file_name",
                            snap + "?share_code=x&offset=0&receive_code=%20&cid=0&asc=1&o=file_name",
                            snap + "?share_code=x&offset=0&receive_code=&cid=-1&asc=1&o=file_name",
                            "https://115cdn.com/webapi/share/receive" + page, "https://115cdn.com.example/webapi/share/snap" + page}) {
        HttpRequest read(url);
        if (normalizeCloudDirectory(read, pan) || read.url() != url) return 13;
    }
    HttpRequest write(snap + page);
    write.setMethod(HttpMethod::POST);
    if (normalizeCloudDirectory(write, pan)) return 14;
    const std::string search = "https://115cdn.com/webapi/share/search?search_value=";
    const std::string tail = "&share_code=abc123&receive_code=AB12&limit=9999";
    for (const auto* term : {"电影 1", "%E7%94%B5%E5%BD%B1+1"}) {
        HttpRequest read(search + term + tail);
        read.setCookie("example=x").addHeader("Authorization", "example").setTimeoutMs(1234);
        if (normalizeCloudDirectory(read, uc) || !normalizeCloudDirectory(read, pan) ||
            read.url() != "https://webapi.115.com/share/search?search_value=%E7%94%B5%E5%BD%B1%201" + tail ||
            read.followRedirects() || !read.verifySsl() || read.transportCookiesEnabled() ||
            !read.cookie().empty() || read.timeoutMs() != 1234 || read.headers().size() != 2) return 15;
    }
    for (const auto& url : {search + tail, search + "a%0d" + tail, search + "%FF" + tail,
                            search + "a&extra=x" + tail, search + "a%26extra=x" + tail, search + "a" + tail + "#x",
                            search + "a" + tail + "&next=1", search + "a&share_code=x&receive_code=*&limit=9999"}) {
        HttpRequest read(url);
        if (normalizeCloudDirectory(read, pan) || read.url() != url) return 16;
    }
    HttpRequest submit(search + "test" + tail);
    submit.setMethod(HttpMethod::POST);
    if (normalizeCloudDirectory(submit, pan)) return 17;
    try {
        parseCloudCookies(R"([{"name":"a","value":"b","domain":"quark.cn.evil.test","path":"/","expires":-1}])");
    } catch (const std::invalid_argument&) {
        return 0;
    }
    return 5;
}
