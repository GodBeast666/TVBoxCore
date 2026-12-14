package com.github.catvod.spider;

import android.content.Context;
import com.github.catvod.crawler.SpiderApi;
import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.AbstractCollection;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.TreeMap;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorCompletionService;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.logging.Level;
import java.util.logging.Logger;
import java.util.zip.GZIPOutputStream;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import org.json.JSONArray;
import org.json.JSONObject;

public final class ContractSpider {
    private String ext;
    private SpiderApi api;
    private String apiInitExt;
    private int apiInitCount;

    public void init(Context context) { ext = "wrong overload"; }

    public void init(Context context, String value) {
        if ("fail".equals(value)) throw new IllegalStateException("fixture init failure");
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        bytes.write('c');
        byte[] prefix = bytes.toByteArray();
        prefix[0] = (byte) ('a' + "abc".indexOf(prefix[0]));
        ext = new String(prefix) + value.substring(1);
    }

    public String homeContent(boolean filter) { return pack(ext, filter ? "true" : "false"); }

    public void initApi(SpiderApi host) {
        api = host;
        apiInitExt = ext;
        apiInitCount++;
        if ("configApiFail".equals(ext)) throw new IllegalStateException("fixture optional hook failure");
    }

    public String homeVideoContent() {
        return "{\"list\":[{\"vod_id\":\"" + ext + "\",\"vod_name\":\"Fixture\"}]}";
    }

    public String liveContent(String url) {
        if ("executor".equals(url)) return executorContract();
        if ("namedThreads".equals(url)) {
            final AtomicInteger calls = new AtomicInteger();
            Runnable target = new Runnable() {
                public void run() { calls.incrementAndGet(); }
            };
            new Thread(target, "first").run();
            new Thread(null, target, "second").run();
            new Thread(null, target, "third", 1L << 34).run();
            return Integer.toString(calls.get());
        }
        if ("calendarLogger".equals(url)) {
            java.util.Calendar calendar = java.util.Calendar.getInstance();
            calendar.set(2020, 0, 2, 3, 4, 5);
            calendar.set(java.util.Calendar.MILLISECOND, 321);
            Logger logger = Logger.getLogger("fixture");
            return calendar.get(java.util.Calendar.YEAR) + ":" +
                   calendar.get(java.util.Calendar.MONTH) + ":" +
                   calendar.get(java.util.Calendar.DAY_OF_MONTH) + ":" +
                   calendar.get(java.util.Calendar.HOUR_OF_DAY) + ":" +
                   calendar.get(java.util.Calendar.MINUTE) + ":" +
                   calendar.get(java.util.Calendar.SECOND) + ":" +
                   calendar.getTime().getTime() % 1000 + ":" + logger.getName() + ":" +
                   logger.isLoggable(Level.INFO);
        }
        if ("retainAll".equals(url)) {
            ArrayList<String> values = new ArrayList<>(Arrays.asList("a", "b", "c"));
            boolean changed = values.retainAll(Arrays.asList("b", "c"));
            return changed + ":" + values.size() + ":" + values.get(0) + ":" + values.get(1);
        }
        if ("hashSet".equals(url)) {
            AbstractCollection<String> values = new HashSet<>(Arrays.asList("a", "b", "a"));
            boolean retained = values.retainAll(Arrays.asList("b", "c"));
            boolean added = values.addAll(new HashSet<>(Arrays.asList("b", "c")));
            return retained + ":" + added + ":" + values.toArray(new String[0]).length + ":" +
                   values.contains("a") + ":" + values.contains("b") + ":" + values.contains("c");
        }
        if ("requestValueTypes".equals(url)) {
            HashMap<String, Object> arguments = new HashMap<>();
            arguments.put("page", 1);
            arguments.put("offset", 0);
            arguments.put("filters", Arrays.asList("tv", "film"));
            arguments.put("absent", null);
            JSONObject data = new JSONObject(arguments);
            TreeMap<String, Object> sorted = new TreeMap<>(arguments);
            Object jsonNull = JSONObject.NULL;
            JSONObject withNull = new JSONObject().put("present", jsonNull);
            return String.format("%02x:%o:%x:%x", (byte) -1, (byte) -1, -1, -1L) + ":" +
                   data.optInt("page") + ":" + data.optJSONArray("filters").optString(1) + ":" +
                   data.has("absent") + ":" + data.optInt("offset", -1) + ":" +
                   sorted.keySet().iterator().next() + ":" + sorted.size() + ":" +
                   String.valueOf((Object) Integer.valueOf(0)) + ":" +
                   String.valueOf((Object) data.optJSONArray("filters")) + ":" +
                   jsonNull.equals(null) + ":" + (withNull.opt("present") == jsonNull);
        }
        if (url.startsWith("file:")) {
            try {
                BufferedReader reader = new BufferedReader(
                    new InputStreamReader(new FileInputStream(url.substring(5)), "UTF-8"));
                String first = reader.readLine();
                String second = reader.readLine();
                String third = reader.readLine();
                reader.close();
                return first + "|" + second + "|" + (third == null);
            } catch (Exception error) {
                throw new IllegalStateException(error);
            }
        }
        if ("gzip".equals(url)) {
            try {
                ByteArrayOutputStream destination = new ByteArrayOutputStream();
                OutputStream gzip = new GZIPOutputStream(destination);
                gzip.write(new byte[]{0, (byte) 255});
                gzip.write(new byte[]{9, 2, 3, 8}, 1, 2);
                gzip.close();
                byte[] result = destination.toByteArray();
                byte[] sha = MessageDigest.getInstance("SHA-256").digest(result);
                return result.length + ":" + result[0] + ":" + result[1] + ":" + sha[0] + ":" + sha[31];
            } catch (Exception error) {
                throw new IllegalStateException(error);
            }
        }
        if ("aes".equals(url)) {
            try {
                byte[] keyMaterial = new byte[18];
                keyMaterial[1] = 3;
                byte[] ivMaterial = new byte[18];
                ivMaterial[2] = 7;
                SecretKeySpec key = new SecretKeySpec(keyMaterial, 1, 16, "AES");
                IvParameterSpec iv = new IvParameterSpec(ivMaterial, 2, 16);
                Cipher cipher = Cipher.getInstance("AES/CBC/NoPadding");
                byte[] input = new byte[16];
                input[0] = (byte) 255;
                cipher.init(Cipher.ENCRYPT_MODE, key, iv);
                byte[] encrypted = cipher.doFinal(input);
                cipher.init(Cipher.DECRYPT_MODE, key, iv);
                byte[] decrypted = cipher.doFinal(encrypted);
                byte[] random = new byte[32];
                new SecureRandom().nextBytes(random);
                boolean any = false;
                for (byte value : random) any |= value != 0;
                return encrypted.length + ":" + encrypted[0] + ":" + decrypted[0] + ":" +
                       key.getEncoded()[0] + ":" + iv.getIV()[0] + ":" + any;
            } catch (Exception error) {
                throw new IllegalStateException(error);
            }
        }
        if ("jsonDigit".equals(url)) {
            try {
                JSONObject json = new JSONObject("{\"data\":{\"id\":73},\"text\":\"ok\",\"n\":73}");
                return ((JSONObject) json.opt("data")).optInt("id") + ":" + (String) json.opt("text") + ":" +
                       ((Integer) json.opt("n")).intValue() + ":" + (json.opt("missing") == null) + ":" +
                       Character.digit('f', 16) + ":" + Character.digit('\u0667', 10) + ":" +
                       Character.digit('\uff26', 16) + ":" + Character.digit('G', 16);
            } catch (Exception error) {
                throw new IllegalStateException(error);
            }
        }
        if ("typedChar".equals(url)) {
            char[] units = "\u4e2d\ud83d\ude42".toCharArray();
            HashMap<Object, Integer> map = new HashMap<>();
            map.put(Character.valueOf(units[0]), 73);
            map.put(String.valueOf(units[0]), 19);
            int characterKeys = 0;
            for (Object key : map.keySet()) if (key instanceof Character) characterKeys++;
            return units.length + ":" + (int) units[1] + ":" + (int) units[2] + ":" +
                   map.get(Character.valueOf('\u4e2d')) + ":" + map.get("\u4e2d") + ":" + characterKeys;
        }
        if ("jsonPrefix".equals(url)) {
            try {
                JSONObject object = new JSONObject("{\"id\":73}, value: {} }");
                JSONArray array = new JSONArray("[19] trailing");
                boolean rejected = false;
                try {
                    new JSONObject("{\"id\":");
                } catch (org.json.JSONException expected) {
                    rejected = true;
                }
                return object.optInt("id") + ":" + array.length() + ":" + rejected;
            } catch (Exception error) {
                throw new IllegalStateException(error);
            }
        }
        if ("digest".equals(url)) {
            try {
                MessageDigest sha = MessageDigest.getInstance("SHA-256");
                byte[] input = {0, (byte) 255, 1};
                sha.update(input);
                byte[] first = sha.digest();
                byte[] second = sha.digest(input);
                return first.length + ":" + first[0] + ":" + first[31] + ":" +
                       second[0] + ":" + second[31];
            } catch (NoSuchAlgorithmException e) {
                throw new IllegalStateException(e);
            }
        }
        if ("regex".equals(url)) {
            String id = "/detail?ids=123&unused=yes".replaceAll(".*ids=(\\d+).*", "$1");
            return id + ":" + id.matches("\\d+") + ":" + "x123".matches("\\d+") + ":" +
                   "a1b2".replaceFirst("(\\d)", "[$1]") + ":" + "abc".replace(".", "X") + ":" +
                   "a".replaceAll("(a)", "\\$$0$12");
        }
        if ("sort".equals(url)) {
            List<String> values = new ArrayList<>();
            values.add("later");
            values.add("a-first");
            values.add("a-second");
            Collections.sort(values, new java.util.Comparator<String>() {
                @Override public int compare(String left, String right) {
                    return left.charAt(0) - right.charAt(0);
                }
            });
            return values.get(0) + ":" + values.get(1) + ":" + values.get(2);
        }
        if ("api".equals(url)) {
            if (api == null) return "api missing";
            api.log("fixture debug message");
            return apiInitExt + ":" + apiInitCount + "|" + api.getAddress(true) + "|" +
                   api.getAddress(false) + "|" + api.getPort() + "|" + api.getScreenOrientation() + "|" +
                   api.webParse("https://fixture.invalid/a?x=+/?", "prefix:") + "|" +
                   api.webParse("?", null) + "|" + api.webParse("~~~???", "") + "|" +
                   api.webParse(null, "prefix:") + api.webParse("", "prefix:");
        }
        if ("fail".equals(url)) throw new IllegalStateException("fixture live failure");
        if ("null".equals(url)) return null;
        if ("".equals(url)) return "";
        return "#EXTM3U\r\n#EXTINF:-1,Fixture\r\n" + url + "\r\n";
    }

    public String categoryContent(String tid, String page, boolean filter,
                                  HashMap<String, String> extend) {
        if ("extendContract".equals(tid)) {
            return tid + "|" + extend.get("scalar") + ":" + extend.get("enabled") + ":" +
                   extend.get("items") + ":" + extend.get("object") + ":" +
                   (extend.get("nothing") == null ? "missing" : "present");
        }
        return pack(tid, page + ":" + extend.get("year"));
    }

    public String detailContent(List<String> ids) { return pack(ids.get(0), ids.get(1)); }

    public String searchContent(String keyword, boolean quick) {
        return pack(keyword, "wrong overload");
    }

    public String searchContent(String keyword, boolean quick, String page) {
        return pack(keyword, quick ? page + ":quick" : page);
    }

    public String playerContent(String flag, String id, List<String> vipFlags) {
        String result = id + ":" + vipFlags.size();
        for (int i = 0; i < vipFlags.size(); ++i) {
            result += ":" + vipFlags.get(i);
        }
        return pack(flag, result);
    }

    private String executorContract() {
        ExecutorService executor = Executors.newFixedThreadPool(2);
        ExecutorCompletionService<String> completed = new ExecutorCompletionService<>(executor);
        AtomicInteger count = new AtomicInteger(1);
        try {
            Future<String> slow = completed.submit(new Callable<String>() {
                public String call() throws InterruptedException {
                    Thread.sleep(300);
                    return "slow";
                }
            });
            Future<String> fast = completed.submit(new Callable<String>() {
                public String call() { return "fast"; }
            });
            boolean completedFirst = completed.take() == fast && "fast".equals(fast.get());
            boolean completedSecond = completed.take() == slow && "slow".equals(slow.get());
            Future<String> failure = executor.submit(new Callable<String>() {
                public String call() { throw new IllegalStateException("fixture task failure"); }
            });
            boolean propagated = false;
            try {
                failure.get();
            } catch (ExecutionException error) {
                propagated = error.getCause() instanceof IllegalStateException;
            }
            Future<?> task = executor.submit(new Runnable() {
                public void run() { count.incrementAndGet(); }
            });
            executor.shutdown();
            boolean stopped = executor.awaitTermination(2, TimeUnit.SECONDS);
            // The caller already has its result while another accepted request is still blocked.
            ExecutorService trailing = Executors.newFixedThreadPool(1);
            try {
                trailing.submit(new Callable<String>() {
                    public String call() throws InterruptedException {
                        Thread.sleep(5500);
                        return "late";
                    }
                });
            } finally {
                trailing.shutdown();
            }
            return completedFirst + ":" + completedSecond + ":" + propagated + ":" + stopped + ":"
                + (task.get() == null) + ":" + count.get() + ":" + Collections.nCopies(3, null).size();
        } catch (Exception error) {
            return "executor failed: " + error;
        } finally {
            executor.shutdown();
        }
    }

    private String pack(String first, String second) {
        return "{\"first\":\"" + first + "\",\"second\":\"" + second + "\"}";
    }
}
