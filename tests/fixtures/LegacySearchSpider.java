package com.github.catvod.spider;

import android.content.Context;

public final class LegacySearchSpider {
    public void init(Context context, String ext) {}

    public String homeContent(boolean filter) { return "{}"; }

    public String searchContent(String keyword, boolean quick) {
        return "{\"first\":\"" + keyword + "\",\"second\":\"legacy:" + quick + "\"}";
    }
}
