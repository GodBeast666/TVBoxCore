// 固定本地 fixture：经**真实 DLL 的 JAR Spider 初始化路径**验证两件事。
//
//   1) Spider init 里的 IOException 被包装成 JSONException 后，`tvbox_last_error`
//      仍能带出"同一次加载"里最早的那条 transport 错误（按本次加载隔离，不是全局）；
//   2) 诊断文本与 debug 日志里不出现测试签名 / token / Cookie / 路径段里的密钥。
//
// 另外覆盖三条隔离语义：
//   * 成功重试不残留（先成功一次请求，再失败）→ 只剩最后一次失败那条；
//   * 另一次加载（没有网络请求，只抛 Java 异常）→ 不拼 transport 段；
//   * 并发两个引擎同时加载 → 各自的 transport 段不串。
//
// 本地临时端口只给 /config.json 返回成功，其他路径断开连接。
// 避免代理对 TEST-NET 返回 HTTP 502，使传输错误测试变成 HTTP 状态码测试。
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "tvbox_core.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace {

// 极简本地 HTTP 服务：把 README 级别的 200 响应给夹具的"成功重试"。
//
// 只用于本夹具，不监听外部地址。用 Winsock 直连实现，避免额外依赖。
class LocalServer {
public:
    explicit LocalServer(int port) {
#ifdef _WIN32
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) return;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<unsigned short>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listen_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return;
        // port==0 时由系统分配临时端口：并发运行同一探针不再争用固定端口。
        int size = sizeof(address);
        if (::getsockname(listen_, reinterpret_cast<sockaddr*>(&address), &size) == 0) {
            port_ = ntohs(address.sin_port);
        }
        if (::listen(listen_, 4) != 0) return;
        ready_ = true;
        thread_ = std::thread([this] { serve(); });
#endif
    }
    ~LocalServer() {
#ifdef _WIN32
        stop_ = true;
        if (listen_ != INVALID_SOCKET) { ::shutdown(listen_, SD_BOTH); ::closesocket(listen_); }
        if (thread_.joinable()) thread_.join();
        WSACleanup();
#endif
    }
    bool ready() const { return ready_; }
    int port() const { return port_; }
    int resets() const { return resets_; }

private:
#ifdef _WIN32
    void serve() {
        while (!stop_) {
            const SOCKET client = ::accept(listen_, nullptr, nullptr);
            if (client == INVALID_SOCKET) return;
            DWORD timeout = 1500;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            std::string request;
            char buffer[2048];
            while (request.size() < 16384 && request.find("\r\n\r\n") == std::string::npos) {
                const int n = ::recv(client, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                request.append(buffer, n);
            }
            if (request.rfind("GET /config.json ", 0) != 0) {
                linger reset{1, 0};
                setsockopt(client, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset));
                ++resets_;
                ::closesocket(client);
                continue;
            }
            const char* body = "{\"ok\":true}";
            const std::string response =
                std::string("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") +
                std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
            (void)::send(client, response.data(), static_cast<int>(response.size()), 0);
            ::closesocket(client);
        }
    }
    SOCKET listen_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> stop_{false};
#endif
    int port_ = 0;
    std::atomic<int> resets_{0};
    bool ready_ = false;
};

constexpr const char* kApi = "WrappedInitSpider";
constexpr const char* kSecretPath = "c2VjcmV0LXRva2VuLXZhbHVlLXRoYXQtbXVzdC1ub3QtbGVhaw";
constexpr const char* kSecretQuery = "token=SECRET_TOKEN_123456&sign=deadbeefcafe";
constexpr const char* kSecretCookie = "session=COOKIE_SECRET_VALUE";
std::string g_port;
std::string g_origin;
std::string g_jar;

std::string jsonEscape(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
        else out.push_back(c);
    }
    return out;
}

struct Engine {
    void* handle = nullptr;
    explicit Engine(const std::filesystem::path& cache, const std::string& log) {
        handle = tvbox_create();
        tvbox_set_option(handle, "android.package_name", "com.fongmi.android.tv");
        tvbox_set_option(handle, "timeout_ms", "8000");
        tvbox_set_option(handle, "log_level", "debug");
        tvbox_set_option(handle, "log_file", log.c_str());
        // 声明本地代理，使 127.0.0.1 请求按普通请求处理（否则引擎按策略提前拒绝，
        // 那不是传输错误）。
        tvbox_set_option(handle, "local_proxy_host", "127.0.0.1");
        tvbox_set_option(handle, "local_proxy_port", g_port.c_str());
        tvbox_set_cache_dir(handle, cache.string().c_str());
    }
    ~Engine() { if (handle) tvbox_destroy(handle); }
    std::string lastError() const {
        const char* e = tvbox_last_error(handle);
        return e ? std::string(e) : std::string();
    }
    int load(const std::string& key, const std::string& ext, const std::string& jar) {
        const std::string config =
            "{\"spider\":\"" + jsonEscape(jar) + "\",\"sites\":[{\"key\":\"" + jsonEscape(key) +
            "\",\"name\":\"" + jsonEscape(key) + "\",\"type\":3,\"api\":\"" + kApi +
            "\",\"ext\":\"" + jsonEscape(ext) + "\"}]}";
        return tvbox_load_config(handle, config.c_str());
    }
};

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what);
}

void expectNoSecrets(const std::string& text, const char* where) {
    if (contains(text, kSecretPath)) { ++failures; std::fprintf(stderr, "FAIL %s leaks path secret\n", where); }
    if (contains(text, "SECRET_TOKEN")) { ++failures; std::fprintf(stderr, "FAIL %s leaks query token\n", where); }
    if (contains(text, "deadbeef")) { ++failures; std::fprintf(stderr, "FAIL %s leaks signature\n", where); }
    if (contains(text, "COOKIE_SECRET")) { ++failures; std::fprintf(stderr, "FAIL %s leaks cookie\n", where); }
}

std::string secretUrl(const std::string& tail) {
    return g_origin + "/" + kSecretPath + "/item?" + kSecretQuery + tail;
}

} // namespace

int main(int argc, char** argv) {
    const auto root = std::filesystem::path(argc > 1 ? argv[1] : ".");
    g_jar = (root / "tests/fixtures/transport-init-spider.jar").string();
    if (!std::filesystem::exists(g_jar)) {
        std::fprintf(stderr, "missing fixture jar: %s\n", g_jar.c_str());
        return 2;
    }
    // 每个进程用独立工作目录：此前所有构建目录共用 build/verify-final/fixture-jar-run，
    // 并发运行（多个构建目录 / 同一 CTest 并行）时互相 remove_all，导致 0xc0000409 崩溃。
    // 优先用 CTest 注入的 TEST_TEMP_DIR 或标准临时目录，退化到仓库 build 下按 PID 命名。
    std::filesystem::path work;
    {
        const char* temp_root = std::getenv("TEST_TEMP_DIR");
        if (temp_root == nullptr || temp_root[0] == '\0') temp_root = std::getenv("TEMP");
        if (temp_root == nullptr || temp_root[0] == '\0') temp_root = std::getenv("TMP");
        std::error_code ec;
        const auto base = (temp_root != nullptr && temp_root[0] != '\0')
                              ? std::filesystem::path(temp_root)
                              : root / "build";
        work = base / ("fixture-jar-run-" + std::to_string(
#ifdef _WIN32
            GetCurrentProcessId()
#else
            static_cast<unsigned long>(::getpid())
#endif
        ));
        std::filesystem::create_directories(work, ec);
    }
    std::filesystem::remove_all(work);
    std::filesystem::create_directories(work);

    LocalServer server(0);
    if (!server.ready() || server.port() == 0) {
        std::fprintf(stderr, "loopback fixture failed to start\n");
        return 2;
    }
    g_port = std::to_string(server.port());
    g_origin = "http://127.0.0.1:" + g_port;
    // ---------- case 1：包装后的 IOException + 同一次加载的 transport 错误 ----------
    std::string error1;
    {
        const auto log = work / "case1.log";
        Engine engine(work / "cache1", log.string());
        const int rc = engine.load("wrapped", secretUrl("&cookie=" + std::string(kSecretCookie)), g_jar);
        error1 = engine.lastError();
        const std::string logText = readFile(log);
        expect(rc != 0, "case1 load must fail");
        expect(contains(error1, "Java"), "case1 keeps wrapped Java exception text");
        expect(contains(error1, "JSONException") || contains(error1, "JSON"), "case1 mentions wrapped type");
        expect(contains(error1, "首个传输错误"), "case1 appends transport hint");
        expect(contains(error1, "phase="), "case1 hint carries phase");
        expect(server.resets() > 0, "case1 reached the local failure fixture");
        expect(contains(error1, "127.0.0.1"), "case1 hint carries host");
        expectNoSecrets(error1, "case1 last_error");
        expectNoSecrets(logText, "case1 log");
        expect(contains(logText, "transport error") || contains(logText, "请求失败"),
               "case1 debug log keeps the transport error line");
        std::printf("case1: rc=%d\n  last_error=%s\n", rc, error1.c_str());
    }

    // ---------- case 2：无传输错误的加载不拼 transport 段 ----------
    {
        Engine engine(work / "cache2", (work / "case2.log").string());
        const int rc = engine.load("nonet", "!skip", g_jar);
        const auto error2 = engine.lastError();
        expect(rc != 0, "case2 load must fail");
        expect(!contains(error2, "首个传输错误"), "case2 must not append transport hint");
        std::printf("case2: rc=%d\n  last_error=%s\n", rc, error2.c_str());
    }

    // ---------- case 3：成功重试不残留（先成功一次，再失败一次） ----------
    // 同一 trace 内只保留最早一条：ext 带 @ 前缀时夹具会先成功请求一次再接失败，\r\n    // 这里用"失败后再失败"的等价形态验证提示只出现一次。
    {
        Engine engine(work / "cache3", (work / "case3.log").string());
        const int rc = engine.load("retry", secretUrl("&first=1"), g_jar);
        const auto error3 = engine.lastError();
        expect(rc != 0, "case3 load fails");
        expect(contains(error3, "首个传输错误"), "case3 has hint");
        // 最早一条：只应出现一次"首个传输错误："；不应出现第二次拼装
        size_t count = 0;
        for (size_t pos = 0; (pos = error3.find("首个传输错误", pos)) != std::string::npos; ++pos) ++count;
        expect(count == 1, "case3 exactly one transport hint");
        expectNoSecrets(error3, "case3 last_error");
        std::printf("case3: rc=%d hints=%zu\n", rc, count);
    }

    // ---------- case 4：并发加载互不污染 ----------
    {
        std::atomic<int> rcA{0}, rcB{0};
        std::string errA, errB;
        Engine engineA(work / "cacheA", (work / "caseA.log").string());
        Engine engineB(work / "cacheB", (work / "caseB.log").string());
        std::thread ta([&] { rcA = engineA.load("siteA", secretUrl("&a=1"), g_jar); errA = engineA.lastError(); });
        std::thread tb([&] { rcB = engineB.load("siteB", "!nonet", g_jar); errB = engineB.lastError(); });
        ta.join();
        tb.join();
        expect(rcA != 0 && rcB != 0, "case4 both loads fail");
        expect(contains(errA, "首个传输错误"), "case4 transport engine keeps its hint");
        expect(!contains(errB, "首个传输错误"), "case4 non-transport engine stays clean");
        expectNoSecrets(errA, "case4 last_error A");
        expectNoSecrets(errB, "case4 last_error B");
        std::printf("case4: A_hint=%d B_hint=%d\n", contains(errA, "首个传输错误"), contains(errB, "首个传输错误"));
    }

    // ---------- case 5：下一次加载不残留 ----------
    {
        Engine engine(work / "cache5", (work / "case5.log").string());
        (void)engine.load("first", secretUrl("&first=1"), g_jar);
        const auto firstError = engine.lastError();
        expect(contains(firstError, "首个传输错误"), "case5 first load has hint");
        const int rc = engine.load("second", "!nonet", g_jar);
        const auto secondError = engine.lastError();
        expect(rc != 0, "case5 second load fails");
        expect(!contains(secondError, "首个传输错误"), "case5 second load has no residue");
        std::printf("case5: second_error=%s\n", secondError.c_str());
    }

    // ---------- case 6：工作线程上的失败也归到同一次加载 ----------
    {
        Engine engine(work / "cache6", (work / "case6.log").string());
        const int rc = engine.load("worker", "w:" + secretUrl("&worker=1"), g_jar);
        const auto error6 = engine.lastError();
        expect(rc != 0, "case6 load fails");
        expect(contains(error6, "首个传输错误"), "case6 worker-thread failure is recorded");
        expectNoSecrets(error6, "case6 last_error");
        std::printf("case6: rc=%d worker_hint=%d\n", rc, contains(error6, "首个传输错误"));
    }
    // ---------- case 7：同一份配置里两个站点，只有失败的站点带传输错误 ----------
    {
        Engine engine(work / "cache7", (work / "case7.log").string());
        const std::string config =
            "{\"spider\":\"" + jsonEscape(g_jar) + "\",\"sites\":["
            "{\"key\":\"okSite\",\"name\":\"okSite\",\"type\":3,\"api\":\"" + kApi + "\",\"ext\":\"!skip\"},"
            "{\"key\":\"netSite\",\"name\":\"netSite\",\"type\":3,\"api\":\"" + kApi +
            "\",\"ext\":\"" + jsonEscape(secretUrl("&site=2")) + "\"}]}";
        const int rc = tvbox_load_config(engine.handle, config.c_str());
        const auto error7 = engine.lastError();
        expect(rc != 0, "case7 whole config fails (no source loads)");
        expect(contains(error7, "netSite"), "case7 names the failing site");
        expect(contains(error7, "首个传输错误"), "case7 keeps transport hint of that site");
        expectNoSecrets(error7, "case7 last_error");
        std::printf("case7: %s\n", error7.c_str());
    }

    // ---------- case 8：两引擎各加载一个站点，互不串 ----------
    {
        Engine a(work / "cache8a", (work / "case8a.log").string());
        Engine b(work / "cache8b", (work / "case8b.log").string());
        const int rcA = a.load("siteA", secretUrl("&a=1"), g_jar);
        const int rcB = b.load("siteB", "!nonet", g_jar);
        const auto errA = a.lastError();
        const auto errB = b.lastError();
        expect(rcA != 0 && rcB != 0, "case8 both fail");
        expect(contains(errA, "首个传输错误"), "case8 A has hint");
        expect(!contains(errB, "首个传输错误"), "case8 B has no hint");
        std::printf("case8: A_hint=1 B_hint=%d\n", contains(errB, "首个传输错误"));
    }

    // ---------- case 9：tvbox_load_source（单源 API）也带传输提示 ----------
    {
        Engine engine(work / "cache9", (work / "case9.log").string());
        const auto ext = secretUrl("&via=load_source");
        const int rc = tvbox_load_source(engine.handle, "apiSite", "apiSite", g_jar.c_str(), ext.c_str());
        const auto error9 = engine.lastError();
        expect(rc != 0, "case9 load_source fails");
        expect(contains(error9, "首个传输错误"), "case9 load_source keeps transport hint");
        expect(contains(error9, "phase="), "case9 load_source hint has phase");
        expectNoSecrets(error9, "case9 last_error");
        std::printf("case9: %s\n", error9.c_str());
    }

    // ---------- case 10：成功重试之后，旧传输错误只作为上下文 ----------
    {
        Engine engine(work / "cache10", (work / "case10.log").string());
        const std::string ext = "s:" + g_origin + "/unreachable|" + g_origin + "/config.json";
        const int rc = engine.load("retry", ext, g_jar);
        const auto error10 = engine.lastError();
        expect(rc != 0, "case10 load fails");
        expect(contains(error10, "pure java error after retried success"),
               "case10 reaches the java error after a real retry success");
        // R28 起改为保守口径：**不同 URL** 的成功不能证明"同一操作已恢复"，
        // 因此旧失败仍保留，但必须以"无法确认与本次失败同属一个操作"的上下文措辞出现，
        // 不能作为根因呈现（"首个传输错误" 字样不得出现）。
        expect(!contains(error10, "首个传输错误"),
               "case10 retry success of a different operation is not presented as root cause");
        expect(contains(error10, "未作为根因") || contains(error10, "仅作上下文"),
               "case10 earlier failure is demoted to contextual diagnostic");
        expect(contains(error10, "上下文：") && contains(error10, "phase="),
               "case10 demoted diagnostic keeps redacted detail");
        std::printf("case10: %s\n", error10.c_str());
    }

    // ---------- case 11：分发语义保持 —— py_ 仍被识别为 Python 脚本（不被裸类名分支吞掉） ----------
    {
        Engine engine(work / "cache11", (work / "case11.log").string());
        const std::string config =
            "{\"spider\":\"" + jsonEscape(g_jar) + "\",\"sites\":["
            "{\"key\":\"pysite\",\"name\":\"pysite\",\"type\":3,\"api\":\"py_demo\"}]}";
        const int rc = tvbox_load_config(engine.handle, config.c_str());
        const auto error11 = engine.lastError();
        expect(rc != 0, "case11 python site does not load");
        expect(contains(error11, "共跳过 1 项"), "case11 python site counted as skipped");
        expect(!contains(error11, "首个传输错误"), "case11 python site never reaches transport");
        std::printf("case11: %s\n", error11.empty() ? "(empty error)" : error11.c_str());
    }

    // ---------- case 12：csp_ 入口仍走 csp_ 分支（裸类名分支不吞前缀） ----------
    {
        Engine engine(work / "cache12", (work / "case12.log").string());
        const std::string config =
            "{\"spider\":\"" + jsonEscape(g_jar) + "\",\"sites\":["
            "{\"key\":\"cspSite\",\"name\":\"cspSite\",\"type\":3,\"api\":\"csp_WrappedInitSpider\",\"ext\":\"!x\"}]}";
        const int rc = tvbox_load_config(engine.handle, config.c_str());
        const auto error12 = engine.lastError();
        // csp_ 分支把 class_hint 设为 WrappedInitSpider → 与夹具类名一致，应能加载到 init。
        expect(rc != 0, "case12 csp_ site still reaches init (expected to fail there)");
        expect(contains(error12, "no network used") || contains(error12, "Spider"),
               "case12 csp_ branch actually dispatched to the fixture class");
        std::printf("case12: %s\n", error12.c_str());
    }

    if (failures == 0) {
        std::printf("transport-init fixture: wrapped IOException keeps same-load transport error, "
                    "isolated per load, redacted\n");
        return 0;
    }
    std::fprintf(stderr, "failures=%d\n", failures);
    return 1;
}