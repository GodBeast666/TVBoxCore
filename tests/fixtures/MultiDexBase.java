package com.github.catvod.spider;

import android.content.Context;
import dalvik.system.DexClassLoader;
import java.lang.annotation.Inherited;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.reflect.AnnotatedElement;
import java.lang.reflect.Field;
import java.lang.reflect.GenericArrayType;
import java.lang.reflect.Modifier;
import java.lang.reflect.ParameterizedType;
import java.lang.reflect.Type;
import java.lang.reflect.TypeVariable;
import java.lang.reflect.WildcardType;
import java.io.UnsupportedEncodingException;
import java.net.URLDecoder;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.NoSuchElementException;

interface MultiDexRender {
    String render();
}

@MultiDexBase.Metadata("parent")
public abstract class MultiDexBase<T> implements MultiDexRender {
    @Inherited
    @Retention(RetentionPolicy.RUNTIME)
    public @interface Metadata {
        String value();
        String[] aliases() default {"fallback"};
        Class<?> type() default String.class;
    }

    @Retention(RetentionPolicy.CLASS)
    public @interface BuildMetadata {}

    public String label = "base";
    private String ext;
    private List<? extends String[]>[] typed;
    public static String token = "primary";

    public void init(Context context, String ext) { this.ext = ext; }

    @Override
    public String render() { return label + ":" + token + ":" + ext; }

    public String homeContent(boolean filter) {
        MultiDexRender target = this;
        MultiDexSpider child = (MultiDexSpider) this;
        String state = child.label + ":" + child.token + ":" + MultiDexSpider.currentToken();
        ClassLoader definingLoader = getClass().getClassLoader();
        ClassLoader firstChild = new ClassLoader(definingLoader) {};
        ClassLoader secondChild = new ClassLoader(definingLoader) {};
        Class<?> firstClass = null;
        Class<?> secondClass = null;
        boolean classLoaderChecks = false;
        try {
            firstClass = firstChild.loadClass("com.github.catvod.spider.MultiDexSpider");
            secondClass = secondChild.loadClass("com.github.catvod.spider.MultiDexSpider");
            classLoaderChecks = firstClass == secondClass && firstClass.getClassLoader() == definingLoader;
        } catch (ClassNotFoundException ignored) {
        }
        boolean isolatedLoaderChecks = false;
        try {
            DexClassLoader firstDexLoader = new DexClassLoader("", "", "", null);
            DexClassLoader secondDexLoader = new DexClassLoader("", "", "", null);
            Class<?> firstDefinition = firstDexLoader.loadClass("com.github.catvod.spider.MultiDexSpider");
            Class<?> firstDefinitionAgain = firstDexLoader.loadClass("com.github.catvod.spider.MultiDexSpider");
            Class<?> secondDefinition = secondDexLoader.loadClass("com.github.catvod.spider.MultiDexSpider");
            Field firstToken = firstDefinition.getDeclaredField("token");
            Field secondToken = secondDefinition.getDeclaredField("token");
            firstToken.set(null, "first-loader");
            secondToken.set(null, "second-loader");
            isolatedLoaderChecks = firstDefinition == firstDefinitionAgain &&
                firstDefinition != secondDefinition && firstDefinition.getClassLoader() == firstDexLoader &&
                secondDefinition.getClassLoader() == secondDexLoader &&
                "first-loader".equals(firstToken.get(null)) && "second-loader".equals(secondToken.get(null));
        } catch (Throwable ignored) {
        }
        String caught = "missing";
        try {
            fail();
        } catch (MultiDexProblem problem) {
            caught = "caught";
        }
        Object classObject = getClass();
        boolean classType = classObject instanceof Type && (Type) classObject == classObject;
        boolean reflectiveTypes = MultiDexRender.class.isAssignableFrom(getClass()) &&
            Type.class.isInstance(classObject) && !int.class.isInstance(null) &&
            !Object.class.isAssignableFrom(int.class) && int.class.isPrimitive();
        boolean arrayTypes = int[][].class.isArray() && int[][].class.getComponentType() == int[].class &&
            Object[].class.isAssignableFrom(int[][].class) &&
            !Object[][].class.isAssignableFrom(String[].class);
        boolean recordProbe = false;
        try {
            Object record = Class.class.getMethod("isRecord").invoke(getClass());
            Object components = Class.class.getMethod("getRecordComponents").invoke(getClass());
            recordProbe = record instanceof Boolean && !((Boolean) record).booleanValue() && components == null;
        } catch (ReflectiveOperationException ignored) {
        }
        Field[] declaredFields = getClass().getDeclaredFields();
        boolean fieldCatalog = declaredFields.length == 2 && getClass().getSuperclass() == MultiDexBase.class &&
            MultiDexRender.class.isInterface() && Modifier.isAbstract(MultiDexBase.class.getModifiers());
        boolean staticFieldFound = false;
        for (Field field : declaredFields) {
            if ("token".equals(field.getName())) staticFieldFound = Modifier.isStatic(field.getModifiers());
        }
        boolean genericTypes = false;
        try {
            ParameterizedType parent = (ParameterizedType) getClass().getGenericSuperclass();
            GenericArrayType array = (GenericArrayType) MultiDexBase.class.getDeclaredField("typed").getGenericType();
            ParameterizedType list = (ParameterizedType) array.getGenericComponentType();
            WildcardType wildcard = (WildcardType) list.getActualTypeArguments()[0];
            genericTypes = parent.getRawType() == MultiDexBase.class && parent.getOwnerType() == null &&
                parent.getActualTypeArguments()[0] == String.class && list.getRawType() == List.class &&
                wildcard.getUpperBounds()[0] == String[].class && wildcard.getLowerBounds().length == 0;
        } catch (NoSuchFieldException ignored) {
        }
        TypeVariable<?> listVariable = List.class.getTypeParameters()[0];
        ParameterizedType collection = (ParameterizedType) List.class.getGenericInterfaces()[0];
        ParameterizedType mapParent = (ParameterizedType) LinkedHashMap.class.getGenericSuperclass();
        boolean collectionTypes = List.class.isInterface() && List.class.getSuperclass() == null &&
            "E".equals(listVariable.getName()) && listVariable.getGenericDeclaration() == List.class &&
            listVariable.getBounds()[0] == Object.class && collection.getRawType() == java.util.Collection.class &&
            listVariable.equals(collection.getActualTypeArguments()[0]) &&
            Map.class.isAssignableFrom(LinkedHashMap.class) && mapParent.getRawType() == HashMap.class;
        Object boxedShort = Short.valueOf((short) 12);
        Object boxedFloat = Float.valueOf(1.5f);
        Object boxedDouble = Double.valueOf(1.25);
        boolean boxedValues = Boolean.valueOf(false) == Boolean.FALSE &&
            boxedShort.getClass() == Short.class && boxedFloat.getClass() == Float.class &&
            boxedDouble.getClass() == Double.class;
        boolean formCodec = false;
        try {
            String text = new String(new byte[]{65, 32, 43, 42, 126, (byte) 0xc3, (byte) 0xa9},
                StandardCharsets.UTF_8);
            String encoded = URLEncoder.encode(text, "UTF-8");
            String decoded = URLDecoder.decode(new String(encoded.getBytes(StandardCharsets.UTF_8),
                StandardCharsets.UTF_8), "UTF-8");
            formCodec = "A+%2B*%7E%C3%A9".equals(encoded) && decoded.equals(text);
        } catch (UnsupportedEncodingException ignored) {
        }
        boolean annotationValues = false;
        try {
            AnnotatedElement annotated = MultiDexSpider.class.getDeclaredField("label");
            Metadata labelMetadata = annotated.getAnnotation(Metadata.class);
            Metadata tokenMetadata = MultiDexSpider.class.getDeclaredField("token")
                .getDeclaredAnnotation(Metadata.class);
            String[] aliases = labelMetadata.aliases();
            aliases[0] = "changed";
            annotationValues = annotated.isAnnotationPresent(Metadata.class) &&
                !annotated.isAnnotationPresent(BuildMetadata.class) &&
                labelMetadata.annotationType() == Metadata.class &&
                "label".equals(labelMetadata.value()) && "alias".equals(labelMetadata.aliases()[0]) &&
                "fallback".equals(tokenMetadata.aliases()[0]) && tokenMetadata.type() == String.class &&
                "parent".equals(getClass().getAnnotation(Metadata.class).value()) &&
                getClass().getDeclaredAnnotation(Metadata.class) == null &&
                "render".equals(getClass().getDeclaredMethod("render").getAnnotation(Metadata.class).value());
        } catch (ReflectiveOperationException ignored) {
        }
        ArrayDeque<String> deque = new ArrayDeque<>();
        deque.addLast("middle");
        deque.addFirst("first");
        deque.addLast("last");
        boolean dequeOrder = deque.size() == 3 && "last".equals(deque.removeLast()) &&
            "first".equals(deque.removeFirst()) && "middle".equals(deque.removeLast()) && deque.isEmpty();
        boolean emptyDequeThrows = false;
        try {
            deque.removeLast();
        } catch (NoSuchElementException expected) {
            emptyDequeThrows = true;
        }
        boolean nullElementThrows = false;
        try {
            deque.addLast(null);
        } catch (NullPointerException expected) {
            nullElementThrows = true;
        }
        List<String> backing = new ArrayList<>();
        List<String> view = Collections.unmodifiableList(backing);
        backing.add("visible");
        Iterator<String> iterator = view.iterator();
        boolean listView = view.size() == 1 && "visible".equals(view.get(0)) &&
            iterator.hasNext() && "visible".equals(iterator.next()) && !iterator.hasNext();
        boolean emptyListConstant = Collections.EMPTY_LIST == Collections.emptyList() &&
            !Collections.EMPTY_LIST.iterator().hasNext();
        boolean emptyMapConstant = Collections.EMPTY_MAP == Collections.emptyMap() &&
            Collections.EMPTY_MAP.get("missing") == null;
        boolean listBlocksMutation = false;
        try {
            view.set(0, "hidden");
        } catch (UnsupportedOperationException expected) {
            try {
                iterator.remove();
            } catch (UnsupportedOperationException alsoExpected) {
                listBlocksMutation = "visible".equals(backing.get(0));
            }
        }
        return "{\"render\":\"" + target.render() + "\",\"state\":\"" + state +
               "\",\"type\":" + (child instanceof MultiDexRender) + ",\"loader\":" +
               classLoaderChecks + ",\"isolatedLoader\":" + isolatedLoaderChecks +
               ",\"classType\":" + classType + ",\"dequeOrder\":" + dequeOrder +
               ",\"reflectiveTypes\":" + reflectiveTypes + ",\"arrayTypes\":" + arrayTypes +
               ",\"recordProbe\":" + recordProbe +
               ",\"fieldCatalog\":" + (fieldCatalog && staticFieldFound) +
               ",\"genericTypes\":" + genericTypes +
               ",\"annotationValues\":" + annotationValues +
               ",\"collectionTypes\":" + collectionTypes + ",\"boxedValues\":" + boxedValues +
               ",\"formCodec\":" + formCodec +
               ",\"emptyDequeThrows\":" + emptyDequeThrows + ",\"nullElementThrows\":" + nullElementThrows +
               ",\"listView\":" + listView + ",\"listBlocksMutation\":" + listBlocksMutation +
               ",\"emptyListConstant\":" + emptyListConstant +
               ",\"emptyMapConstant\":" + emptyMapConstant +
               ",\"error\":\"" + caught + "\"}";
    }

    private static void fail() { throw new MultiDexFailure(); }
}

class MultiDexProblem extends RuntimeException {}

final class MultiDexDecoy {
    public String homeContent(boolean filter) { return "{\"decoy\":true}"; }
}
