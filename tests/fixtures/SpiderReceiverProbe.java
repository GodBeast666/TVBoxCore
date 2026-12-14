import java.nio.file.Files;
import java.nio.file.Path;
import jdk.internal.org.objectweb.asm.*;

/** Test-only instrumentation of the reference host's successful Spider result. */
public final class SpiderReceiverProbe implements Opcodes {
    public static void main(String[] args) throws Exception {
        ClassReader reader = new ClassReader(Files.readAllBytes(Path.of(args[0])));
        ClassWriter writer = new ClassWriter(reader, ClassWriter.COMPUTE_MAXS);
        int[] returns = {0};
        reader.accept(new ClassVisitor(ASM8, writer) {
            @Override
            public MethodVisitor visitMethod(int flags, String name, String desc, String signature, String[] errors) {
                MethodVisitor base = super.visitMethod(flags, name, desc, signature, errors);
                if (!name.equals("requireUsableSpider") || !desc.equals("(Lcom/github/catvod/crawler/Spider;)Lcom/github/catvod/crawler/Spider;")) return base;
                return new MethodVisitor(ASM8, base) {
                    @Override public void visitInsn(int opcode) {
                        if (opcode == ARETURN) {
                            // Keep the original reference on the stack for ARETURN.
                            super.visitInsn(DUP);
                            visitMethodInsn(INVOKEVIRTUAL, "java/lang/Object", "getClass", "()Ljava/lang/Class;", false);
                            visitMethodInsn(INVOKEVIRTUAL, "java/lang/Class", "getName", "()Ljava/lang/String;", false);
                            visitLdcInsn("TVBOX_HOST_RECEIVER ");
                            super.visitInsn(SWAP);
                            visitMethodInsn(INVOKEVIRTUAL, "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", false);
                            visitFieldInsn(GETSTATIC, "java/lang/System", "out", "Ljava/io/PrintStream;");
                            super.visitInsn(SWAP);
                            visitMethodInsn(INVOKEVIRTUAL, "java/io/PrintStream", "println", "(Ljava/lang/String;)V", false);
                            super.visitInsn(DUP);
                            visitFieldInsn(GETFIELD, "com/github/catvod/crawler/Spider", "siteKey", "Ljava/lang/String;");
                            visitLdcInsn("");
                            visitMethodInsn(INVOKESTATIC, "java/util/Objects", "toString", "(Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/String;", false);
                            visitMethodInsn(INVOKEVIRTUAL, "java/lang/String", "isEmpty", "()Z", false);
                            visitMethodInsn(INVOKESTATIC, "java/lang/String", "valueOf", "(Z)Ljava/lang/String;", false);
                            visitLdcInsn("TVBOX_HOST_SITEKEY_EMPTY ");
                            super.visitInsn(SWAP);
                            visitMethodInsn(INVOKEVIRTUAL, "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", false);
                            visitFieldInsn(GETSTATIC, "java/lang/System", "out", "Ljava/io/PrintStream;");
                            super.visitInsn(SWAP);
                            visitMethodInsn(INVOKEVIRTUAL, "java/io/PrintStream", "println", "(Ljava/lang/String;)V", false);
                            returns[0]++;
                        }
                        super.visitInsn(opcode);
                    }
                };
            }
        }, 0);
        if (returns[0] != 1) throw new IllegalStateException("Unexpected successful return count: " + returns[0]);
        Files.write(Path.of(args[1]), writer.toByteArray());
    }
}
