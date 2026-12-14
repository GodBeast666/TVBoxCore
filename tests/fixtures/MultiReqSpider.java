package com.github.catvod.spider;

import android.content.Context;
import com.github.catvod.crawler.SpiderApi;
import com.google.gson.JsonArray;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;

public final class MultiReqSpider {
    private SpiderApi api;

    public void init(Context context, String ext) {}
    public void initApi(SpiderApi host) { api = host; }

    public String homeContent(boolean filter) { return "{}"; }

    public String liveContent(String input) {
        if ("null".equals(input)) return api.multiReq(null);
        if (input.startsWith("[")) return api.multiReq(JsonParser.parseString(input).getAsJsonArray());
        JsonArray requests = new JsonArray();
        JsonObject request = new JsonObject();
        request.addProperty("url", input);
        requests.add(request);
        return api.multiReq(requests);
    }
}
