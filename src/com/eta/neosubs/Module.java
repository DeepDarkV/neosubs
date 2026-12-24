package com.eta.neosubs;

import android.app.Application;
import dalvik.system.DexClassLoader;
import android.content.pm.ApplicationInfo;
import java.io.File;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ApplicationInfo;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.Base64;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.lang.reflect.Executable;
import java.net.URI;
import java.util.Map;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

import io.github.libxposed.api.XposedInterface;
import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface;

/**
 * NeoPlayer (live.alist.mpv.gp) helper:
 * lets the built-in "Translate current subtitles" action work on embedded
 * text subtitle tracks by extracting them to a temporary SRT with the app's
 * own libffmpeg.so, then feeding that file through the app's translation flow.
 */
public final class Module extends XposedModule {
    static final String TAG = "EtaNeoSubs";
    private static final String TARGET_PKG = "live.alist.mpv.gp";

    private static volatile Module sInstance;
    static volatile ClassLoader appCl;
    static volatile Context appCtx;
    static volatile Object lastCzb;
    private static volatile Method mvInvokeMethod;
    private static volatile Field mvByteField;
    private static volatile Method czbO0;
    private static volatile Method mpvGetString;
    private static volatile Method mpvGetInt;
    private static volatile Method mpvGetDouble;
    private static volatile Method mpvCommand;
    private static volatile Object mpvInstance;
    private static volatile Class<?> liveClass;
    private static volatile Object defaultUnitResult;

    private static final ThreadLocal<Boolean> BYPASS = new ThreadLocal<Boolean>();
    private static final AtomicBoolean BUSY = new AtomicBoolean(false);
    private static volatile Class<?> helperCls;
    private static volatile Method helperExtract;
    private static volatile Method helperStatus;

    @Override
    public void onPackageLoaded(XposedModuleInterface.PackageLoadedParam param) {
        if (param == null) {
            return;
        }
        try {
            if (!TARGET_PKG.equals(param.getPackageName())) {
                return;
            }
            sInstance = this;
            appCtx = currentApplication();
            log("onPackageLoaded defaultClassLoader=" + safeStr(param.getDefaultClassLoader()));
        } catch (Throwable t) {
            log("onPackageLoaded failed: " + t);
        }
    }

    @Override
    public void onPackageReady(XposedModuleInterface.PackageReadyParam param) {
        if (param == null) {
            return;
        }
        try {
            if (!TARGET_PKG.equals(param.getPackageName())) {
                return;
            }
            sInstance = this;
            if (appCtx == null) appCtx = resolveAppCtx();
            List<ClassLoader> cands = new ArrayList<ClassLoader>();
            try { cands.add(param.getClassLoader()); } catch (Throwable ignored) {}
            try { cands.add(param.getDefaultClassLoader()); } catch (Throwable ignored) {}
            try { cands.add(ClassLoader.getSystemClassLoader()); } catch (Throwable ignored) {}
            for (ClassLoader cl : cands) {
                if (cl == null) continue;
                try {
                    Class.forName(Compat.name("action"), false, cl);
                    appCl = cl;
                    break;
                } catch (Throwable ignored) {
                }
            }
            log("onPackageReady classloader=" + safeStr(appCl) + " ctx=" + (appCtx != null));
            installHook();
            try {
                if (appCtx == null) appCtx = resolveAppCtx();
                Compat.report();
                startCompatWatch();
                startDebugTriggerWatcher();
            } catch (Throwable ignored) {
            }
        } catch (Throwable t) {
            log("onPackageReady failed: " + t);
        }
    }

    private void installHook() {
        try {
            Class<?> mv = Class.forName(Compat.name("action"), false, appCl);
            mvInvokeMethod = mv.getDeclaredMethod("invoke");
            mvInvokeMethod.setAccessible(true);
            mvByteField = mv.getDeclaredField("g");
            mvByteField.setAccessible(true);

            Class<?> m8g = Class.forName(Compat.name("unit"), false, appCl);
            defaultUnitResult = m8g.getField("a").get(null);

            Class<?> czb = Class.forName(Compat.name("player"), false, appCl);
            czbO0 = czb.getMethod("o0", int.class);
            czbO0.setAccessible(true);

            Class<?> mpv = Class.forName(Compat.name("mpv"), false, appCl);
            mpvInstance = mpv.getField("INSTANCE").get(null);
            mpvGetString = mpv.getMethod("getPropertyString", String.class);
            try {
                mpvGetInt = mpv.getMethod("getPropertyInt", String.class);
            } catch (Throwable ignored) {
            }
            try {
                mpvGetDouble = mpv.getMethod("getPropertyDouble", String.class);
            } catch (Throwable ignored) {
            }
            try {
                mpvCommand = mpv.getMethod("command", String[].class);
                mpvCommand.setAccessible(true);
            } catch (Throwable ignored) {
            }
            liveClass = Class.forName(Compat.name("live"), false, appCl);

            hook(mvInvokeMethod).intercept(new XposedInterface.Hooker() {
                @Override
                public Object intercept(XposedInterface.Chain chain) throws Throwable {
                    if (Boolean.TRUE.equals(BYPASS.get())) {
                        BYPASS.remove();
                        return chain.proceed();
                    }
                    Object self = chain.getThisObject();
                    try {
                        if (mvByteField != null && self != null) {
                            byte kind = mvByteField.getByte(self);
                            if (kind == 26) {
                                try {
                                    Object recv = getField(self, "receiver");
                                    if (recv != null) lastCzb = recv;
                                } catch (Throwable ignored) {
                                }
                            }
                            if (kind == 26 && handleTranslateClick(self)) {
                                // handled asynchronously by this module
                                return defaultUnitResult;
                            }
                        }
                    } catch (Throwable t) {
                        log("intercept error: " + t);
                    }
                    return chain.proceed();
                }
            });
            log("hook installed: mv.invoke");
            installProgressiveHook();
            installHistorySubtitleFix();
            try {
                Class<?> czbCls = Class.forName(Compat.name("player"), false, appCl);
                for (java.lang.reflect.Constructor<?> ct : czbCls.getDeclaredConstructors()) {
                    if (ct.getParameterCount() == 1) {
                        ct.setAccessible(true);
                        hook(ct).intercept(new XposedInterface.Hooker() {
                            @Override
                            public Object intercept(XposedInterface.Chain chain) throws Throwable {
                                Object r = chain.proceed();
                                try {
                                    Object self = chain.getThisObject();
                                    if (self != null) lastCzb = self;
                                } catch (Throwable ignored) {
                                }
                                return r;
                            }
                        });
                        log("hook installed: czb.<init>");
                        break;
                    }
                }
            } catch (Throwable t) {
                log("hook czb.<init> failed: " + t);
            }
        } catch (Throwable t) {
            log("installHook failed: " + t);
        }
    }

    private static volatile boolean sCompatWatchStarted;

    /** Wait until the app's Application/context exists, then report NeoPlayer version compat. */
    private void startCompatWatch() {
        if (sCompatWatchStarted) return;
        sCompatWatchStarted = true;
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    for (int i = 0; i < 120; i++) {
                        if (Compat.ensureInit()) break;
                        Context c = resolveAppCtx();
                        if (c != null) appCtx = c;
                        try { Thread.sleep(500L); } catch (InterruptedException ie) { break; }
                    }
                    if (Compat.ensureInit()) Compat.report();
                } catch (Throwable ignored) {
                }
            }
        }, "EtaNeoSubs-compat");
        t.setDaemon(true);
        t.start();
    }

    private static volatile boolean sWatcherStarted;

    /**
     * Hidden trigger for testing: create the file
     * /data/user/0/live.alist.mpv.gp/cache/neosubs_trigger (e.g. via root nsenter);
     * the module deletes it and invokes translateCurrentSubtitle on the current player.
     */
    private void startDebugTriggerWatcher() {
        if (sWatcherStarted) return;
        sWatcherStarted = true;
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                final File f = new File("/data/user/0/live.alist.mpv.gp/cache/neosubs_trigger");
                while (true) {
                    try {
                        if (f.exists()) {
                            try { f.delete(); } catch (Throwable ignored) {}
                            log("trigger: file detected");
                            new Handler(Looper.getMainLooper()).post(new Runnable() {
                                @Override
                                public void run() {
                                    triggerTranslateNow();
                                }
                            });
                        }
                        Thread.sleep(700L);
                    } catch (Throwable t) {
                        try { Thread.sleep(1000L); } catch (Throwable ignored) {}
                    }
                }
            }
        }, "EtaNeoSubs-trigger");
        t.setDaemon(true);
        t.start();
        log("debug trigger watcher started");
    }

    private void triggerTranslateNow() {
        try {
            Object czb = lastCzb;
            log("trigger: czb=" + czb);
            if (czb == null) return;
            Class<?> mvCls = Class.forName(Compat.name("action"), false, appCl);
            java.lang.reflect.Constructor<?> ctor = null;
            for (java.lang.reflect.Constructor<?> ct : mvCls.getDeclaredConstructors()) {
                if (ct.getParameterCount() == 2) { ctor = ct; break; }
            }
            if (ctor == null) { log("trigger: no ctor"); return; }
            ctor.setAccessible(true);
            Object mvInst = ctor.newInstance(czb, Byte.valueOf((byte) 26));
            Object r = mvInvokeMethod.invoke(mvInst);
            log("trigger: mv.invoke done r=" + r);
        } catch (Throwable t) {
            log("trigger failed: " + t);
        }
    }

    /**
     * History-entry subtitle autoload fix.
     *
     * Directory browsing launches PlayerActivity with "network_file_path" =
     * full file path, while the network play-history entry (ya3) passes the
     * directory it stored in RecentNetworkPlaybackEntity.filePath. Subtitle
     * auto-load (m8f.a/b/c) always cuts the given path at the last '/' to get
     * the directory, so from history it would look one directory too high and
     * never find sibling subtitles. If the path's last segment has no media
     * extension, re-append the title to rebuild the real file path.
     */
    private void installHistorySubtitleFix() {
        try {
            Class<?> m8f = Class.forName(Compat.name("subops"), false, appCl);
            int installed = 0;
            for (Method m : m8f.getDeclaredMethods()) {
                String n = m.getName();
                int pc = m.getParameterCount();
                // only the network variant m8f.b(...) suffers from the history
                // entry passing a directory instead of a file path
                boolean target = "b".equals(n) && pc == 6;
                if (!target || m.getReturnType() != Object.class) continue;
                Class<?>[] pt = m.getParameterTypes();
                if (pt.length < 2 || pt[0] != String.class || pt[1] != String.class) continue;
                final String tag = n;
                m.setAccessible(true);
                hook(m).intercept(new XposedInterface.Hooker() {
                    @Override
                    public Object intercept(XposedInterface.Chain chain) throws Throwable {
                        try {
                            List<Object> args = chain.getArgs();
                            if (args != null && args.size() >= 2
                                    && args.get(0) instanceof String && args.get(1) instanceof String) {
                                String fixed = fixHistoryDirPath((String) args.get(0), (String) args.get(1));
                                if (fixed != null) {
                                    Object[] na = args.toArray(new Object[args.size()]);
                                    na[0] = fixed;
                                    return chain.proceed(na);
                                }
                            }
                        } catch (Throwable t) {
                            log("m8f." + tag + " hook error: " + t);
                        }
                        return chain.proceed();
                    }
                });
                installed++;
                log("hook installed: m8f." + n + "(" + pc + ")");
            }
            if (installed == 0) log("m8f hook: no target methods found");
        } catch (Throwable t) {
            log("installHistorySubtitleFix failed: " + t);
        }
    }

    private static final String[] VIDEO_EXTS = {
            "mkv", "mp4", "avi", "mov", "ts", "m2ts", "webm", "flv", "wmv",
            "rmvb", "rm", "mpg", "mpeg", "m4v", "iso", "strm", "3gp", "vob",
            "ogm", "divx", "f4v", "m3u8", "mp3", "flac", "wav", "aac", "m4a", "ogg"
    };

    private static String fixHistoryDirPath(String path, String title) {
        if (path == null || title == null) return null;
        String p = path.trim();
        String t = title.trim();
        if (p.length() == 0 || t.length() == 0) return null;
        int end = p.length();
        while (end > 0 && p.charAt(end - 1) == '/') end--;
        p = p.substring(0, end);
        if (p.length() == 0) return null;
        int slash = p.lastIndexOf('/');
        String last = slash >= 0 ? p.substring(slash + 1) : p;
        String low = last.toLowerCase(Locale.ROOT);
        for (String ext : VIDEO_EXTS) {
            if (low.endsWith("." + ext)) return null; // already a file path
        }
        int ts = t.lastIndexOf('/');
        if (ts >= 0) t = t.substring(ts + 1);
        if (t.length() == 0) return null;
        // only rewrite when the title itself looks like a media file name
        String tlow = t.toLowerCase(Locale.ROOT);
        boolean titleIsMedia = false;
        for (String ext : VIDEO_EXTS) {
            if (tlow.endsWith("." + ext)) { titleIsMedia = true; break; }
        }
        if (!titleIsMedia) return null;
        String fixed = p + "/" + t;
        log("m8f path fix (dir -> file): " + p + " + " + t);
        return fixed;
    }

    /** Hook baf.e(...) so subtitle translation becomes progressive (current-time first). */
    private void installProgressiveHook() {
        try {
            Class<?> baf = Class.forName(Compat.name("translator"), false, appCl);
            Method target = null;
            Method[] ms = baf.getDeclaredMethods();
            for (Method m : ms) {
                if ("e".equals(m.getName()) && m.getParameterCount() == 4) {
                    target = m;
                    break;
                }
            }
            if (target == null) {
                log("hook baf.e: method not found");
                return;
            }
            target.setAccessible(true);
            hook(target).intercept(new XposedInterface.Hooker() {
                @Override
                public Object intercept(XposedInterface.Chain chain) throws Throwable {
                    try {
                        Object self = chain.getThisObject();
                        java.util.List<Object> args = chain.getArgs();
                        Object res = Progressive.tryHandle(self, args);
                        if (res != null) return res;
                    } catch (Throwable t) {
                        log("baf.e hook error: " + t);
                    }
                    return chain.proceed();
                }
            });
            log("hook installed: baf.e");
        } catch (Throwable t) {
            log("hook baf.e failed: " + t);
        }
    }

    /** Returns true if this click is intercepted (embedded subtitle extraction started). */
    private boolean handleTranslateClick(Object mvObj) throws Throwable {
        Object czb = getField(mvObj, "receiver");
        if (czb == null) {
            return false;
        }
        Object track = findSelectedSubtitle(czb);
        if (track == null) {
            return false;
        }
        Object external = getField(track, "r");
        if (Boolean.TRUE.equals(external)) {
            // Original flow already handles external subtitles (including its own errors).
            return false;
        }
        Context ctx = contextFrom(czb);
        if (ctx == null && appCtx == null) {
            log("no context available");
            return false;
        }
        if (ctx == null) ctx = appCtx;
        if (appCtx == null && ctx != null) appCtx = ctx;
        Compat.report();

        int trackId = ((Number) getField(track, "a")).intValue();
        int ffIndex = resolveFfIndex(track, trackId);
        String path = getMpvString("path");
        log("translate click: embedded track id=" + trackId
                + " ff=" + ffIndex
                + " codec=" + safeStr(getField(track, "t"))
                + " title=" + safeStr(getField(track, "d"))
                + " lang=" + safeStr(getField(track, "e"))
                + " path=" + path);
        if (ffIndex < 0) {
            toast(ctx, "未能确定内嵌字幕流索引");
            return true;
        }
        if (path == null || path.trim().length() == 0) {
            toast(ctx, "未获取到当前播放路径");
            return true;
        }
        if (!BUSY.compareAndSet(false, true)) {
            toast(ctx, "正在提取内嵌字幕，请稍候…");
            return true;
        }

        final Context fctx = ctx;
        final Object fczb = czb;
        final Object ftrack = track;
        final int ftrackId = trackId;
        final int fffIndex = ffIndex;
        final String fpath = path;
        final String langHint = strOrEmpty(getField(track, "e"));
        final String titleHint = strOrEmpty(getField(track, "d"));
        final String codecHint = strOrEmpty(getField(track, "t"));
        // Prefer the real WebDAV (etc.) URL + credentials over the app's local
        // proxy: proxy answers with Connection: close, so every Range request
        // would pay a fresh TLS handshake; direct keep-alive is ~10x faster.
        String directUrl = null;
        String directHeaders = null;
        try {
            String[] direct = Module.resolveDirect(fpath);
            if (direct != null) { directUrl = direct[0]; directHeaders = direct[1]; }
        } catch (Throwable t) {
            log("resolveDirect exception: " + t);
        }
        final String fDirectUrl = directUrl;
        final String fDirectHeaders = directHeaders;
        toast(fctx, "正在提取内嵌字幕…");

        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                String outPath = null;
                ParcelFileDescriptor pfd = null;
                try {
                    ensureHelper(fctx);
                    File dir = new File(fctx.getCacheDir(), "neosub");
                    if (!dir.exists()) dir.mkdirs();
                    File out = new File(dir, "embedded_" + ftrackId + "_" + fffIndex + "_" + System.currentTimeMillis() + ".srt");
                    outPath = out.getAbsolutePath();

                    String inPath = fpath;
                    String headers = null;
                    boolean smbRelay = false;
                    if (fDirectUrl != null) {
                        inPath = fDirectUrl;
                        headers = fDirectHeaders;
                    } else {
                        String[] relay = Module.resolveSmbRelay(fpath);
                        if (relay != null) {
                            inPath = relay[0];
                            headers = relay[1];
                            smbRelay = true;
                        } else {
                            headers = getMpvString("http-header-fields");
                            if (headers != null && headers.startsWith("[")) headers = null;
                        }
                    }
                    if (inPath.startsWith("content://")) {
                        pfd = fctx.getContentResolver().openFileDescriptor(Uri.parse(inPath), "r");
                        if (pfd == null) {
                            fail(fctx, "无法打开视频内容 URI");
                            return;
                        }
                        inPath = "/proc/self/fd/" + pfd.getFd();
                    }
                    log("extract target=" + inPath + " direct=" + (fDirectUrl != null) + " smbRelay=" + smbRelay);
                    long t0 = System.currentTimeMillis();
                    int n = ((Number) helperExtract.invoke(null, inPath, headers,
                            Integer.valueOf(fffIndex), langHint, titleHint, codecHint, outPath)).intValue();
                    long dt = System.currentTimeMillis() - t0;
                    long len = out.length();
                    String status = "";
                    if (helperStatus != null) {
                        try {
                            Object st = helperStatus.invoke(null);
                            if (st instanceof String) status = (String) st;
                        } catch (Throwable ignored) {
                        }
                    }
                    log("extract result=" + n + " bytes=" + len + " time=" + dt + "ms detail=" + status + " in=" + inPath);
                    if (n > 0 && len > 0) {
                        final String goodPath = outPath;
                        final Object fmv = mvObj;
                        new Handler(Looper.getMainLooper()).post(new Runnable() {
                            @Override
                            public void run() {
                                try {
                                    finishOnMain(fmv, fczb, ftrack, ftrackId, goodPath, fctx);
                                } finally {
                                    BUSY.set(false);
                                }
                            }
                        });
                    } else {
                        String em = extractError(n);
                        if (status.length() > 0) em = em + "：" + status;
                        fail(fctx, em);
                    }
                } catch (Throwable th) {
                    log("extract exception: " + th);
                    if (th.getMessage() != null && th.getMessage().contains("libneosubext")) {
                        fail(fctx, "加载原生提取库失败: " + th.getMessage());
                    } else {
                        fail(fctx, "提取内嵌字幕失败: " + th);
                    }
                } finally {
                    if (pfd != null) {
                        try { pfd.close(); } catch (Throwable ignored) {}
                    }
                    BUSY.set(false);
                }
            }
        }, "EtaNeoSubs-extract");
        t.setDaemon(true);
        t.start();
        return true;
    }

    private void finishOnMain(Object mvObj, Object czb, Object track, int trackId,
                              String path, Context ctx) {
        try {
            Object current = findSelectedSubtitle(czb);
            if (current == null) {
                toast(ctx, "当前没有选中的内嵌字幕");
                return;
            }
            int currentId = ((Number) getField(current, "a")).intValue();
            if (currentId != trackId) {
                toast(ctx, "字幕轨道已切换，请重新点击翻译");
                return;
            }
            Object oldExt = getField(current, "r");
            Object oldFile = getField(current, "s");
            try {
                setField(current, "r", Boolean.TRUE);
                setField(current, "s", path);
                log("temporarily marked track external -> " + path);
                toast(ctx, "内嵌字幕已提取，开始翻译");
                BYPASS.set(Boolean.TRUE);
                mvInvokeMethod.invoke(mvObj);
            } finally {
                BYPASS.remove();
                try {
                    setField(current, "r", oldExt);
                    setField(current, "s", oldFile);
                    log("restored track fields");
                } catch (Throwable t) {
                    log("restore track fields failed: " + t);
                }
            }
        } catch (Throwable t) {
            log("finishOnMain error: " + t);
            toast(ctx, "启动翻译失败: " + t);
        }
    }

    private Object findSelectedSubtitle(Object czb) throws Throwable {
        Object z1 = getField(czb, "Z1");
        if (z1 == null) return null;
        Object live = getField(z1, "a");
        if (live == null) return null;
        Object value = invokeNoArg(live, "getValue");
        if (!(value instanceof Iterable)) return null;
        List<Object> tracks = new ArrayList<Object>();
        for (Object o : (Iterable<?>) value) {
            if (o != null) tracks.add(o);
        }
        for (Object t : tracks) {
            int id = ((Number) getField(t, "a")).intValue();
            Object sel = czbO0.invoke(czb, id);
            if (sel instanceof Enum && "PRIMARY".equals(((Enum<?>) sel).name())) {
                return t;
            }
        }
        for (Object t : tracks) {
            int id = ((Number) getField(t, "a")).intValue();
            Object sel = czbO0.invoke(czb, id);
            if (sel instanceof Enum && "SECONDARY".equals(((Enum<?>) sel).name())) {
                return t;
            }
        }
        for (Object t : tracks) {
            if (Boolean.TRUE.equals(getField(t, "o"))) {
                return t;
            }
        }
        return null;
    }

    private int resolveFfIndex(Object track, int trackId) {
        // Prefer mpv's own track-list/<n>/ff-index (demuxer stream index).
        try {
            if (mpvInstance != null && mpvGetInt != null) {
                Object cntObj = mpvGetInt.invoke(mpvInstance, "track-list/count");
                if (cntObj instanceof Number) {
                    int count = ((Number) cntObj).intValue();
                    for (int i = 0; i < count; i++) {
                        Object idObj = mpvGetInt.invoke(mpvInstance, "track-list/" + i + "/id");
                        log("track-list/" + i + " id=" + idObj);
                        if (idObj instanceof Number && ((Number) idObj).intValue() == trackId) {
                            Object ffObj = mpvGetInt.invoke(mpvInstance, "track-list/" + i + "/ff-index");
                            log("ff-index=" + ffObj + " for track " + trackId);
                            if (ffObj instanceof Number) return ((Number) ffObj).intValue();
                        }
                    }
                }
            } else {
                log("mpv getPropertyInt unavailable");
            }
        } catch (Throwable t) {
            log("resolveFfIndex via mpv failed: " + t);
        }
        try {
            Object x = getField(track, "x");
            log("field x=" + x);
            if (x instanceof Number) {
                return ((Number) x).intValue();
            }
        } catch (Throwable ignored) {
        }
        return -1;
    }

    static final class ProxyStream {
        Object kna;
        Object ana;
        Object conn;
        String filePath;
        long total;
        String proto;
    }

    /** Look up the app's NetworkStreamingProxy stream for a local 127.0.0.1 URL. */
    static ProxyStream lookupProxyStream(String proxyPath) throws Throwable {
        if (proxyPath == null) return null;
        URI uri = new URI(proxyPath);
        String host = uri.getHost();
        if (host == null) return null;
        if (!(host.equals("127.0.0.1") || host.equals("localhost") || host.equals("::1"))) return null;
        String rawPath = uri.getRawPath();
        if (rawPath == null) return null;
        String[] segs = rawPath.split("/");
        if (segs.length < 3) return null;
        String streamId = segs[1];
        String fileName = segs[segs.length - 1];
        Class<?> kna = Class.forName(Compat.name("netcache"), false, appCl);
        java.lang.reflect.Field fr = kna.getDeclaredField("r");
        fr.setAccessible(true);
        Object inst = fr.get(null);
        if (inst == null) return null;
        java.lang.reflect.Field fi = kna.getDeclaredField("i");
        fi.setAccessible(true);
        Map<?, ?> map = (Map<?, ?>) fi.get(inst);
        if (map == null) return null;
        Object ana = map.get(streamId);
        if (ana == null) {
            for (Object v : map.values()) {
                String h = strOrEmpty(getField(v, "h"));
                String b = strOrEmpty(getField(v, "b"));
                if (streamId.equals(h) || b.endsWith("/" + fileName)) { ana = v; break; }
            }
        }
        if (ana == null) return null;
        Object conn = getField(ana, "a");
        String filePath = strOrEmpty(getField(ana, "b"));
        if (conn == null || filePath.length() == 0) return null;
        ProxyStream ps = new ProxyStream();
        ps.kna = inst;
        ps.ana = ana;
        ps.conn = conn;
        ps.filePath = filePath;
        Object d = getField(ana, "d");
        ps.total = d instanceof Number ? ((Number) d).longValue() : -1L;
        try {
            ps.proto = strOrEmpty(invokeNoArg(conn, "getProtocol"));
        } catch (Throwable t) {
            log("lookupProxyStream getProtocol failed: " + t);
            ps.proto = "";
        }
        return ps;
    }

    /** Map the app's local proxy URL back to the real network URL + auth headers. */
    static String[] resolveDirect(String proxyPath) throws Throwable {
        ProxyStream ps = lookupProxyStream(proxyPath);
        if (ps == null) return null;
        Object conn = ps.conn;
        String filePath = ps.filePath;
        // Only WebDAV connections can be mapped to a direct http(s) URL.
        // SMB / FTP go through the loopback range relay (SMB) or the app's
        // local proxy; they are not HTTP servers and cannot be fetched directly.
        String proto = ps.proto == null ? "" : ps.proto;
        boolean isWebdav = proto.equalsIgnoreCase("WEBDAV")
                || proto.toUpperCase(java.util.Locale.ROOT).endsWith(".WEBDAV");
        boolean protoUnknown = proto.length() == 0;
        if (!isWebdav) {
            if (!protoUnknown) {
                log("resolveDirect skipped: protocol=" + proto + " -> use local proxy/relay");
                return null;
            }
            // Protocol getter unavailable: fall back to port heuristic.
            int port = -1;
            Object p = invokeNoArg(conn, "getPort");
            if (p instanceof Number) port = ((Number) p).intValue();
            if (port == 445 || port == 139 || port == 21 || port == 990) {
                log("resolveDirect skipped: non-HTTP port " + port + " -> use local proxy/relay");
                return null;
            }
        }
        String url = null;
        try {
            Class<?> nd0 = Class.forName(Compat.name("neturl"), false, appCl);
            for (Method m : nd0.getDeclaredMethods()) {
                if (m.getName().equals("O0") && m.getParameterCount() == 2) {
                    m.setAccessible(true);
                    Object r = m.invoke(null, conn, filePath);
                    if (r instanceof String) { url = (String) r; break; }
                }
            }
        } catch (Throwable t) {
            log("nd0.O0 failed: " + t);
        }
        if (url == null) return null;
        String user = strOrEmpty(invokeNoArg(conn, "getUsername"));
        String pass = strOrEmpty(invokeNoArg(conn, "getPassword"));
        Object anon = invokeNoArg(conn, "isAnonymous");
        StringBuilder hd = new StringBuilder();
        if (!(anon instanceof Boolean && ((Boolean) anon).booleanValue())) {
            String cred = Base64.encodeToString((user + ":" + pass).getBytes("UTF-8"), Base64.NO_WRAP);
            hd.append("Authorization: Basic ").append(cred).append("\r\n");
        }
        String ua = strOrEmpty(invokeNoArg(conn, "getCustomUserAgent"));
        if (ua.length() == 0) ua = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
        hd.append("User-Agent: ").append(ua).append("\r\n");
        log("direct source url=" + url + " auth=" + (hd.indexOf("Authorization") >= 0));
        return new String[]{url, hd.toString()};
    }

    /**
     * SMB extraction relay: serves exact small Range reads straight from
     * NeoPlayer's smbj file handle on a loopback HTTP server (avoids the
     * proxy BlockCache pulling a 2-4 MB block per subtitle cue), and answers
     * the native extractor's multipart range batches in one request.
     * Returns {url, headers} or null (not SMB / relay unavailable).
     */
    static String[] resolveSmbRelay(String proxyPath) {
        try {
            ProxyStream ps = lookupProxyStream(proxyPath);
            if (ps == null) return null;
            String proto = ps.proto == null ? "" : ps.proto.toUpperCase(java.util.Locale.ROOT);
            if (!(proto.equals("SMB") || proto.endsWith(".SMB"))) return null;
            if (ps.total <= 0) {
                log("smb relay: unknown file size, skip relay");
                return null;
            }
            return SmbRangeServer.offer(appCl, ps.kna, ps.conn, ps.filePath, ps.total);
        } catch (Throwable t) {
            log("resolveSmbRelay exception: " + t);
            return null;
        }
    }

    private String getMpvString(String prop) {
        return mpvStr(prop);
    }

    // ---- helpers shared with Progressive ----
    static String mpvStr(String prop) {
        try {
            if (mpvInstance != null && mpvGetString != null) {
                Object v = mpvGetString.invoke(mpvInstance, prop);
                if (v instanceof String) return (String) v;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    static int mpvInt(String prop, int def) {
        try {
            if (mpvInstance != null && mpvGetInt != null) {
                Object v = mpvGetInt.invoke(mpvInstance, prop);
                if (v instanceof Number) return ((Number) v).intValue();
            }
        } catch (Throwable ignored) {
        }
        return def;
    }

    static double mpvDouble(String prop, double def) {
        try {
            if (mpvInstance != null && mpvGetDouble != null) {
                Object v = mpvGetDouble.invoke(mpvInstance, prop);
                if (v instanceof Number) return ((Number) v).doubleValue();
            }
        } catch (Throwable ignored) {
        }
        return def;
    }

    static void mpvCmd(String... args) {
        try {
            if (mpvInstance != null && mpvCommand != null && args != null) {
                mpvCommand.invoke(mpvInstance, (Object) args);
            }
        } catch (Throwable t) {
            logP("mpvCmd failed: " + t);
        }
    }

    static void toastStr(final Context ctx, final String msg) {
        if (ctx != null) {
            toast(ctx, msg);
        }
    }

    static void logP(String s) {
        log(s);
    }

    private void ensureHelper(Context ctx) throws Throwable {
        if (helperCls != null && helperExtract != null) return;
        ApplicationInfo mai = null;
        try { mai = getModuleApplicationInfo(); } catch (Throwable t) { log("getModuleApplicationInfo failed: " + t); }
        if (mai == null) throw new IllegalStateException("module ApplicationInfo null");
        String srcDir = mai.sourceDir;
        String moduleLibDir = mai.nativeLibraryDir;
        if (moduleLibDir == null || moduleLibDir.length() == 0) {
            moduleLibDir = new File(srcDir).getParentFile().getAbsolutePath() + "/lib/arm64";
        }
        String appLibDir = ctx.getApplicationInfo().nativeLibraryDir;
        String searchPath = moduleLibDir + (appLibDir != null ? ":" + appLibDir : "");
        File optDir = new File(ctx.getCacheDir(), "neosub_dex");
        if (!optDir.exists()) optDir.mkdirs();
        DexClassLoader cl = new DexClassLoader(srcDir, optDir.getAbsolutePath(), searchPath, appCl);
        Class<?> c = Class.forName("com.eta.neosubs.NativeExtract", true, cl);
        Method load = c.getMethod("load", String.class);
        String soPath = moduleLibDir + "/libneosubext.so";
        load.invoke(null, soPath);
        Method ex = c.getMethod("extractSubtitle", String.class, String.class, int.class, String.class, String.class, String.class, String.class);
        Method st = null;
        try { st = c.getMethod("lastStatus"); } catch (Throwable ignored) {}
        helperCls = c;
        helperExtract = ex;
        helperStatus = st;
        log("native helper loaded: so=" + soPath + " searchPath=" + searchPath);
    }

    private static String extractError(int code) {
        switch (code) {
            case 0: return "未提取到文本字幕（可能是图片字幕或格式不支持）";
            case -1: return "无法创建输出文件";
            case -2: return "这是图片字幕（PGS/VobSub），无法进行文本翻译";
            case -3: return "无法打开视频文件（网络或格式错误）";
            case -4: return "未找到对应的内嵌字幕流";
            case -5: return "该字幕格式没有可用解码器";
            case -6: return "字幕解码失败";
            case -7: return "无法加载应用的 FFmpeg 库";
            case -10: return "无法连接视频服务器";
            case -11: return "服务器不支持 HTTP Range，无法只取字幕索引";
            case -12: return "视频索引解析失败";
            case -13: return "视频缺少 Cues 索引，无法只读取字幕块";
            case -14: return "没有可提取的文本字幕轨";
            case -15: return "分片(fragmented) MP4 不支持仅取字幕样本";
            case -16: return "MP4 缺少 moov 索引";
            case -17: return "不支持的视频容器格式";
            case -18: return "字幕样本拉取失败";
            default: return "提取失败（错误码 " + code + "）";
        }
    }

    private static void fail(final Context ctx, final String msg) {
        BUSY.set(false);
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                toast(ctx, msg);
            }
        });
    }

    private static void toast(final Context ctx, final String msg) {
        try {
            new Handler(Looper.getMainLooper()).post(new Runnable() {
                @Override
                public void run() {
                    try {
                        Toast.makeText(ctx.getApplicationContext(), msg, Toast.LENGTH_SHORT).show();
                    } catch (Throwable ignored) {
                    }
                }
            });
        } catch (Throwable ignored) {
        }
    }

    private Context contextFrom(Object czb) {
        try {
            Object b = getField(czb, "b");
            if (b instanceof Context) return (Context) b;
        } catch (Throwable ignored) {
        }
        return appCtx;
    }

    private static Object getField(Object obj, String name) throws Throwable {
        Class<?> c = obj.getClass();
        while (c != null) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                return f.get(obj);
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchFieldException(name);
    }

    private static void setField(Object obj, String name, Object value) throws Throwable {
        Class<?> c = obj.getClass();
        while (c != null) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                f.set(obj, value);
                return;
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchFieldException(name);
    }

    private static Object invokeNoArg(Object obj, String name) throws Throwable {
        Class<?> c = obj.getClass();
        while (c != null) {
            try {
                Method m = c.getDeclaredMethod(name);
                m.setAccessible(true);
                return m.invoke(obj);
            } catch (NoSuchMethodException e) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchMethodException(name);
    }

    private static String strOrEmpty(Object o) {
        return o == null ? "" : String.valueOf(o);
    }

    private static String safeStr(Object o) {
        return o == null ? "null" : String.valueOf(o);
    }

    private static Context currentApplication() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object app = at.getMethod("currentApplication").invoke(null);
            return app instanceof Context ? (Context) app : null;
        } catch (Throwable t) {
            return null;
        }
    }

    static Context resolveAppCtx() {
        try {
            Class<?> helper = Class.forName("android.app.AndroidAppHelper");
            Object app = helper.getMethod("currentApplication").invoke(null);
            if (app instanceof Context) return (Context) app;
        } catch (Throwable ignored) {
        }
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object thread = at.getMethod("currentActivityThread").invoke(null);
            if (thread != null) {
                try {
                    Object app = at.getMethod("getApplication").invoke(thread);
                    if (app instanceof Context) return (Context) app;
                } catch (Throwable ignored) {
                }
                try {
                    Field f = at.getDeclaredField("mInitialApplication");
                    f.setAccessible(true);
                    Object app = f.get(thread);
                    if (app instanceof Context) return (Context) app;
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable ignored) {
        }
        return currentApplication();
    }

    static String moduleApkPath() {
        Module m = sInstance;
        if (m == null) return null;
        try {
            ApplicationInfo ai = m.getModuleApplicationInfo();
            if (ai != null && ai.sourceDir != null) return ai.sourceDir;
        } catch (Throwable t) {
            log("moduleApkPath failed: " + t);
        }
        return null;
    }

    static String moduleApkPathFallback() {
        Module m = sInstance;
        if (m == null) return null;
        try {
            ApplicationInfo ai = m.getModuleApplicationInfo();
            if (ai != null && ai.sourceDir != null) return ai.sourceDir;
        } catch (Throwable ignored) {}
        try {
            Context ctx = appCtx != null ? appCtx : resolveAppCtx();
            if (ctx != null) {
                android.content.pm.PackageManager pm = ctx.getPackageManager();
                ApplicationInfo ai = pm.getApplicationInfo("com.eta.neosubs", 0);
                if (ai != null && ai.sourceDir != null) return ai.sourceDir;
            }
        } catch (Throwable t) {
            log("moduleApkPathFallback failed: " + t);
        }
        return null;
    }

    static void log(String s) {
        Module m = sInstance;
        if (m != null) {
            try {
                m.log(Log.INFO, TAG, s);
            } catch (Throwable ignored) {
            }
        }
    }
}
