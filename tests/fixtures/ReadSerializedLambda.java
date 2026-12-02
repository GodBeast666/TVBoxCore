import java.io.ByteArrayInputStream;
import java.io.ObjectInputStream;
import java.util.Base64;
import java.util.function.Function;

class ReadSerializedLambda {
    @SuppressWarnings("unchecked")
    public static void main(String[] args) throws Exception {
        byte[] bytes = Base64.getMimeDecoder().decode(System.in.readAllBytes());
        try (ObjectInputStream input = new ObjectInputStream(new ByteArrayInputStream(bytes))) {
            if (!"fixture".equals(input.readObject())) throw new AssertionError("stream marker");
            Function<String, String> restored = (Function<String, String>) input.readObject();
            if (restored != input.readObject()) throw new AssertionError("stream lost lambda identity");
            Function<String, String> second = (Function<String, String>) input.readObject();
            if (!"second-5-verify".equals(second.apply("verify"))) throw new AssertionError("second lambda");
            Function<String, String> reset = (Function<String, String>) input.readObject();
            if (restored == reset || !restored.apply("verify").equals(reset.apply("verify"))) {
                throw new AssertionError("stream reset");
            }
            System.out.println(restored.apply("verify"));
        }
    }
}
