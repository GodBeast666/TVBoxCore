import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.Instrumentation;
import java.nio.charset.StandardCharsets;
import java.security.ProtectionDomain;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import jdk.internal.org.objectweb.asm.ClassReader;
import jdk.internal.org.objectweb.asm.ClassVisitor;
import jdk.internal.org.objectweb.asm.ClassWriter;
import jdk.internal.org.objectweb.asm.MethodVisitor;
import jdk.internal.org.objectweb.asm.Opcodes;
import okhttp3.Response;
import okhttp3.Interceptor;
import okio.Buffer;
import org.json.JSONArray;
import org.json.JSONObject;

public final class RegisterShape implements Opcodes {
    private static final String SPIDER_PACKAGE = "com/github/catvod/spider/";
    private static final String HTTP_CALL = "okhttp3/RealCall";
    private static final String HTTP_EXCHANGE = "okhttp3/internal/http/CallServerInterceptor";
    private static final Set<String> STAGES = Set.of("init", "G", "Zm", "homeContent", "homeVideoContent",
            "categoryContent", "searchContent", "detailContent", "playerContent");

    public static void premain(String targetClass, Instrumentation instrument) {
        final String target = targetClass == null ? "com/github/catvod/spider/AiDj" : targetClass.replace('.', '/');
        final String implementation = target.replaceFirst("(Guard|Amns)$", "");
        instrument.addTransformer(new ClassFileTransformer() {
            @Override
            public byte[] transform(ClassLoader loader, String owner, Class<?> cls,
                                    ProtectionDomain domain, byte[] bytes) {
                if (owner == null) return null;
                boolean spider = target.equals(owner) || implementation.equals(owner) ||
                        (target.endsWith("Guard") && owner.equals(SPIDER_PACKAGE + "BaseSpiderGuard"));
                boolean http = HTTP_CALL.equals(owner);
                boolean exchange = HTTP_EXCHANGE.equals(owner);
                if (!spider && !owner.startsWith(SPIDER_PACKAGE) && !http && !exchange) return null;
                var reader = new ClassReader(bytes);
                var writer = new ClassWriter(reader, ClassWriter.COMPUTE_MAXS);
                reader.accept(new ClassVisitor(ASM8, writer) {
                    @Override
                    public MethodVisitor visitMethod(int access, String name, String type,
                                                     String signature, String[] exceptions) {
                        var delegate = super.visitMethod(access, name, type, signature, exceptions);
                        boolean stage = spider && STAGES.contains(name);
                        boolean gzip = owner.equals("com/github/catvod/spider/AiDj") && name.equals("Zm") &&
                                type.equals("([B)[B") && (access & ACC_STATIC) != 0;
                        boolean response = http && name.equals("getResponseWithInterceptorChain") &&
                                type.equals("()Lokhttp3/Response;");
                        if (http && !response) return delegate;
                        boolean wire = exchange && name.equals("intercept") &&
                                type.equals("(Lokhttp3/Interceptor$Chain;)Lokhttp3/Response;");
                        if (exchange && !wire) return delegate;
                        return new MethodVisitor(ASM8, delegate) {
                            private boolean homeConditionSeen;
                            private void event(String label) {
                                visitLdcInsn(label);
                                super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "event", "(Ljava/lang/String;)V", false);
                            }

                            @Override
                            public void visitCode() {
                                super.visitCode();
                                if (stage) event("enter " + name + type);
                                if (wire) {
                                    visitVarInsn(ALOAD, 1);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "exchangeStart",
                                            "(Lokhttp3/Interceptor$Chain;)V", false);
                                }
                                if (gzip) {
                                    visitVarInsn(ALOAD, 0);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "trace", "([B)V", false);
                                }
                            }

                            @Override
                            public void visitInsn(int opcode) {
                                if (gzip && opcode == ARETURN) {
                                    visitInsn(DUP);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "compressed", "([B)V", false);
                                }
                                if (response && opcode == ARETURN) {
                                    visitInsn(DUP);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "response", "(Lokhttp3/Response;)V", false);
                                }
                                if (wire && opcode == ARETURN) {
                                    visitInsn(DUP);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "exchangeHeaders",
                                            "(Lokhttp3/Response;)V", false);
                                }
                                if (stage && (opcode == ARETURN || opcode == RETURN)) event("return " + name);
                                if (stage && opcode == ATHROW) event("throw " + name);
                                super.visitInsn(opcode);
                            }

                            @Override
                            public void visitMethodInsn(int opcode, String target, String method,
                                                        String descriptor, boolean iface) {
                                boolean crypto = target.equals("java/security/MessageDigest") || target.equals("javax/crypto/Cipher");
                                if (!http && crypto && method.equals("getInstance") &&
                                        descriptor.startsWith("(Ljava/lang/String;)")) {
                                    visitInsn(DUP);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "algorithm", "(Ljava/lang/String;)V", false);
                                }
                                super.visitMethodInsn(opcode, target, method, descriptor, iface);
                                if (spider && name.equals("homeContent") && !homeConditionSeen &&
                                        opcode == INVOKESTATIC && descriptor.equals("()Z")) {
                                    homeConditionSeen = true;
                                    visitInsn(DUP);
                                    visitLdcInsn(target + "." + method);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "condition", "(ZLjava/lang/String;)V", false);
                                }
                                if (!http && crypto && (method.equals("digest") || method.equals("doFinal")) && descriptor.endsWith(")[B")) {
                                    visitInsn(DUP);
                                    super.visitMethodInsn(INVOKESTATIC, "RegisterShape", "cryptoResult", "([B)V", false);
                                }
                            }
                        };
                    }
                }, 0);
                return writer.toByteArray();
            }
        });
    }

    public static void trace(byte[] bytes) {
        if (bytes == null || bytes.length == 0 || bytes[0] != '{' || bytes.length > 16384) return;
        try {
            var object = new JSONObject(new String(bytes, StandardCharsets.UTF_8));
            var fields = new ArrayList<String>();
            collect("", object, fields, 0);
            event("gzip input_bytes=" + bytes.length + " " + String.join(",", fields));
        } catch (Exception ignored) { }
    }

    public static void compressed(byte[] bytes) {
        if (bytes != null && bytes.length >= 10) {
            event("gzip output_bytes=" + bytes.length + " os=" + (bytes[9] & 255));
        }
    }

    public static void event(String message) {
        System.err.println("TVBOX_JVM_TRACE time_ms=" + System.currentTimeMillis() +
                " thread=" + Thread.currentThread().getId() + " " + message);
    }

    public static void condition(boolean result, String method) {
        event("home condition " + method + "=" + result);
    }

    public static void algorithm(String name) {
        if (name != null && name.matches("[a-zA-Z0-9/_.-]{1,60}")) event("crypto algorithm=" + name);
    }

    public static void cryptoResult(byte[] bytes) {
        if (bytes != null) event("crypto output_bytes=" + bytes.length);
    }

    public static void response(Response response) {
        if (response == null) return;
        try {
            var request = response.request();
            var body = request.body();
            String metadata = "http " + request.method() + " host=" + request.url().host() +
                    " path_sha256=" + new Buffer().writeUtf8(request.url().encodedPath()).sha256().hex() +
                    " status=" + response.code() + " protocol=" + response.protocol() +
                    " request_bytes=" + (body == null ? 0 : body.contentLength()) +
                    " response_cookie_count=" + response.headers("Set-Cookie").size();
            if (body != null && body.getClass().getEnclosingClass() == okhttp3.RequestBody.class &&
                    body.contentLength() >= 0 && body.contentLength() <= 65536) {
                Buffer buffer = new Buffer();
                body.writeTo(buffer);
                metadata += " request_sha256=" + buffer.sha256().hex();
            }
            List<String> queryNames = new ArrayList<>();
            for (String name : request.url().queryParameterNames()) {
                if (name.matches("[A-Za-z0-9_-]{1,40}")) queryNames.add(name);
                if (queryNames.size() == 40) break;
            }
            metadata += " query_names=" + String.join(",", queryNames);
            var responseType = response.body() == null ? null : response.body().contentType();
            if (responseType != null && responseType.subtype().contains("json")) {
                String content = response.peekBody(131072).string();
                metadata += " response_sample_chars=" + content.length();
                try {
                    List<String> fields = new ArrayList<>();
                    var document = new JSONObject(content);
                    collect("", document, fields, 0);
                    for (String key : List.of("success", "status")) {
                        if (document.opt(key) instanceof Boolean flag) metadata += " json_" + key + "=" + flag;
                    }
                    if (document.opt("code") instanceof Number code) metadata += " json_code=" + code.intValue();
                    metadata += " response_fields=" + String.join(",", fields);
                } catch (org.json.JSONException ignored) { }
            }
            if (request.url().encodedPath().endsWith("/device_register/")) {
                JSONObject value = new JSONObject(response.peekBody(8192).string());
                metadata += " registration device_id_nonzero=" + (value.optLong("device_id") != 0) +
                        " install_id_nonzero=" + (value.optLong("install_id") != 0);
            }
            event(metadata);
        } catch (Exception ignored) { }
    }

    public static void exchangeStart(Interceptor.Chain chain) {
        var request = chain.request();
        var names = new ArrayList<String>();
        for (String name : request.url().queryParameterNames()) {
            if (name.matches("[A-Za-z0-9_-]{1,40}")) names.add(name);
            if (names.size() == 40) break;
        }
        event("exchange start " + request.method() + " host=" + request.url().host() +
                " query_names=" + String.join(",", names));
    }

    public static void exchangeHeaders(Response response) {
        event("exchange headers host=" + response.request().url().host() + " status=" + response.code());
    }

    private static void collect(String prefix, JSONObject object, List<String> fields, int depth) {
        for (var keys = object.keys(); keys.hasNext();) {
            String key = (String) keys.next();
            if (!key.matches("[A-Za-z0-9_-]{1,40}")) continue;
            Object value = object.opt(key);
            if (value == null) continue;
            String path = prefix + key;
            if (value instanceof JSONObject child && depth < 2) collect(path + ".", child, fields, depth + 1);
            else if (value instanceof JSONArray array) {
                fields.add(path + "[" + array.length() + "]");
                if (depth < 2 && array.optJSONObject(0) != null) {
                    collect(path + "[0].", array.optJSONObject(0), fields, depth + 1);
                }
            } else fields.add(path + ":" + (value instanceof String str ? "String/" + str.length() : value.getClass().getSimpleName()));
        }
    }
}
