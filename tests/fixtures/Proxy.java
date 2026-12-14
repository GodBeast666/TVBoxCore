package com.github.catvod.spider;

import java.io.ByteArrayInputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.util.Map;

public final class Proxy {
    private static boolean ready;

    public static void prepare() {
        ready = true;
    }

    public static Object[] proxy(Map<String, String> params) throws IOException {
        if (!ready || !"part/a+b".equals(params.get("segment"))) return null;
        String upstream = params.get("upstream");
        if (upstream != null) {
            try {
                InputStream body = new URL(upstream).openStream();
                if (body.read() != 255) throw new IllegalStateException("unsigned stream byte");
                return new Object[] {206, "video/mp4", body};
            } catch (FileNotFoundException e) {
                return new Object[] {404, null, null};
            } catch (IOException e) {
                return new Object[] {502, null, null};
            }
        }
        if ("empty".equals(params.get("kind"))) return new Object[] {204, null, null};
        byte[] bytes = new byte[] {11, 65, 0, (byte) 255, (byte) 128, 66, 22};
        ByteArrayInputStream body = new ByteArrayInputStream(bytes, 1, 5);
        if (body.read() != 65) throw new IllegalStateException("slice cursor");
        return new Object[] {206, "video/mp4", body};
    }
}
