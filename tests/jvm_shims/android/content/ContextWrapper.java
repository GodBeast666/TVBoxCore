package android.content;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.content.res.Resources;
import java.io.File;

public class ContextWrapper extends Context {
    private Context base;

    public ContextWrapper(Context base) {
        this.base = base;
    }

    protected void attachBaseContext(Context base) {
        if (this.base != null) {
            throw new IllegalStateException("Base context already set");
        }
        this.base = base;
    }

    @Override public Context getBaseContext() { return base; }
    @Override public Context getApplicationContext() { return base.getApplicationContext(); }
    @Override public String getPackageName() { return base.getPackageName(); }
    @Override public File getFilesDir() { return base.getFilesDir(); }
    @Override public File getCacheDir() { return base.getCacheDir(); }
    @Override public AssetManager getAssets() { return base.getAssets(); }
    @Override public ClassLoader getClassLoader() { return base.getClassLoader(); }
    @Override public Resources getResources() { return base.getResources(); }
    @Override public PackageManager getPackageManager() { return base.getPackageManager(); }
    @Override public ApplicationInfo getApplicationInfo() { return base.getApplicationInfo(); }
    @Override public SharedPreferences getSharedPreferences(String name, int mode) {
        return base.getSharedPreferences(name, mode);
    }
}
