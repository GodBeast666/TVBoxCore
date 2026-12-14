package com.github.catvod.spider;

import com.github.catvod.crawler.Spider;
import java.io.ByteArrayInputStream;
import java.util.HashMap;
import java.util.Map;

public class LocalProxySpider extends Spider {
    @Override
    public String homeContent(boolean filter) {
        return "{}";
    }

    @Override
    public Object[] proxyLocal(Map<String, String> params) {
        Map<String, String> headers = new HashMap<>();
        headers.put("X-Probe", params.get("tag"));
        headers.put("Content-Range", "bytes 0-2/9");
        return new Object[] {206, "text/plain", new ByteArrayInputStream(new byte[] {97, 0, 98}), headers};
    }
}
