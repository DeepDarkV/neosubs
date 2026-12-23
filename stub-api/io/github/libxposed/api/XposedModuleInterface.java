package io.github.libxposed.api;

import android.app.AppComponentFactory;
import android.content.pm.ApplicationInfo;
import android.os.Bundle;

import java.util.List;

/** 编译期桩：生命周期方法签名必须与 LSPosed 的 libxposed API 一致。 */
public interface XposedModuleInterface {

    interface ModuleLoadedParam {
        String getProcessName();

        boolean isSystemServer();
    }

    interface PackageLoadedParam {
        ApplicationInfo getApplicationInfo();

        ClassLoader getDefaultClassLoader();

        String getPackageName();

        boolean isFirstPackage();
    }

    interface PackageReadyParam extends PackageLoadedParam {
        AppComponentFactory getAppComponentFactory();

        ClassLoader getClassLoader();
    }

    interface SystemServerStartingParam {
        ClassLoader getClassLoader();
    }

    interface HotReloadingParam {
        Bundle getExtras();

        void setSavedInstanceState(Object state);
    }

    interface HotReloadedParam extends ModuleLoadedParam {
        Bundle getExtras();

        List<?> getOldHookHandles();

        Object getSavedInstanceState();
    }

    default void onModuleLoaded(ModuleLoadedParam param) { }

    default void onPackageLoaded(PackageLoadedParam param) { }

    default void onPackageReady(PackageReadyParam param) { }

    default void onSystemServerStarting(SystemServerStartingParam param) { }

    default boolean onHotReloading(HotReloadingParam param) { return false; }

    default void onHotReloaded(HotReloadedParam param) { }
}
