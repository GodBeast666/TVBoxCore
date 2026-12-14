package com.github.catvod.spider;

import java.io.ByteArrayInputStream;
import java.util.List;
import java.util.Map;

public final class ProxySpider extends LocalProxySpider {
    @Override
    public String playerContent(String flag, String id, List<String> vip) {
        Proxy.prepare();
        if ("proxy-url".equals(flag)) {
            return "{\"url\":\"http://127.0.0.1:9978/proxy?do=fixture&segment=part%2Fa%2Bb\"}";
        }
        return "{}";
    }

    @Override
    public Object[] proxy(Map<String, String> params) {
        String mode = params.get("mode");
        if ("null".equals(mode) || mode == null) return null;
        if ("fail".equals(mode)) throw new IllegalStateException("fixture proxy failure");
        if ("invalid".equals(mode)) return new Object[] {"206"};
        return new Object[] {201, "application/test", new ByteArrayInputStream(new byte[] {111, 107})};
    }
}
