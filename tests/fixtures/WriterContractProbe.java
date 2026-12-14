import java.io.*;
import java.nio.charset.*;
import java.nio.file.*;
import java.util.HexFormat;

class WriterContractProbe {
    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("tvbox-writer-jvm-");
        File path = root.resolve("input.bin").toFile();
        File published = root.resolve("published.bin").toFile();
        try {
            FileWriter file = new FileWriter(path, StandardCharsets.UTF_16, false);
            if (!"UTF-16".equals(file.getEncoding())) throw new AssertionError("encoding");
            BufferedWriter writer = new BufferedWriter(file, 2);
            Appendable append = writer;
            if (append.append(null, 1, 3) != writer || append.append('!') != writer) throw new AssertionError("append");
            writer.write("x\ud83d\ude00z".toCharArray(), 1, 2);
            writer.newLine();
            ((AutoCloseable) writer).close();
            writer.close();
            if (file.getEncoding() != null) throw new AssertionError("closed encoding");
            var text = Files.readString(path.toPath(), StandardCharsets.UTF_16);
            if (!text.equals("ul!\ud83d\ude00" + System.lineSeparator())) throw new AssertionError("text");
            // Compare the JVM with Android's line.separator value in the native runtime.
            byte[] normalized = text.replace(System.lineSeparator(), "\n").getBytes(StandardCharsets.UTF_16);
            if (!HexFormat.of().formatHex(normalized).equals("feff0075006c0021d83dde00000a")) throw new AssertionError("bytes");
            var bytes = new ByteArrayOutputStream();
            try (var strict = new OutputStreamWriter(bytes, StandardCharsets.US_ASCII.newEncoder())) {
                try { strict.write('\u4e2d'); throw new AssertionError("encoder"); }
                catch (UnmappableCharacterException expected) { }
                strict.write('A');
                strict.flush();
                if (!bytes.toString(StandardCharsets.US_ASCII).equals("A")) throw new AssertionError("encoder retry");
            }
            try (var sink = new FileOutputStream(path)) {
                var fd = sink.getFD();
                var malformed = new OutputStreamWriter(sink, StandardCharsets.UTF_8.newEncoder());
                malformed.write('A');
                malformed.write('\ud83d');
                try { malformed.close(); throw new AssertionError("incomplete surrogate"); }
                catch (MalformedInputException expected) { }
                if (fd.valid()) throw new AssertionError("malformed close");
            }
            try (var stream = new FileOutputStream(path)) {
                var fd = stream.getFD();
                if (!fd.valid()) throw new AssertionError("descriptor");
                try (var shared = new FileWriter(fd)) { shared.write("moved"); }
                if (fd.valid()) throw new AssertionError("closed descriptor");
            }
            if (!path.renameTo(published) || path.exists() || !Files.readString(published.toPath()).equals("moved")) throw new AssertionError("rename");
            if (!published.delete() || published.delete()) throw new AssertionError("delete");
            System.out.println("JDK Writer contract passed");
        } finally {
            Files.deleteIfExists(path.toPath());
            Files.deleteIfExists(published.toPath());
            Files.delete(root);
        }
    }
}
