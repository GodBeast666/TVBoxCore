package com.github.catvod.spider;

import android.content.Context;
import java.util.Arrays;
import java.util.List;

class Init {
    static Object[] state;
    static List<Object> view;
    public static void init(Context context) {
        state = new Object[]{"clean", null};
        view = Arrays.asList(state);
        state[1] = view;
    }
}

public class HostSnapshotSpider {
    private String ext;
    public void init(Context context, String value) {
        if (!"clean".equals(Init.view.get(0)) || Init.state[1] != Init.view)
            throw new IllegalStateException("shared or broken host state");
        ext = value;
        Init.view.set(0, value);
    }
    public String searchContent(String keyword, boolean quick, String page) {
        return ext + "|" + Init.state[0];
    }
    public String homeContent(boolean filter) { return "{}"; }
}
