import java.nio.file.Path;
import java.nio.file.Files;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.jar.JarOutputStream;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassWriter;

class AddStackMapFrames {
    public static void main(String[] args) throws Exception {
        try (var input = new JarFile(args[0]);
             var output = new JarOutputStream(Files.newOutputStream(Path.of(args[1])))) {
            for (var entries = input.entries(); entries.hasMoreElements();) {
                var entry = entries.nextElement();
                byte[] bytes;
                try (var stream = input.getInputStream(entry)) {
                    bytes = stream.readAllBytes();
                }
                if (entry.getName().endsWith(".class")) {
                    var writer = new ClassWriter(ClassWriter.COMPUTE_FRAMES);
                    new ClassReader(bytes).accept(writer, ClassReader.SKIP_FRAMES);
                    bytes = writer.toByteArray();
                }
                output.putNextEntry(new JarEntry(entry.getName()));
                output.write(bytes);
                output.closeEntry();
            }
        }
    }
}
