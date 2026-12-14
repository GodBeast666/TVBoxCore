package com.github.catvod.spider;

import android.content.Context;
import java.io.IOException;
import okhttp3.Interceptor;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;

public final class InterceptorProbeSpider {
    private String endpoint;

    public void init(Context context, String ext) {
        endpoint = ext;
    }

    public String homeContent(boolean filter) throws IOException {
        OkHttpClient client = new OkHttpClient.Builder()
            .addInterceptor(new FirstInterceptor())
            .addInterceptor(new SecondInterceptor())
            .build();
        Request request = new Request.Builder().url(endpoint).get().build();
        Response response = client.newCall(request).execute();
        return response.body().string() + "|" + response.header("X-Intercepted-Response") +
            "|" + response.header("X-Backend");
    }

    private static final class FirstInterceptor implements Interceptor {
        @Override
        public Response intercept(Chain chain) throws IOException {
            Request request = chain.request().newBuilder()
                .header("X-First", "one")
                .build();
            Response response = chain.proceed(request);
            return response.newBuilder()
                .header("X-Intercepted-Response", "first")
                .build();
        }
    }

    private static final class SecondInterceptor implements Interceptor {
        @Override
        public Response intercept(Chain chain) throws IOException {
            Request request = chain.request().newBuilder()
                .addHeader("X-Second", "two")
                .build();
            return chain.proceed(request);
        }
    }
}
