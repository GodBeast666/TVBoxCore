import com.googlecode.d2j.CallSite;
import com.googlecode.d2j.DexType;
import com.googlecode.d2j.Method;
import com.googlecode.d2j.MethodHandle;
import com.googlecode.d2j.Proto;
import com.googlecode.d2j.dex.writer.DexFileWriter;
import com.googlecode.d2j.reader.Op;
import com.googlecode.d2j.smali.Smali;
import com.googlecode.d2j.visitors.DexClassVisitor;
import com.googlecode.d2j.visitors.DexCodeVisitor;
import com.googlecode.d2j.visitors.DexFileVisitor;
import com.googlecode.d2j.visitors.DexMethodVisitor;
import java.nio.file.Files;
import java.nio.file.Path;

public class AssembleDynamicSpider {
    private static final String STRING = "Ljava/lang/String;";
    private static final String OBJECT = "Ljava/lang/Object;";
    private static final String TYPE = "Ljava/lang/invoke/MethodType;";
    private static final String BRIDGE = "Lcom/github/catvod/spider/Bridge;";

    private static CallSite lambda(String owner) {
        Method bootstrap = new Method("Ljava/lang/invoke/LambdaMetafactory;", "metafactory",
                new String[]{"Ljava/lang/invoke/MethodHandles$Lookup;", STRING, TYPE, TYPE,
                             "Ljava/lang/invoke/MethodHandle;", TYPE}, "Ljava/lang/invoke/CallSite;");
        Method join = new Method(owner, "join", new String[]{STRING, STRING}, STRING);
        return new CallSite("lambdaFixture", new MethodHandle(MethodHandle.INVOKE_STATIC, bootstrap),
                "apply", new Proto(new String[]{STRING}, "Ljava/util/function/Function;"),
                new Proto(new String[]{OBJECT}, OBJECT), new MethodHandle(MethodHandle.INVOKE_STATIC, join),
                new Proto(new String[]{STRING}, STRING));
    }

    private static CallSite alternateLambda(String owner, boolean numericCapture) {
        Method bootstrap = new Method("Ljava/lang/invoke/LambdaMetafactory;", "altMetafactory",
                new String[]{"Ljava/lang/invoke/MethodHandles$Lookup;", STRING, TYPE, "[Ljava/lang/Object;"},
                "Ljava/lang/invoke/CallSite;");
        Method join = numericCapture ? new Method(owner, "joinCaptured", new String[]{STRING, "J", STRING}, STRING)
                                     : new Method(owner, "join", new String[]{STRING, STRING}, STRING);
        return new CallSite("altLambdaFixture", new MethodHandle(MethodHandle.INVOKE_STATIC, bootstrap),
                "apply", new Proto(numericCapture ? new String[]{STRING, "J"} : new String[]{STRING},
                                   "Ljava/util/function/Function;"),
                new Proto(new String[]{OBJECT}, OBJECT), new MethodHandle(MethodHandle.INVOKE_STATIC, join),
                new Proto(new String[]{STRING}, STRING), 7, 1, new DexType(BRIDGE),
                1, new Proto(new String[]{STRING}, STRING));
    }

    private static CallSite workerLambda(String owner, String target) {
        Method bootstrap = new Method("Ljava/lang/invoke/LambdaMetafactory;", "metafactory",
                new String[]{"Ljava/lang/invoke/MethodHandles$Lookup;", STRING, TYPE, TYPE,
                             "Ljava/lang/invoke/MethodHandle;", TYPE}, "Ljava/lang/invoke/CallSite;");
        Method worker = new Method(owner, target, new String[0], "V");
        Proto type = new Proto(new String[0], "V");
        return new CallSite("workerFixture", new MethodHandle(MethodHandle.INVOKE_STATIC, bootstrap),
                "run", new Proto(new String[0], "Ljava/lang/Runnable;"), type,
                new MethodHandle(MethodHandle.INVOKE_STATIC, worker), type);
    }

    public static void main(String[] args) throws Exception {
        DexFileWriter writer = new DexFileWriter();
        DexClassVisitor bridge = writer.visit(0x601, BRIDGE, OBJECT, new String[0]);
        bridge.visitMethod(0x401, new Method(BRIDGE, "apply", new String[]{STRING}, STRING)).visitEnd();
        bridge.visitEnd();
        // The bundled Smali grammar cannot read a method-handle bootstrap argument.
        Smali.smaliFile(Path.of(args[0]), new DexFileVisitor(writer) {
            @Override public DexClassVisitor visit(int flags, String name, String parent, String[] interfaces) {
                return new DexClassVisitor(super.visit(flags, name, parent, interfaces)) {
                    @Override public DexMethodVisitor visitMethod(int access, Method method) {
                        return new DexMethodVisitor(super.visitMethod(access, method)) {
                            @Override public DexCodeVisitor visitCode() {
                                return new DexCodeVisitor(super.visitCode()) {
                                    @Override public void visitMethodStmt(Op op, int[] regs, Method target) {
                                        if (op == Op.INVOKE_STATIC && "lambdaFixture".equals(target.getName())) {
                                            super.visitMethodStmt(Op.INVOKE_CUSTOM, regs, lambda(name));
                                        } else if (op == Op.INVOKE_STATIC && "altLambdaFixture".equals(target.getName())) {
                                            super.visitMethodStmt(Op.INVOKE_CUSTOM, regs, alternateLambda(name, false));
                                        } else if (op == Op.INVOKE_STATIC && "serialLambdaFixture".equals(target.getName())) {
                                            super.visitMethodStmt(Op.INVOKE_CUSTOM, regs, alternateLambda(name, true));
                                        } else if (op == Op.INVOKE_STATIC && "workerFixture".equals(target.getName())) {
                                            super.visitMethodStmt(Op.INVOKE_CUSTOM, regs, workerLambda(name, "worker"));
                                        } else if (op == Op.INVOKE_STATIC && "notifyFixture".equals(target.getName())) {
                                            super.visitMethodStmt(Op.INVOKE_CUSTOM, regs, workerLambda(name, "notifyWorker"));
                                        } else {
                                            super.visitMethodStmt(op, regs, target);
                                        }
                                    }
                                };
                            }
                        };
                    }
                };
            }
        });
        for (int i = 2; i < args.length; i++) Smali.smaliFile(Path.of(args[i]), writer);
        Files.write(Path.of(args[1]), writer.toByteArray());
    }
}
