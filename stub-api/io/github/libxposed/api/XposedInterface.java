package io.github.libxposed.api;

import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.os.ParcelFileDescriptor;

import java.lang.reflect.Constructor;
import java.lang.reflect.Executable;
import java.lang.reflect.Method;
import java.util.List;

/** 编译期桩：方法签名必须与 LSPosed 的 libxposed API 完全一致。 */
public interface XposedInterface {

    default int getApiVersion() { return 101; }

    default String getFrameworkName() { return "LSPosed"; }

    default long getFrameworkProperties() { return 0L; }

    default String getFrameworkVersion() { return ""; }

    default long getFrameworkVersionCode() { return 0L; }

    default boolean deoptimize(Executable executable) { return false; }

    default HookBuilder hook(Executable executable) { return null; }

    default HookBuilder hookClassInitializer(Class<?> cls) { return null; }

    default Invoker getInvoker(Method method) { return null; }

    default CtorInvoker getInvoker(Constructor<?> constructor) { return null; }

    default void log(int priority, String tag, String msg) { }

    default void log(int priority, String tag, String msg, Throwable tr) { }

    default SharedPreferences getRemotePreferences(String group) { return null; }

    default String[] listRemoteFiles() { return new String[0]; }

    default ParcelFileDescriptor openRemoteFile(String name) { return null; }

    default ApplicationInfo getModuleApplicationInfo() { return null; }

    interface HookBuilder {
        HookBuilder setPriority(int priority);

        HookBuilder setId(String id);

        HookBuilder setExceptionMode(ExceptionMode mode);

        HookHandle intercept(Hooker hooker);
    }

    interface Hooker {
        Object intercept(Chain chain) throws Throwable;
    }

    interface Chain {
        Executable getExecutable();

        Object getThisObject();

        Object getArg(int index);

        List<Object> getArgs();

        Object proceed();

        Object proceed(Object[] args);

        Object proceedWith(Object returnValue);

        Object proceedWith(Object returnValue, Object[] args);
    }

    interface HookHandle {
        Executable getExecutable();

        String getId();

        HookHandle replaceHook(Hooker hooker);

        void unhook();
    }

    interface Invoker {
    }

    interface CtorInvoker {
    }

    enum ExceptionMode {
        DEFAULT,
        PROTECTIVE,
        PASSTHROUGH
    }
}
