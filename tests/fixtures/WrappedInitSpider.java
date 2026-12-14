package com.github.catvod.spider;

import android.content.Context;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * 固定本地 fixture：JAR Spider 在 init 阶段制造一次真实 HTTP 传输失败，
 * 并把 IOException 包装成 org.json.JSONException（与 345/495 的 NetPan.init 同形）。
 *
 * ext 语义：
 *   "http..."  → 请求该地址；失败后抛 JSONException("fixture wrapped: ...")
 *   "w:http..." → 同上，但请求在新建的 Java 工作线程里发起
 *   "b:<ext>"  → 只做 csp_ 入口登记，不发起请求（真实订阅的 csp_ 写法）
  *   "s:<failUrl>|<okUrl>" → 先对 failUrl 制造一次真实失败，再对 okUrl 真成功一次，\r\n *                随后抛纯 IllegalArgumentException（验证"成功重试后不挂旧传输错误"）
 *   "@http..." → 先成功请求一次，再制造一次失败
 *   "!..."     → 完全不发请求，直接抛 JSONException（用于证明"无传输错误时不拼接"）
 */
public final class WrappedInitSpider {

    private static String read(String url) throws IOException {
        HttpURLConnection connection = (HttpURLConnection) new URL(url).openConnection();
        connection.setConnectTimeout(4000);
        connection.setReadTimeout(4000);
        connection.setUseCaches(false);
        final int code = connection.getResponseCode();
        if (code != 200) throw new IOException("HTTP " + code);
        final InputStream input = connection.getInputStream();
        try {
            final ByteArrayOutputStream out = new ByteArrayOutputStream();
            final byte[] chunk = new byte[1024];
            int read;
            while ((read = input.read(chunk)) > 0) out.write(chunk, 0, read);
            return new String(out.toByteArray(), "UTF-8");
        } finally {
            input.close();
        }
    }

    // init(Context, String)：运行时由引擎注入 android Context；夹具不触碰 Android 对象。
    public void init(Context context, String ext) {
        final String base = ext == null ? "" : ext;
        if (base.startsWith("!")) throw new org.json.JSONException("fixture: no network used");
        if (base.startsWith("w:")) {
            // 在工作线程里制造传输失败：验证"工作线程上的请求归到同一次加载"。
            final String target = base.substring(2);
            final java.util.concurrent.atomic.AtomicReference<IOException> failure =
                new java.util.concurrent.atomic.AtomicReference<IOException>();
            Thread worker = new Thread(new Runnable() {
                @Override
                public void run() {
                    try {
                        read(target);
                        failure.set(new IOException("fixture: unexpected success"));
                    } catch (IOException error) {
                        failure.set(new IOException("fixture worker: " + error.getMessage()));
                    }
                }
            });
            worker.start();
            try {
                worker.join(8000);
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
            }
            throw new org.json.JSONException("fixture wrapped: " + (failure.get() == null ? "no result" : failure.get().getMessage()));
        }
        if (base.startsWith("b:")) {
            // 真实订阅里的 csp_ 写法：暴露带前缀的类名，让引擎走 csp_<hint> 分支。
            return;
        }
        try {
            if (base.startsWith("s:")) {
                // "s:<失败URL>|<成功URL>"：先制造一次真实传输失败，再对可用的本地服务
                // 真成功重试一次，最后抛出**纯 Java** 错误。传输恢复后不应再挂旧的传输错误。
                final String[] parts = base.substring(2).split("\\|", 2);
                try {
                    read(parts[0]);
                } catch (IOException ignored) {
                    // 预期：早期传输失败
                }
                final String ok = read(parts[1]);
                throw new IllegalArgumentException("fixture: pure java error after retried success (" + ok.length() + ")");
            }
            if (base.startsWith("@")) {
                read(base.substring(1));                       // 一次成功请求
                throw new IOException("fixture: failure after success");
            }
            read(base);
            throw new IOException("fixture: unexpected success");
        } catch (IOException error) {
            throw new org.json.JSONException("fixture wrapped: " + error.getMessage());
        }
    }

    public String homeContent(boolean filter) {
        return "{}";
    }
}