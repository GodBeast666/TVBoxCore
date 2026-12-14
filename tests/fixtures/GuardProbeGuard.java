package com.github.catvod.spider;

import android.content.Context;
import com.github.catvod.crawler.Spider;

public final class GuardProbeGuard extends Spider {
    private final Spider delegate = (Spider) DexNative.getSpider(null, getClass().getName());

    @Override
    public void init(Context context, String ext) {
        delegate.init(context, ext);
    }

    @Override
    public String homeContent(boolean filter) {
        ClassLoader loader = getClass().getClassLoader();
        boolean loaderPresent = loader != null;
        boolean selfLoaded = loader != null && tryLoad(loader, getClass().getName()) == getClass();
        ProbeLoader probe = new ProbeLoader(loader);
        boolean parentDelegated = tryLoad(probe, getClass().getName()) == getClass();
        boolean resolvedCache = tryLoad(probe, getClass().getName()) == getClass();
        boolean parentIdentity = probe.getParent() == loader;
        ProbeLoader local = new ProbeLoader(null);
        boolean findClassOverride = tryLoad(local, GuardProbe.class.getName()) == GuardProbe.class;
        boolean defaultParent = new ProbeLoader().getParent() != null;
        boolean bootstrapClass = loader != null && tryLoad(loader, "java.lang.String") == String.class;
        boolean nullClassName = false;
        boolean slashNameRejected = false;
        try {
            tryLoad(loader, null);
        } catch (NullPointerException expected) {
            nullClassName = true;
        }
        try {
            tryLoad(loader, "com/github/catvod/spider/GuardProbe");
        } catch (NoClassDefFoundError expected) {
            slashNameRejected = true;
        }
        boolean missingClass = tryLoad(loader, "com.github.catvod.spider.Missing") == null;
        boolean delegatedMissingClass = tryLoad(probe, "com.github.catvod.spider.Missing") == null;
        boolean cached = delegate == DexNative.getSpider(null, getClass().getName());
        boolean nullName = DexNative.getSpider(null, null) == null;
        boolean missing = DexNative.getSpider(null, "com/github/catvod/spider/Missing") == null;
        Object alternate = DexNative.getSpider(null, "com/github/catvod/spider/GuardCaseAmns");
        boolean fallback = alternate != null
            && "com.github.catvod.spider.guardCase".equals(alternate.getClass().getName());
        boolean failure = DexNative.getSpider(null, "com/github/catvod/spider/GuardFailure") == null;
        return delegate.homeContent(filter) + "|" + render(cached) + "|" + render(nullName)
            + "|" + render(missing) + "|" + render(fallback) + "|" + render(failure)
            + "|" + render(loaderPresent) + "|" + render(selfLoaded) + "|" + render(missingClass)
            + "|" + render(parentDelegated) + "|" + render(resolvedCache)
            + "|" + render(parentIdentity) + "|" + render(findClassOverride)
            + "|" + render(delegatedMissingClass) + "|" + render(defaultParent)
            + "|" + render(bootstrapClass) + "|" + render(nullClassName) + "|" + render(slashNameRejected);
    }

    private static String render(boolean value) {
        return value ? "true" : "false";
    }

    private static Class<?> tryLoad(ClassLoader loader, String name) {
        try {
            return loader.loadClass(name);
        } catch (ClassNotFoundException expected) {
            return null;
        }
    }
}

final class ProbeLoader extends ClassLoader {
    ProbeLoader() {
        super();
    }

    ProbeLoader(ClassLoader parent) {
        super(parent);
    }

    Class<?> loadResolved(String name) throws ClassNotFoundException {
        return loadClass(name, true);
    }

    @Override
    protected Class<?> findClass(String name) throws ClassNotFoundException {
        if (GuardProbe.class.getName().equals(name)) return GuardProbe.class;
        throw new ClassNotFoundException(name);
    }
}

class DexNative {
    public static native Object getSpider(Object loader, String name);
}
