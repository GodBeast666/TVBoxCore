package com.github.catvod.spider;

import android.content.Context;
import android.util.Base64;
import java.io.IOException;
import java.lang.reflect.Array;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import okhttp3.FormBody;
import okhttp3.MediaType;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.RequestBody;
import org.json.JSONArray;
import org.json.JSONObject;

public final class HttpPostSpider {
    private String url;

    public void init(Context context, String url) {
        this.url = url;
    }

    public String homeContent(boolean filter) throws IOException {
        Map<String, String> fields = new LinkedHashMap<>();
        fields.put("query", "\u4e2d\u6587+&");
        fields.put("encoding", "UTF-8");
        StringBuilder json = new StringBuilder("{");
        for (Map.Entry<String, String> field : fields.entrySet()) {
            if (json.length() > 1) json.append(',');
            json.append(JSONObject.quote(field.getKey())).append(':').append(JSONObject.quote(field.getValue()));
        }
        RequestBody body = RequestBody.create(MediaType.parse("application/json"), json.append('}').toString());
        return send(body, "deflate");
    }

    public String categoryContent(String id, String page, boolean filter,
                                  HashMap<String, String> extend) throws IOException {
        RequestBody body = new FormBody.Builder()
            .add("q", "\u4e2d\u6587 +&*~")
            .addEncoded("q", "x+y%2B")
            .add("empty", "")
            .build();
        return send(body, "identity");
    }

    public String detailContent(List<String> ids) throws IOException {
        byte[][] rows = (byte[][]) Array.newInstance(byte.class, 2, 3);
        rows[1][1] = (byte) 0xff;
        byte[] copy = rows[1].clone();
        rows[1][1] = 0;
        copy = Base64.decode(Base64.encodeToString(copy, Base64.NO_WRAP), Base64.DEFAULT);
        return send(RequestBody.create(MediaType.parse("application/octet-stream"), copy), null);
    }

    public String searchContent(String key, boolean quick) throws Exception {
        byte[] bytes = {(byte) 0xe4, (byte) 0xb8, (byte) 0xad, Byte.decode("-0x01").byteValue()};
        byte[] keyBytes = new byte[16];
        SecretKeySpec secret = new SecretKeySpec(keyBytes, "AES");
        IvParameterSpec iv = new IvParameterSpec(new byte[16]);
        Cipher cipher = Cipher.getInstance("AES/CBC/PKCS5Padding");
        cipher.init(Cipher.ENCRYPT_MODE, secret, iv);
        byte[] ciphertext = cipher.doFinal(bytes);
        cipher.init(Cipher.DECRYPT_MODE, secret, iv);
        byte[] plaintext = cipher.doFinal(ciphertext);
        byte[] framedCiphertext = new byte[ciphertext.length + 2];
        System.arraycopy(ciphertext, 0, framedCiphertext, 1, ciphertext.length);
        byte[] slicedPlaintext = cipher.doFinal(framedCiphertext, 1, ciphertext.length);
        URI urlWithPort = new URI("https://test%20name+suffix@example.invalid:8443/");
        URI defaultPort = new URI("https://example.invalid/");
        JSONObject result = new JSONObject();
        result.put("utf8", new String(plaintext, "UTF-8"));
        result.put("slicedUtf8", new String(slicedPlaintext, "UTF-8"));
        result.put("latin1", new String(plaintext, StandardCharsets.ISO_8859_1));
        result.put("encrypted", Base64.encodeToString(ciphertext, Base64.NO_WRAP));
        result.put("port", urlWithPort.getPort());
        result.put("defaultPort", defaultPort.getPort());
        result.put("userInfo", urlWithPort.getUserInfo());
        result.put("rawUserInfo", urlWithPort.getRawUserInfo());
        result.put("absentUserInfo", defaultPort.getUserInfo() == null);
        result.put("parsedArray", new JSONArray("[1,2]").length());
        return result.toString();
    }

    private String send(RequestBody body, String encoding) throws IOException {
        Request.Builder request = new Request.Builder().url(url).addHeader("X-Probe", "spider").post(body);
        if (encoding != null) request.header("aCcEpT-EnCoDiNg", encoding);
        return new OkHttpClient.Builder().build().newCall(request.build()).execute().body().string();
    }
}
