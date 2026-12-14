package com.github.catvod.spider;

import android.content.Context;
import com.github.catvod.crawler.Spider;

public final class GuardProbe extends Spider {
    private static int constructed;
    private final int serial = ++constructed;
    private final boolean recursiveCallReturnedNull =
        DexNative.getSpider(null, getClass().getName()) == null;
    private String ext;

    @Override
    public void init(Context context, String value) {
        ext = value;
    }

    @Override
    public String homeContent(boolean filter) {
        return ext + "|" + serial + "|" + (recursiveCallReturnedNull ? "true" : "false");
    }
}

class GuardFailure {
    public GuardFailure() {
        throw new IllegalStateException("probe constructor failure");
    }
}
