package com.github.catvod.spider;

import android.content.Context;

public final class MultiDexSpider extends MultiDexBase<String> {
    @Metadata("token")
    public static String token = "secondary";
    @Metadata(value = "label", aliases = {"alias"})
    @BuildMetadata
    public String label = "child";

    public static String currentToken() { return token; }

    @Override
    public void init(Context context, String ext) {
        super.init(context, ext);
        token = ext;
    }

    @Override
    @Metadata("render")
    public String render() {
        return super.render() + ":" + label + ":" + token;
    }
}

final class MultiDexFailure extends MultiDexProblem {
    MultiDexFailure() { super(); }
}
