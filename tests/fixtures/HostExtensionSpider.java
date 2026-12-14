package com.github.catvod.spider;

import android.content.Context;
import com.github.catvod.crawler.Spider;
import com.github.catvod.crawler.SpiderApi;
import com.github.catvod.crawler.SpiderDebug;
import com.github.catvod.net.OkDns;
import java.io.ByteArrayInputStream;
import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.LinkedHashMap;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import okhttp3.Dns;
import okhttp3.HttpUrl;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;
import okhttp3.dnsoverhttps.DnsOverHttps;
import org.json.JSONObject;

public final class HostExtensionSpider extends Spider {
    private SpiderApi host;

    private static List<InetAddress> customAddresses(String name) throws UnknownHostException {
        if (name.equals("jar.invalid")) {
            return Arrays.asList(InetAddress.getByAddress(new byte[]{127, 0, 0, 2}),
                                 InetAddress.getByAddress(new byte[]{127, 0, 0, 1}));
        }
        if (name.equals("next.jar.invalid")) return Arrays.asList(InetAddress.getByName("127.0.0.1"));
        if (name.equals("empty.invalid")) return java.util.Collections.emptyList();
        throw new UnknownHostException("fixture lookup error");
    }

    private static final class CustomDns implements Dns {
        @Override public List<InetAddress> lookup(String name) throws UnknownHostException {
            return customAddresses(name);
        }
    }

    @Override public void init(Context context, String extend) {
        SpiderDebug.log("fixture");
        SpiderDebug.log(new IllegalStateException("fixture"));
        SpiderDebug.log("fixture", "%s", "fixture");
        if (!"fixture".equals(siteKey)) throw new IllegalStateException("siteKey was not bound before init");
    }

    @Override public void initApi(SpiderApi api) { host = api; }

    @Override public boolean manualVideoCheck() { return true; }

    @Override public boolean isVideoFormat(String url) {
        if ("fail".equals(url)) throw new IllegalArgumentException("fixture video check");
        return url.endsWith(".m3u8");
    }

    @Override public String action(String action) throws Exception {
        if (action.startsWith("jarDns:") || action.startsWith("lambdaDns:")) {
            int separator = action.indexOf(':');
            Dns dns = action.startsWith("jarDns:") ? new CustomDns() : HostExtensionSpider::customAddresses;
            try {
                return request(dns, action.substring(separator + 1));
            } catch (UnknownHostException error) {
                return "lookup:" + error.getMessage();
            }
        }
        if (action.startsWith("dohGet:") || action.startsWith("dohPost:") || action.startsWith("dohDual:")) {
            int separator = action.indexOf(':');
            Dns dns = new DnsOverHttps.Builder().client(new OkHttpClient.Builder().build())
                .url(HttpUrl.get(action.substring(separator + 1))).post(action.startsWith("dohPost:"))
                .includeIPv6(action.startsWith("dohDual:")).build();
            List<InetAddress> addresses = dns.lookup("example.com");
            int ipv4 = 0;
            int ipv6 = 0;
            for (InetAddress address : addresses) {
                if (address.getAddress().length == 4) ipv4++;
                if (address.getAddress().length == 16) ipv6++;
            }
            return ipv4 + ":" + ipv6;
        }
        if (action.startsWith("dohHttp:")) {
            Dns dns = new DnsOverHttps.Builder().client(new OkHttpClient.Builder().build())
                .url(HttpUrl.get(action.substring("dohHttp:".length()))).includeIPv6(false).build();
            return request(dns, "https://example.com/").contains("Example Domain") ? "ok" : "unexpected body";
        }
        if ("dnsMapping".equals(action)) {
            OkDns dns = new OkDns();
            dns.addAll(Arrays.asList("  example.invalid = 127.0.0.1", "*.deep.example.invalid=127.0.0.2",
                                     "one.deep.example.invalid=::1", "malformed"));
            String values = dns.lookup("TWO.DEEP.EXAMPLE.INVALID.").get(0).getHostAddress() + "/" +
                            dns.lookup("plain.example.invalid").get(0).getHostAddress() + "/" +
                            dns.lookup("one.deep.example.invalid").get(0).getAddress().length;
            dns.clear();
            return values + "/" + dns.lookup("127.0.0.1").get(0).getHostAddress();
        }
        if (action.startsWith("dnsRequest:")) {
            OkDns dns = (OkDns) safeDns();
            dns.addAll(Arrays.asList("first.invalid=127.0.0.1", "*.redirect.invalid=127.0.0.1",
                                     "127.0.0.1=127.0.0.2"));
            String target = action.substring("dnsRequest:".length());
            boolean mapped = !target.startsWith("system:");
            if (!mapped) target = target.substring("system:".length());
            return request(mapped ? dns : Dns.SYSTEM, target);
        }
        if ("dns".equals(action)) {
            InetAddress ipv4 = safeDns().lookup("127.0.0.1").get(0);
            InetAddress ipv6 = safeDns().lookup("::1").get(0);
            return ipv4.getHostAddress() + ":" + ipv4.getAddress().length + ":" + ipv6.getAddress().length;
        }
        if ("dnsError".equals(action)) {
            try {
                safeDns().lookup("");
            } catch (UnknownHostException expected) {
                return "unknown";
            }
        }
        if ("dialog".equals(action) || "dismiss".equals(action)) {
            JSONObject spec = new JSONObject("{\"title\":\"Fixture\",\"buttons\":[{\"id\":\"save\"}]}");
            if ("dismiss".equals(action)) return dialog(spec) == null ? "dismissed" : "unexpected";
            JSONObject result = dialog(spec, value -> {
                if ("again".equals(value.getJSONObject("values").getString("name"))) {
                    return new JSONObject("{\"message\":\"try again\",\"close\":false}");
                }
                return null;
            });
            return result.getJSONObject("values").getString("name");
        }
        if ("loader".equals(action)) {
            try {
                Class<?> base = getClass().getClassLoader().loadClass("com.github.catvod.crawler.Spider");
                return base == Spider.class ? "true" : "false";
            } catch (ClassNotFoundException e) {
                throw new IllegalStateException(e);
            }
        }
        if ("fail".equals(action)) throw new IllegalStateException("fixture action");
        if (action.isEmpty()) return null;
        return (host != null && host == SpiderApi.get()) ? action : "wrong API instance";
    }

    private static String request(Dns dns, String target) throws Exception {
        OkHttpClient client = new OkHttpClient.Builder().dns(dns).build();
        try (Response response = client.newCall(new Request.Builder().url(target).build()).execute()) {
            return response.body().string();
        }
    }

    @Override public String playerContent(String flag, String id, List<String> vipFlags) {
        Map<String, String> params = new LinkedHashMap<>();
        params.put("episode", id);
        return "{\"url\":\"" + proxyUrl(params, false) + "\"}";
    }

    @Override public Object[] proxy(Map<String, String> params) {
        if (params.containsKey("__tvbox_spider_proxy")) throw new IllegalStateException("routing key leaked");
        return new Object[]{200, "text/plain", new ByteArrayInputStream(params.get("episode").getBytes())};
    }
}
