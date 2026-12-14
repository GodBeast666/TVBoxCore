package com.github.catvod.spider;

public class ClassShapeSpider {
    private static final class Member {}

    public void init(android.content.Context context, String ext) {}

    private static String shape(Class<?> type) {
        return "\"" + type.getModifiers() + "/" + type.isLocalClass() + "/" +
            type.isAnonymousClass() + "/" + (type.getDeclaringClass() == ClassShapeSpider.class) + "/" + type.getSimpleName() + "\"";
    }

    public String homeContent(boolean filter) {
        class Local {}
        Object anonymous = new Object() {};
        return "{\"string\":" + shape(String.class) + ",\"top\":" + shape(ClassShapeSpider.class) +
            ",\"member\":" + shape(Member.class) + ",\"local\":" + shape(Local.class) +
            ",\"anonymous\":" + shape(anonymous.getClass()) + ",\"array\":" + shape(Member[][].class) +
            ",\"primitiveArray\":" + shape(int[].class) + "}";
    }

    public static void main(String[] args) {
        System.out.println(new ClassShapeSpider().homeContent(false));
    }
}
