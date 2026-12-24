package com.eta.neosubs;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.util.Log;

/**
 * NeoPlayer 版本适配表（类比 dutyforward 的 WxCompat）。
 *
 * NeoPlayer 发布的是 R8 混淆包，hook 目标类名/字段名会随版本重排。这里按
 * versionCode 维护全部被 hook/反射访问的类名；未收录的版本回退到 1101 的
 * 映射并显式告警（日志 + toast），避免更新后功能静默失效。
 */
public final class Compat {
    /** NeoPlayer 1.8.6-playstore：本模块分析与验证时的基线版本。 */
    public static final int V_1101 = 1101;
    public static final String TARGET_PKG = "live.alist.mpv.gp";

    private static volatile int versionCode = -1;
    private static volatile String versionName = "";
    private static volatile boolean warned;
    private static volatile boolean reported;
    private static volatile boolean initTried;

    private Compat() {
    }

    /** 读取 NeoPlayer 版本号；拿不到 context 时下一次调用再试。 */
    public static synchronized boolean ensureInit() {
        if (versionCode > 0) return true;
        Context ctx = Module.appCtx;
        if (ctx == null) {
            try { ctx = Module.resolveAppCtx(); } catch (Throwable ignored) {}
            if (ctx != null) Module.appCtx = ctx;
        }
        if (ctx == null) return false;
        try {
            PackageInfo pi = ctx.getPackageManager().getPackageInfo(TARGET_PKG, 0);
            if (pi == null) return false;
            versionCode = pi.versionCode;
            versionName = pi.versionName == null ? "" : pi.versionName;
            initTried = true;
            return true;
        } catch (Throwable t) {
            if (!initTried) {
                initTried = true;
                Log.w(Module.TAG, "Compat: read NeoPlayer version failed: " + t, t);
            }
            return false;
        }
    }

    public static int versionCode() {
        ensureInit();
        return versionCode;
    }

    public static String versionName() {
        ensureInit();
        return versionName;
    }

    /** 当前版本是否有专门适配（目前仅 1101）。 */
    public static boolean supported() {
        int v = versionCode();
        return v == V_1101;
    }

    /** 启动时调用一次：已适配写一行日志，未适配告警一次（日志 + toast）。 */
    public static void report() {
        if (!ensureInit()) return;
        if (reported) return;
        reported = true;
        int v = versionCode;
        String name = versionName;
        if (v == V_1101) {
            Module.log("Compat: NeoPlayer versionCode=" + v + " (" + name + ") 已适配");
            return;
        }
        warned = false; // 让 warnOnce 立即说明未适配版本
        warnOnce(v, name);
    }

    private static void warnOnce(int v, String name) {
        if (warned) return;
        warned = true;
        String msg = "未适配 NeoPlayer versionCode=" + v + " (" + name + ")，暂用 " + V_1101
                + " 映射，hook 可能失效，请更新模块";
        Module.log("Compat: " + msg);
        try {
            Context ctx = Module.appCtx != null ? Module.appCtx : Module.resolveAppCtx();
            if (ctx != null) {
                Module.toastStr(ctx, "NeoSubs 模块" + msg);
            }
        } catch (Throwable ignored) {
        }
    }

    /**
     * 按语义 key 取混淆类名。未适配版本回退 V_1101 映射并告警。
     */
    public static String name(String key) {
        if (key == null) return null;
        int v = versionCode();
        String s;
        switch (v) {
            case V_1101:
                return v1101(key);
            default:
                s = v1101(key);
                if (v > 0) warnOnce(v, versionName);
                return s;
        }
    }

    /** versionCode 1101 (1.8.6-playstore) 的类名映射。 */
    private static String v1101(String key) {
        switch (key) {
            // 播放器
            case "action":      return "mv";     // 翻译当前字幕点击 delegate
            case "unit":        return "m8g";    // kotlin Unit 单例
            case "player":      return "czb";    // 播放器状态 / ViewModel
            case "live":        return "ive";    // LiveData 基类
            case "subops":      return "m8f";    // 外挂字幕扫描（SubtitleOps）
            case "translator":  return "baf";    // 字幕翻译入口
            case "netcache":    return "kna";    // 网络连接缓存
            case "neturl":      return "nd0";    // 网络 URL 构造
            case "smbpool":     return "yma";    // SMB 会话池（SmbSessionPool）
            case "smbsession":  return "wma";    // SMB 会话 / share 缓存
            // 翻译引擎与协程
            case "transrepo":   return "hw4";    // 翻译仓库（引擎调用/缓存）
            case "cont":        return "ry2";    // kotlin Continuation 接口
            case "contimpl":    return "ty2";    // kotlin ContinuationImpl 抽象类
            case "suspended":   return "w23";    // COROUTINE_SUSPENDED 枚举
            case "emptyctx":    return "yz4";    // EmptyCoroutineContext
            case "resultfail":  return "x9d";    // kotlin Result.Failure
            case "resultsuccess": return "y9d";  // kotlin Result 盒
            // 第三方，不混淆
            case "mpv":         return "is.xyz.mpv.MPVLib";
            default:            return null;
        }
    }
}
