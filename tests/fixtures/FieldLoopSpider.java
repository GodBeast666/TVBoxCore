package com.github.catvod.spider;

import android.content.Context;

// Local channel-load workload with inherited fields, nested calls and a fixed result.
class PageTotals {
    int total;
}

public final class FieldLoopSpider extends PageTotals {
    private int page;
    private int searches;

    private String mode;
    private int homeCalls;

    public void init(Context context, String ext) { mode = ext; }

    private void add(int index) {
        page = (index + page) & 511;
        total += page;
    }

    public String homeContent(boolean filter) {
        if ("recoverHome".equals(mode) || "classesOnly".equals(mode)) {
            ++homeCalls;
            String classes = "{\"class\":[{\"type_id\":\"1\",\"type_name\":\"Movie\"}],\"calls\":" + homeCalls;
            if ("classesOnly".equals(mode)) return classes + "}";
            return classes + (homeCalls == 1 ? ",\"list\":[]}" : ",\"list\":[{\"vod_id\":\"recovered\"}]}");
        }
        page = 0;
        total = 0;
        for (int i = 0; i < 65536; ++i) add(i);
        return "{\"list\":[{\"vod_id\":\"" + total + "\",\"vod_name\":\"total\"}]}";
    }

    public String searchContent(String word, boolean quick, String page) {
        ++searches;
        if (word.equals("empty")) return "{\"list\":[],\"count\":" + searches + "}";
        if (word.equals("error")) return "{\"error\":true,\"list\":[{\"vod_id\":\"x\"}],\"count\":" + searches + "}";
        return "{\"list\":[{\"vod_id\":\"" + searches + "\"}],\"count\":" + searches + "}";
    }
}
