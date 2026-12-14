package com.github.catvod.spider;

import java.util.AbstractCollection;
import java.util.AbstractMap;
import java.util.AbstractSet;
import java.util.Iterator;
import java.util.Set;

public class BaseConstructorSpider {
    private static class MyNumber extends Number {
        private final int value;
        MyNumber(int value) { this.value = value; }
        public int intValue() { return value; }
        public long longValue() { return value; }
        public float floatValue() { return value; }
        public double doubleValue() { return value; }
    }
    private static class MyMap extends AbstractMap<Object, Object> {
        final int tag = 2;
        public Set<Entry<Object, Object>> entrySet() { throw new UnsupportedOperationException(); }
        public int size() { return tag; }
    }
    private static class MyCollection extends AbstractCollection<Object> {
        public int size() { return 3; }
        public Iterator<Object> iterator() { throw new UnsupportedOperationException(); }
    }
    private static class MySet extends AbstractSet<Object> {
        public int size() { return 4; }
        public Iterator<Object> iterator() { throw new UnsupportedOperationException(); }
    }
    public void init(android.content.Context context, String ext) {}
    public String homeContent(boolean filter) {
        return "[" + new MyNumber(1).intValue() + "," + new MyMap().size() + "," +
               new MyCollection().size() + "," + new MySet().size() + "]";
    }
    public static void main(String[] args) { System.out.println(new BaseConstructorSpider().homeContent(false)); }
}
