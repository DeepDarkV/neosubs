package com.eta.neosubs;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLDecoder;
import java.net.URLEncoder;
import java.nio.ByteBuffer;
import java.nio.charset.Charset;
import java.nio.charset.CodingErrorAction;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import dalvik.system.InMemoryDexClassLoader;

/**
 * Progressive (current-time-first) subtitle translation for NeoPlayer.
 *
 * Hooks baf.e(File, lang, callback, Continuation): instead of translating the
 * whole subtitle file before returning, it parses the SRT timeline, translates
 * the lines around the current playback position first, hands the partially
 * translated file back to the app so mpv adds/displays it right away, and then
 * keeps translating the remaining lines in the background while rewriting the
 * same file and calling mpv "sub-reload" to refresh the on-screen subtitle.
 */
final class Progressive {
    private static final String TAG = "EtaNeoSubs";

    // tuning
    private static final int INITIAL_LINES = 12;
    private static final long INITIAL_BUDGET_MS = 4500L;
    private static final int LLM_BATCH_LINES = 12;
    private static final int LLM_BATCH_MAX_CHARS = 1600;
    private static final long LINE_TIMEOUT_MS = 60000L;
    private static final long HTTP_CONNECT_MS = 20000L;
    private static final long HTTP_READ_MS = 60000L;
    private static final int MAX_CONSECUTIVE_FAILURES = 4;
    private static final int MAX_CONSECUTIVE_FALLBACKS = 8;
    private static final long RELOAD_MIN_INTERVAL_MS = 1000L;
    /** Reload once the subtitles already loaded by mpv run out within this window. */
    private static final long RELOAD_LEAD_MS = 6000L;

    private static volatile Session sCur;

    // ---- reflection cache ----
    private static volatile boolean sReflectDone;
    private static Object sSuspended;      // w23.a (COROUTINE_SUSPENDED)
    private static Object sEmptyCtx;       // yz4.a
    private static Class<?> sRy2;          // Continuation interface
    private static Method sResumeWith;     // ry2.resumeWith(Object)
    private static Method sHw4K;           // hw4.k(String, String, Continuation)
    private static Method sHw4G;           // hw4.g(String) static
    private static Method sHw4F;           // hw4.f(String) static
    private static Method sHw4J;           // hw4.j(izf) -> g1g
    private static java.lang.reflect.Constructor<?> sX9dCtor;
    private static java.lang.reflect.Constructor<?> sY9dCtor;
    private static Field sY9dField;
    private static java.lang.reflect.Constructor<?> sBoxCtor; // Ty2Box(ry2)
    private static Class<?> sHw4Cls;
    private static Class<?> sBafCls;

    private Progressive() {}

    // =====================================================================
    // SRT model
    // =====================================================================
    static final class Entry {
        long start;   // ms
        long end;     // ms
        String text;  // original text (may contain newlines and formatting tags)
        String trans; // translated text, null while pending
        boolean failed;
        boolean visible; // trans was present when mpv last loaded/reloaded the track
        // ---- formatting tags preserved from the source cue ----
        String plain;     // dialogue with all formatting tags stripped (used for translation/cache)
        String prefix;    // leading ASS override blocks, e.g. {\an8}
        String suffix;    // trailing ASS override blocks, e.g. {\i0}
        String wrapOpen;  // outer HTML-style formatting tags enclosing the whole cue, e.g. <font color="#ff0"><i>
        String wrapClose; // matching closing tags, e.g. </i></font>
    }

    // formatting markup recognized in SRT cues (HTML-style tags + ASS override blocks)
    private static final Pattern ASS_BLOCK_LEAD =
            Pattern.compile("^\\{\\\\[^}]*\\}");
    private static final Pattern ASS_BLOCK_TRAIL =
            Pattern.compile("\\{\\\\[^}]*\\}$");
    private static final Pattern HTML_TAG =
            Pattern.compile("(?i)^<\\s*(/?)\\s*(i|b|u|s|font)(?:\\s+[^>]*)?\\s*>");
    private static final Pattern HTML_TAG_TRAIL =
            Pattern.compile("(?i)</\\s*(i|b|u|s|font)\\s*>$");
    private static final Pattern STRIP_MARKUP =
            Pattern.compile("(?i)</?\\s*(?:i|b|u|s|font)(?:\\s+[^>]*)?\\s*>|<br\\s*/?>|\\{\\\\[^}]*\\}");
    private static final Pattern SCAN_TAG =
            Pattern.compile("(?i)</?\\s*(i|b|u|s|font)(?:\\s+[^>]*)?\\s*>");

    static final class Session {
        volatile boolean stop;
        Object hw4;
        Object cont;
        Object callback;
        Context ctx;
        Object czb;
        Object engineEnum;
        String engineName;
        String lang;
        String normLang;
        String srcPath;
        String videoPath;
        File outFile;
        List<Entry> entries;
        int total;
        int done;        // entries written (translated + kept-original fallbacks)
        int realDone;    // genuinely translated count
        long lastWrite;
        long lastReload;
        long lastCallback;
        int sid = -1;
        int consecutiveFailures;
        int fallbackStreak;
        volatile boolean resumed;
        boolean llm;
        long initialDeadline;
    }

    static final class Tr {
        final String text;
        final String err;
        Tr(String t, String e) { text = t; err = e; }
        static Tr ok(String t) { return new Tr(t == null ? "" : t, null); }
        static Tr err(String e) { return new Tr(null, e == null ? "error" : e); }
    }

    // =====================================================================
    // Entry point from Module hook on baf.e
    // =====================================================================
    static Object tryHandle(Object bafObj, List<Object> args) {
        if (args == null || args.size() < 4 || bafObj == null) return null;
        Object a0 = args.get(0);
        Object a1 = args.get(1);
        Object a2 = args.get(2);
        Object a3 = args.get(3);
        log("baf.e hook: args=" + args.size()
                + " a0=" + (a0 == null ? "null" : a0.getClass().getName())
                + " a1=" + (a1 == null ? "null" : a1.getClass().getName())
                + " a3=" + (a3 == null ? "null" : a3.getClass().getName()));
        if (!(a0 instanceof File) || !(a1 instanceof String) || a3 == null) return null;
        final File src = (File) a0;
        final String lang = (String) a1;
        if (lang.trim().length() == 0) return null;
        String lname = src.getName().toLowerCase(Locale.ROOT);
        if (!lname.endsWith(".srt")) return null;
        if (!src.exists() || src.length() <= 0 || src.length() > 8L * 1024 * 1024) return null;

        try {
            initReflect();
            Context ctx = null;
            try {
                Object c = getField(bafObj, "a");
                if (c instanceof Context) ctx = (Context) c;
            } catch (Throwable ignored) {}
            if (ctx == null) ctx = Module.appCtx;
            if (Module.appCtx == null && ctx != null) Module.appCtx = ctx;
            Compat.report();
            Object hw4 = getField(bafObj, "b");
            if (hw4 == null || ctx == null) return null;

            String content = readText(src);
            List<Entry> entries = parseSrt(content);
            if (entries == null || entries.isEmpty()) {
                log("progressive: parsed 0 entries from " + src.getName()
                        + " (chars=" + content.length()
                        + " arrows=" + countArrows(content) + "), fallback to app");
                return null;
            }

            Session s = new Session();
            s.hw4 = hw4;
            s.ctx = ctx;
            s.cont = a3;
            s.callback = a2;
            s.lang = lang;
            s.srcPath = src.getAbsolutePath();
            s.videoPath = Module.mpvStr("path");
            s.entries = entries;
            s.total = entries.size();
            s.czb = Module.lastCzb;

            s.engineEnum = currentEngine(hw4);
            if (s.engineEnum instanceof Enum) {
                s.engineName = ((Enum<?>) s.engineEnum).name();
            } else {
                s.engineName = "UNKNOWN";
            }
            s.llm = isLlmEngine(s.engineName);
            String norm = lang;
            try { norm = (String) sHw4G.invoke(null, lang); } catch (Throwable ignored) {}
            s.normLang = norm;
            // mimic app's translated file naming
            String safe = norm == null ? "lang" : norm.replaceAll("[^A-Za-z0-9_-]", "_");
            s.outFile = new File(ctx.getCacheDir(), "translated_" + safe + "_" + System.currentTimeMillis() + ".srt");

            log("progressive start: src=" + src.getName() + " lines=" + s.total
                    + " lang=" + lang + " norm=" + s.normLang + " engine=" + s.engineName
                    + " llm=" + s.llm + " out=" + s.outFile.getAbsolutePath());

            Session old = sCur;
            if (old != null) old.stop = true;
            sCur = s;

            Thread t = new Thread(new Runnable() {
                @Override public void run() {
                    runSession(s);
                }
            }, "EtaNeoSubs-prog");
            t.setDaemon(true);
            t.start();
            return sSuspended;
        } catch (Throwable t) {
            log("progressive tryHandle failed: " + t);
            return null;
        }
    }

    // =====================================================================
    // Session worker
    // =====================================================================
    private static void runSession(Session s) {
        try {
            // ---- initial batch around current playback position ----
            long cur = currentTimeMs();
            List<Integer> init = pickNext(s, cur, s.llm ? INITIAL_LINES : INITIAL_LINES);
            log("initial: time-pos=" + cur + "ms first=" + (init.isEmpty() ? -1 : init.get(0))
                    + " count=" + init.size());
            long t0 = System.currentTimeMillis();
            s.initialDeadline = t0 + INITIAL_BUDGET_MS;
            int cursor = 0;
            while (cursor < init.size() && !s.stop) {
                long elapsed = System.currentTimeMillis() - t0;
                if (cursor > 0 && elapsed >= INITIAL_BUDGET_MS) break;
                if (s.llm) {
                    // translate the whole initial window in one request (fast & keeps context)
                    List<Integer> batch = new ArrayList<Integer>();
                    int chars = 0;
                    for (int k = cursor; k < init.size(); k++) {
                        int idx = init.get(k);
                        Entry e = s.entries.get(idx);
                        String txt = prepText(e.text);
                        if (chars + txt.length() > LLM_BATCH_MAX_CHARS && !batch.isEmpty()) break;
                        batch.add(idx);
                        chars += txt.length();
                    }
                    if (batch.isEmpty()) break;
                    translateBatch(s, batch);
                    cursor += batch.size();
                } else {
                    translateBatch(s, init.subList(cursor, cursor + 1));
                    cursor++;
                }
            }
            if (s.stop) {
                log("progressive: stopped before initial resume");
                failResume(s, new RuntimeException("翻译已取消"));
                return;
            }
            if (s.realDone <= 0) {
                log("progressive: no initial lines translated, failing instead of loading empty srt");
                failResume(s, new RuntimeException("翻译服务暂时不可用，请稍后重试"));
                return;
            }
            flush(s, true);

            // ---- resume app continuation with the partial file ----
            final Session fs = s;
            new Handler(Looper.getMainLooper()).post(new Runnable() {
                @Override public void run() {
                    try {
                        if (!fs.resumed) {
                            fs.resumed = true;
                            // baf.e is a suspend fun returning Result<File>; the app's
                            // state machine unboxes the resumed value with
                            // `check-cast y9d; iget-object .a`, so pass a y9d box.
                            Object boxed = sY9dCtor.newInstance(fs.outFile);
                            sResumeWith.invoke(fs.cont, boxed);
                            log("progressive: resumed continuation with " + fs.outFile.getName()
                                    + " (done=" + fs.done + "/" + fs.total + ")");
                            Module.toastStr(fs.ctx, "已优先翻译当前片段（" + fs.done + " 条），后台继续翻译剩余字幕");
                        }
                    } catch (Throwable t) {
                        log("progressive: resume failed: " + t);
                    }
                }
            });
            postProgress(s, true);

            // ---- background: keep translating ahead of playback ----
            long lastPosCheck = 0;
            while (!s.stop) {
                if (s.done >= s.total) break;
                if (System.currentTimeMillis() - lastPosCheck > 1500) {
                    lastPosCheck = System.currentTimeMillis();
                    String p = Module.mpvStr("path");
                    if (s.videoPath != null && p != null && !s.videoPath.equals(p)) {
                        log("progressive: video path changed, stopping session");
                        break;
                    }
                }
                cur = currentTimeMs();
                List<Integer> idxs = pickNext(s, cur, s.llm ? LLM_BATCH_LINES : 1);
                if (idxs == null || idxs.isEmpty()) break;
                if (s.llm) {
                    List<Integer> batch = new ArrayList<Integer>();
                    int chars = 0;
                    for (int k = 0; k < idxs.size(); k++) {
                        int idx = idxs.get(k);
                        Entry e = s.entries.get(idx);
                        String txt = prepText(e.text);
                        if (chars + txt.length() > LLM_BATCH_MAX_CHARS && !batch.isEmpty()) break;
                        // don't skip too far from the current time
                        if (batch.size() >= 1 && e.start - cur > 90000L) break;
                        batch.add(idx);
                        chars += txt.length();
                    }
                    if (batch.isEmpty()) batch = idxs.subList(0, 1);
                    translateBatch(s, batch);
                } else {
                    translateBatch(s, idxs.subList(0, 1));
                }
                flush(s, false);
                postProgress(s, false);
                if (s.consecutiveFailures >= MAX_CONSECUTIVE_FAILURES
                        || s.fallbackStreak >= MAX_CONSECUTIVE_FALLBACKS) {
                    log("progressive: too many failures (fail=" + s.consecutiveFailures
                            + " fallbackStreak=" + s.fallbackStreak + "), aborting background");
                    Module.toastStr(s.ctx, "字幕翻译中断：翻译服务连续失败，剩余字幕未翻译");
                    break;
                }
            }

            flush(s, true);
            postProgress(s, true);
            final boolean complete = s.done >= s.total;
            log("progressive done: done=" + s.done + "/" + s.total + " complete=" + complete
                    + " stop=" + s.stop);
            if (complete && !s.stop) {
                // Full subtitle is ready: copy it next to the source video as
                // "<video base>.<lang>.srt" (WebDAV PUT for network sources,
                // plain file write for local ones).
                String savedName = null;
                String saveErr = null;
                try {
                    savedName = saveFinalSubtitle(s);
                } catch (Throwable t) {
                    saveErr = String.valueOf(t.getMessage() != null ? t.getMessage() : t);
                    log("save final subtitle failed: " + t);
                }
                final String fsaved = savedName;
                final String ferr = saveErr;
                new Handler(Looper.getMainLooper()).post(new Runnable() {
                    @Override public void run() {
                        try {
                            Module.toastStr(fs.ctx, "字幕翻译完成（全部 " + fs.total + " 条）");
                            setCzbDone(fs);
                            if (fsaved != null) {
                                Module.toastStr(fs.ctx, "已保存到源视频目录：" + fsaved);
                                log("save final subtitle ok: " + fsaved);
                            } else if (ferr != null) {
                                Module.toastStr(fs.ctx, "保存到视频目录失败：" + shortStr(ferr));
                                log("save final subtitle error: " + shortStr(ferr));
                            }
                        } catch (Throwable t) { log("finish ui failed: " + t); }
                    }
                });
            }
        } catch (Throwable t) {
            log("progressive session error: " + t);
            failResume(s, t);
        }
    }

    private static void failResume(final Session s, Throwable t) {
        if (s.resumed) return;
        s.resumed = true;
        final String msg = t == null ? "翻译失败" : String.valueOf(t.getMessage() != null ? t.getMessage() : t);
        log("progressive failResume: " + msg);
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override public void run() {
                try {
                    Object failure = sX9dCtor.newInstance(new RuntimeException(msg));
                    Object boxed = sY9dCtor.newInstance(failure);
                    sResumeWith.invoke(s.cont, boxed);
                } catch (Throwable tt) {
                    log("failResume invoke failed: " + tt);
                }
            }
        });
    }

    // =====================================================================
    // priority picking: current time first, forward first, then backfill
    // =====================================================================
    private static List<Integer> pickNext(Session s, long curMs, int maxN) {
        List<Integer> out = new ArrayList<Integer>();
        int n = s.entries.size();
        if (n == 0 || maxN <= 0) return out;
        long cur = curMs < 0 ? 0 : curMs;
        // anchor: first entry whose end >= cur
        int anchor = n;
        for (int i = 0; i < n; i++) {
            if (s.entries.get(i).end >= cur) { anchor = i; break; }
        }
        // forward
        for (int i = anchor; i < n && out.size() < maxN; i++) {
            Entry e = s.entries.get(i);
            if (e.trans != null || e.failed) continue;
            out.add(i);
        }
        // backfill: nearest before the anchor, going backwards
        if (out.isEmpty()) {
            for (int i = Math.min(anchor, n) - 1; i >= 0 && out.size() < maxN; i--) {
                Entry e = s.entries.get(i);
                if (e.trans != null || e.failed) continue;
                out.add(i);
            }
        }
        return out;
    }

    // =====================================================================
    // translation
    // =====================================================================
    private static void translateBatch(Session s, List<Integer> idxs) {
        if (idxs == null || idxs.isEmpty()) return;
        // first serve entries already present in app's in-memory cache
        List<Integer> pending = new ArrayList<Integer>();
        for (int k = 0; k < idxs.size(); k++) {
            int idx = idxs.get(k);
            Entry e = s.entries.get(idx);
            if (e.trans != null || e.failed) continue;
            String cached = cacheLookup(s, plainOf(e));
            if (cached != null) {
                e.trans = applyFormat(e, cached);
                s.done++;
                s.realDone++;
                s.fallbackStreak = 0;
                continue;
            }
            pending.add(idx);
        }
        if (pending.isEmpty()) return;

        boolean anyOk = false;
        if (s.llm) {
            if (translateLlmBatch(s, pending)) {
                anyOk = true;
                pending.clear();
            }
        }
        if (!pending.isEmpty()) {
            for (int k = 0; k < pending.size(); k++) {
                int idx = pending.get(k);
                if (s.stop) return;
                // during the initial phase, once at least one line is ready and the
                // budget is used up, hand the partial result back to the app instead
                // of grinding through the whole initial window line by line
                if (s.done > 0 && !s.resumed && System.currentTimeMillis() > s.initialDeadline) {
                    log("initial budget hit during line fallback, deferring remaining " + (pending.size() - k) + " lines");
                    return;
                }
                Entry e = s.entries.get(idx);
                if (e.trans != null || e.failed) continue;
                String srcPlain = plainOf(e);
                Tr r = callHw4K(s, srcPlain);
                if (r.err == null && validResult(r.text, srcPlain)) {
                    e.trans = applyFormat(e, cleanTrans(r.text));
                    cacheStore(s, srcPlain, e.trans);
                    s.done++;
                    s.realDone++;
                    s.consecutiveFailures = 0;
                    s.fallbackStreak = 0;
                    anyOk = true;
                } else {
                    String msg = r.err != null ? r.err : "empty result";
                    log("line " + idx + " failed: " + msg);
                    // retry once for single-line failure
                    Tr r2 = callHw4K(s, srcPlain);
                    if (r2.err == null && validResult(r2.text, srcPlain)) {
                        e.trans = applyFormat(e, cleanTrans(r2.text));
                        cacheStore(s, srcPlain, e.trans);
                        s.done++;
                        s.realDone++;
                        s.consecutiveFailures = 0;
                        s.fallbackStreak = 0;
                        anyOk = true;
                    } else if (s.llm) {
                        e.failed = true;
                        s.consecutiveFailures++;
                    } else {
                        // Non-LLM engines (ML Kit offline, Bing, Google...):
                        // an engine reply that is empty / identical / punctuation
                        // only is normal for sound cues like "[ Electricity crackles ]"
                        // or "♪". Keep the source line so the assembled SRT stays
                        // complete instead of dropping the cue. A long streak of
                        // these means the engine itself is down -> abort.
                        String msg2 = r2.err != null ? r2.err : "empty result";
                        e.trans = e.text;
                        s.done++;
                        s.consecutiveFailures = 0;
                        s.fallbackStreak++;
                        anyOk = true;
                        log("line " + idx + " untranslatable (" + msg2 + "), kept original; streak="
                                + s.fallbackStreak);
                    }
                }
            }
        } else if (s.llm) {
            // translateLlmBatch already updated counters
            anyOk = true;
        }
        if (!anyOk) {
            // batch made no progress
            if (s.llm) s.consecutiveFailures++;
        }
    }

    /** Direct LLM batch translation with numbered prompt; returns true if all lines translated. */
    private static boolean translateLlmBatch(Session s, List<Integer> idxs) {
        try {
            Object cfg = sHw4J.invoke(s.hw4, s.engineEnum);
            if (cfg == null) return false;
            String base = str(getField(cfg, "a"));
            String model = str(getField(cfg, "b"));
            String key = str(getField(cfg, "c"));
            if (key.length() == 0 || base.length() == 0) {
                log("llm batch: missing endpoint/key");
                return false;
            }
            String url = base;
            while (url.endsWith("/")) url = url.substring(0, url.length() - 1);
            if (!url.endsWith("/chat/completions")) url = url + "/chat/completions";

            StringBuilder prompt = new StringBuilder();
            prompt.append("You are an expert movie subtitle translator. Translate the following numbered lines accurately into ")
                    .append(s.normLang).append(".\n");
            prompt.append("Strict Output Format: [index] translated_text (one line per item, no other words):\n");
            prompt.append("Formatting: keep every formatting tag in the source line exactly as written — ")
                    .append("HTML-style tags like <i>...</i>, <b>, <u>, <font color=...> and ASS override blocks like {\\an8} — ")
                    .append("do not translate, rename, reorder or drop them; translate only the dialogue text between tags.\n\n");
            for (int k = 0; k < idxs.size(); k++) {
                Entry e = s.entries.get(idxs.get(k));
                prompt.append("[").append(k + 1).append("] ").append(prepText(e.text)).append("\n");
            }
            JSONObject body = new JSONObject();
            body.put("model", model);
            body.put("temperature", 0.1);
            JSONArray msgs = new JSONArray();
            JSONObject msg = new JSONObject();
            msg.put("role", "user");
            msg.put("content", prompt.toString());
            msgs.put(msg);
            body.put("messages", msgs);

            HttpResp hr = httpPostJson(url, key, body.toString());
            if (hr.code < 200 || hr.code >= 300) {
                log("llm batch http " + hr.code + " body=" + shortStr(hr.body));
                return false;
            }
            String content = "";
            try {
                JSONObject jo = new JSONObject(hr.body);
                JSONArray choices = jo.optJSONArray("choices");
                if (choices != null && choices.length() > 0) {
                    JSONObject c0 = choices.optJSONObject(0);
                    if (c0 != null) {
                        JSONObject m = c0.optJSONObject("message");
                        if (m != null) content = m.optString("content", "");
                    }
                }
            } catch (Throwable t) {
                log("llm batch json parse failed: " + t);
                return false;
            }
            content = stripThink(content);
            Map<Integer, String> parsed = parseNumbered(content);
            if (parsed.size() != idxs.size()) {
                log("llm batch parse mismatch: got=" + parsed.size() + " expected=" + idxs.size()
                        + " raw=" + shortStr(content));
                return false;
            }
            boolean changed = false;
            for (int k = 0; k < idxs.size(); k++) {
                int idx = idxs.get(k);
                String tr = parsed.get(k + 1);
                if (tr == null) return false;
                Entry e = s.entries.get(idx);
                String srcPlain = plainOf(e);
                if (!validResult(tr, srcPlain)) tr = srcPlain; // keep something rather than nothing
                e.trans = applyFormat(e, cleanTrans(tr));
                cacheStore(s, srcPlain, e.trans);
                s.done++;
                s.realDone++;
                changed = true;
            }
            if (changed) s.consecutiveFailures = 0;
            log("llm batch ok: " + idxs.size() + " lines, done=" + s.done + "/" + s.total);
            return true;
        } catch (Throwable t) {
            log("llm batch exception: " + t);
            return false;
        }
    }

    private static Map<Integer, String> parseNumbered(String content) {
        Map<Integer, String> map = new HashMap<Integer, String>();
        if (content == null) return map;
        Pattern p = Pattern.compile("^\\[(\\d+)\\]\\s*(.*)$");
        String[] lines = content.replace("\r\n", "\n").replace('\r', '\n').split("\n");
        for (int i = 0; i < lines.length; i++) {
            String l = lines[i].trim();
            if (l.length() == 0) continue;
            if (l.startsWith("```")) continue;
            Matcher m = p.matcher(l);
            if (m.matches()) {
                try {
                    int idx = Integer.parseInt(m.group(1));
                    map.put(Integer.valueOf(idx), m.group(2).trim());
                } catch (Throwable ignored) {}
            }
        }
        return map;
    }

    private static String stripThink(String s) {
        if (s == null) return "";
        String r = s.replaceAll("(?s)<think>.*?</think>", "");
        r = r.trim();
        // strip surrounding code fences
        if (r.startsWith("```")) {
            int nl = r.indexOf('\n');
            if (nl > 0) r = r.substring(nl + 1);
            int end = r.lastIndexOf("```");
            if (end >= 0) r = r.substring(0, end);
            r = r.trim();
        }
        return r;
    }

    /** Single-string translation via the app's own engine wrapper (hw4.k). */
    private static Tr callHw4K(final Session s, String text) {
        Object hw4Obj = s != null ? s.hw4 : null;
        String lang = s != null ? s.lang : "zh";
        if (hw4Obj == null) return Tr.err("no hw4");
        try {
            initReflect();
            final CountDownLatch latch = new CountDownLatch(1);
            final Object[] resultBox = new Object[1];
            Object proxy = Proxy.newProxyInstance(Module.appCl, new Class<?>[]{sRy2}, new InvocationHandler() {
                @Override public Object invoke(Object p, Method m, Object[] a) {
                    String n = m.getName();
                    if (m.getParameterCount() == 0 && "getContext".equals(n)) {
                        return sEmptyCtx;
                    }
                    if ("resumeWith".equals(n)) {
                        synchronized (resultBox) { resultBox[0] = (a != null && a.length > 0) ? a[0] : null; }
                        latch.countDown();
                        return null;
                    }
                    if ("toString".equals(n)) return "EtaNeoSubsCont";
                    if ("hashCode".equals(n)) return Integer.valueOf(System.identityHashCode(p));
                    if ("equals".equals(n)) return Boolean.valueOf(p == (a != null && a.length > 0 ? a[0] : null));
                    return null;
                }
            });
            Object cont = newTy2Box(proxy, (s != null && s.ctx != null) ? s.ctx : Module.appCtx);
            Object ret = sHw4K.invoke(hw4Obj, text, lang, cont);
            if (ret == sSuspended) {
                if (!latch.await(LINE_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                    return Tr.err("timeout");
                }
                Object v;
                synchronized (resultBox) { v = resultBox[0]; }
                return unwrap(v);
            }
            return unwrap(ret);
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause() != null ? ite.getCause() : ite;
            return Tr.err(String.valueOf(c.getMessage() != null ? c.getMessage() : c));
        } catch (Throwable t) {
            return Tr.err(String.valueOf(t));
        }
    }

    private static Tr unwrap(Object v) {
        if (v == null) return Tr.ok("");
        if (v instanceof String) return Tr.ok((String) v);
        String cn = v.getClass().getName();
        if ("y9d".equals(cn)) {
            try { return unwrap(sY9dField.get(v)); } catch (Throwable t) { return Tr.err("unwrap y9d: " + t); }
        }
        if ("x9d".equals(cn)) {
            try {
                Object th = getField(v, "a");
                String msg = th instanceof Throwable ? String.valueOf(((Throwable) th).getMessage()) : String.valueOf(th);
                return Tr.err(msg);
            } catch (Throwable t) {
                return Tr.err("error");
            }
        }
        return Tr.ok(String.valueOf(v));
    }

    // =====================================================================
    // cache (app's hw4.e ConcurrentHashMap)
    // =====================================================================
    private static ConcurrentHashMap cacheMap(Session s) {
        try {
            Object m = getField(s.hw4, "e");
            if (m instanceof ConcurrentHashMap) return (ConcurrentHashMap) m;
        } catch (Throwable ignored) {}
        return null;
    }

    private static String cacheKey(Session s, String text) {
        String norm = text;
        try { norm = (String) sHw4F.invoke(null, text); } catch (Throwable ignored) {}
        return s.engineName + ":" + s.normLang + ":" + norm;
    }

    private static String cacheLookup(Session s, String text) {
        ConcurrentHashMap m = cacheMap(s);
        if (m == null) return null;
        try {
            Object v = m.get(cacheKey(s, text));
            if (v instanceof String && validResult((String) v, text)) return cleanTrans((String) v);
        } catch (Throwable ignored) {}
        return null;
    }

    private static void cacheStore(Session s, String text, String trans) {
        ConcurrentHashMap m = cacheMap(s);
        if (m == null || trans == null) return;
        try { m.put(cacheKey(s, text), trans); } catch (Throwable ignored) {}
    }

    // =====================================================================
    // helpers: formatting tag preservation
    // =====================================================================

    /** Dialogue text without markup, used for translation requests and cache keys. */
    private static String plainOf(Entry e) {
        if (e == null) return "";
        if (e.plain != null && e.plain.length() > 0) return e.plain;
        return collapseWs(stripMarkup(e.text == null ? "" : e.text));
    }

    private static String collapseWs(String s) {
        if (s == null) return "";
        return s.replace('\r', ' ').replace('\n', ' ').replaceAll("\\s+", " ").trim();
    }

    private static String stripMarkup(String s) {
        if (s == null) return "";
        String t = s.replaceAll("(?i)<br\\s*/?>", " ");
        return STRIP_MARKUP.matcher(t).replaceAll("");
    }

    /**
     * Split a cue into plain dialogue plus the source formatting that can be
     * re-applied to a translated line: leading/trailing ASS override blocks
     * (e.g. {\an8}) and outer HTML-style tags wrapping the whole cue
     * (e.g. <i>...</i> or <font color="#ff0"><i>...</i></font>).
     */
    private static void analyzeMarkup(Entry e) {
        String raw = e.text == null ? "" : e.text;
        String s = raw.replace("\r\n", "\n").replace('\r', '\n').trim();
        StringBuilder pre = new StringBuilder();
        StringBuilder suf = new StringBuilder();
        while (true) {
            Matcher m = ASS_BLOCK_LEAD.matcher(s);
            if (!m.find()) break;
            pre.append(m.group());
            s = s.substring(m.end()).trim();
        }
        while (true) {
            Matcher m = ASS_BLOCK_TRAIL.matcher(s);
            if (!m.find()) break;
            suf.insert(0, m.group());
            s = s.substring(0, m.start()).trim();
        }
        String core = s;
        StringBuilder opens = new StringBuilder();
        StringBuilder closes = new StringBuilder();
        // peel matching outer pairs: <i><b>Hello</b></i> -> <i><b> + </b></i>
        while (true) {
            Matcher mo = HTML_TAG.matcher(s);
            if (!mo.find() || "/".equals(mo.group(1))) break;
            String openTag = mo.group();
            String name = mo.group(2).toLowerCase(Locale.ROOT);
            String rest = s.substring(mo.end()).trim();
            Matcher mc = HTML_TAG_TRAIL.matcher(rest);
            if (!mc.find() || !mc.group(1).equalsIgnoreCase(name)) break;
            opens.append(openTag);
            closes.insert(0, mc.group());
            s = rest.substring(0, mc.start()).trim();
        }
        if (opens.length() == 0) s = core;
        String plain = collapseWs(stripMarkup(s));
        if (plain.length() == 0) {
            plain = collapseWs(stripMarkup(raw));
            if (plain.length() == 0) plain = collapseWs(raw);
            opens.setLength(0);
            closes.setLength(0);
        }
        e.plain = plain;
        e.prefix = pre.toString();
        e.suffix = suf.toString();
        e.wrapOpen = opens.toString();
        e.wrapClose = closes.toString();
    }

    /**
     * Re-apply the source cue's formatting around a translated line.
     * Deterministic for outer wrapper / ASS positioning tags; inner tags kept
     * by the LLM are also balanced so a dropped closing tag cannot leak style
     * into following cues.
     */
    private static String applyFormat(Entry e, String trans) {
        String t = trans == null ? "" : trans.trim();
        if (e == null) return t;
        String pre = e.prefix == null ? "" : e.prefix;
        String suf = e.suffix == null ? "" : e.suffix;
        String wo = e.wrapOpen == null ? "" : e.wrapOpen;
        String wc = e.wrapClose == null ? "" : e.wrapClose;
        if (pre.length() > 0 && t.startsWith(pre)) {
            t = t.substring(pre.length()).trim();
        }
        if (suf.length() > 0 && t.endsWith(suf)) {
            t = t.substring(0, t.length() - suf.length()).trim();
        }
        if (wo.length() > 0 && wc.length() > 0
                && t.startsWith(wo) && t.endsWith(wc)
                && t.length() >= wo.length() + wc.length()) {
            t = t.substring(wo.length(), t.length() - wc.length()).trim();
        }
        t = balanceTags(t);
        if (t.length() == 0) return "";
        return pre + wo + t + wc + suf;
    }

    /** Drop stray closing tags and auto-close unmatched opening tags. */
    private static String balanceTags(String s) {
        if (s == null || s.length() == 0) return "";
        Matcher m = SCAN_TAG.matcher(s);
        StringBuilder out = new StringBuilder();
        List<String> stack = new ArrayList<String>();
        int last = 0;
        while (m.find()) {
            out.append(s.substring(last, m.start()));
            last = m.end();
            String tag = m.group();
            String name = m.group(1).toLowerCase(Locale.ROOT);
            boolean closing = tag.substring(1).trim().startsWith("/");
            if (closing) {
                int pos = stack.lastIndexOf(name);
                if (pos >= 0) {
                    while (stack.size() - 1 > pos) {
                        String n = stack.remove(stack.size() - 1);
                        out.append("</").append(n).append(">");
                    }
                    stack.remove(stack.size() - 1);
                    out.append(tag);
                }
                // stray closing tag: drop it
            } else {
                stack.add(name);
                out.append(tag);
            }
        }
        out.append(s.substring(last));
        for (int i = stack.size() - 1; i >= 0; i--) {
            out.append("</").append(stack.get(i)).append(">");
        }
        return out.toString();
    }

    // =====================================================================
    // helpers: validity/format
    // =====================================================================
    private static String prepText(String text) {
        if (text == null) return "";
        String t = text.replace("\r\n", " ").replace('\n', ' ').replace('\r', ' ');
        t = t.replaceAll("\\s+", " ").trim();
        return t;
    }

    private static boolean validResult(String r, String src) {
        if (r == null) return false;
        String t = r.trim();
        if (t.length() == 0) return false;
        // punctuation-only output is treated as invalid
        boolean anyLetter = false;
        for (int i = 0; i < t.length(); i++) {
            Character c = t.charAt(i);
            if (Character.isLetterOrDigit(c) || (c >= 0x4E00 && c <= 0x9FFF)) { anyLetter = true; break; }
        }
        return anyLetter;
    }

    private static String cleanTrans(String r) {
        if (r == null) return "";
        return r.replace("\r\n", "\n").replace('\r', '\n').trim();
    }

    // =====================================================================
    // SRT parse / write
    // =====================================================================
    private static List<Entry> parseSrt(String content) {
        List<Entry> out = new ArrayList<Entry>();
        if (content == null) return out;
        if (content.length() > 0 && content.charAt(0) == '\uFEFF') content = content.substring(1);
        String norm = content.replace("\r\n", "\n").replace('\r', '\n');
        String[] lines = norm.split("\n", -1);
        int i = 0;
        while (i < lines.length) {
            String line = lines[i].trim();
            if (line.length() == 0) { i++; continue; }
            if (isDigits(line) && i + 1 < lines.length && lines[i + 1].contains("-->")) {
                i++;
                line = lines[i].trim();
            }
            if (!line.contains("-->")) { i++; continue; }
            int arrow = line.indexOf("-->");
            String left = line.substring(0, arrow).trim();
            String right = line.substring(arrow + 3).trim();
            int sp = right.indexOf(' ');
            if (sp > 0) right = right.substring(0, sp);
            long st = parseTime(left);
            long en = parseTime(right);
            i++;
            StringBuilder txt = new StringBuilder();
            while (i < lines.length) {
                String l = lines[i];
                if (l.trim().length() == 0) { i++; break; }
                if (l.contains("-->") && txt.length() > 0) break;
                if (l.contains("-->")) break;
                if (txt.length() > 0) txt.append('\n');
                txt.append(l.trim());
                i++;
            }
            String text = txt.toString().trim();
            if (st >= 0 && en >= 0 && text.length() > 0) {
                Entry e = new Entry();
                e.start = st;
                e.end = en;
                e.text = text;
                analyzeMarkup(e);
                out.add(e);
            }
        }
        return out;
    }

    private static int countArrows(String s) {
        int n = 0, from = 0;
        while (s != null) {
            int p = s.indexOf("-->", from);
            if (p < 0) break;
            n++;
            from = p + 3;
        }
        return n;
    }

    private static boolean isDigits(String s) {
        if (s.length() == 0) return false;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    private static long parseTime(String s) {
        try {
            s = s.trim();
            String[] p = s.split(":");
            long ms;
            if (p.length == 3) {
                ms = (Long.parseLong(p[0].trim()) * 3600L + Long.parseLong(p[1].trim()) * 60L) * 1000L;
                ms += parseSecMs(p[2].trim());
            } else if (p.length == 2) {
                ms = Long.parseLong(p[0].trim()) * 60L * 1000L + parseSecMs(p[1].trim());
            } else {
                ms = parseSecMs(s);
            }
            return ms;
        } catch (Throwable t) {
            return -1;
        }
    }

    private static long parseSecMs(String s) {
        s = s.trim().replace(',', '.');
        int dot = s.indexOf('.');
        if (dot < 0) return Long.parseLong(s) * 1000L;
        long sec = Long.parseLong(s.substring(0, dot));
        String frac = s.substring(dot + 1);
        while (frac.length() < 3) frac = frac + "0";
        if (frac.length() > 3) frac = frac.substring(0, 3);
        return sec * 1000L + Long.parseLong(frac);
    }

    private static String fmtTs(long ms) {
        if (ms < 0) ms = 0;
        long h = ms / 3600000L; ms %= 3600000L;
        long m = ms / 60000L; ms %= 60000L;
        long s = ms / 1000L; ms %= 1000L;
        return String.format(Locale.US, "%02d:%02d:%02d,%03d", h, m, s, ms);
    }

    private static String buildSrt(Session s) {
        StringBuilder sb = new StringBuilder();
        int n = 0;
        for (int i = 0; i < s.entries.size(); i++) {
            Entry e = s.entries.get(i);
            if (e.trans == null) continue;
            n++;
            sb.append(n).append('\n');
            sb.append(fmtTs(e.start)).append(" --> ").append(fmtTs(e.end)).append('\n');
            sb.append(e.trans).append("\n\n");
        }
        return sb.toString();
    }

    private static void writeOut(Session s) throws Exception {
        String data = buildSrt(s);
        File target = s.outFile;
        File dir = target.getParentFile();
        if (dir != null && !dir.exists()) dir.mkdirs();
        File tmp = new File(dir, target.getName() + ".tmp");
        FileOutputStream fos = new FileOutputStream(tmp);
        try {
            fos.write(data.getBytes("UTF-8"));
            fos.flush();
            try { fos.getFD().sync(); } catch (Throwable ignored) {}
        } finally {
            try { fos.close(); } catch (Throwable ignored) {}
        }
        if (!tmp.renameTo(target)) {
            if (target.exists()) target.delete();
            if (!tmp.renameTo(target)) {
                // last resort: overwrite in place
                FileOutputStream fos2 = new FileOutputStream(target);
                try { fos2.write(data.getBytes("UTF-8")); fos2.flush(); } finally { fos2.close(); }
                tmp.delete();
            }
        }
    }

    /**
     * NeoPlayer shows a second on-screen subtitle line when a secondary track
     * is selected (mpv secondary-sid). mpv has a separate visibility switch
     * for it which some builds/states leave at "no", in which case checking
     * both tracks only shows the primary one. Force it back on whenever we
     * touch the subtitle track so dual subtitles keep working.
     */
    private static void ensureSecondaryVisible() {
        try {
            String v = Module.mpvStr("secondary-sub-visibility");
            if (!"yes".equals(v)) {
                Module.mpvCmd("set", "secondary-sub-visibility", "yes");
            }
        } catch (Throwable ignored) {
        }
    }

    private static void flush(Session s, boolean force) {
        ensureSecondaryVisible();
        long now = System.currentTimeMillis();
        if (!force && now - s.lastWrite < 700L) return;
        try {
            writeOut(s);
            s.lastWrite = now;
            log("progressive write: done=" + s.done + "/" + s.total + " force=" + force);
        } catch (Throwable t) {
            log("progressive write failed: " + t);
            return;
        }
        if (!s.resumed) {
            // The app is handed this exact file as the subtitle track, so the
            // entries in it are what mpv will display.
            markVisible(s);
            return;
        }
        if (force || shouldReloadNow(s)) {
            reload(s, force);
        }
    }

    private static void markVisible(Session s) {
        for (int i = 0; i < s.entries.size(); i++) {
            Entry e = s.entries.get(i);
            if (e.trans != null) e.visible = true;
        }
    }

    /**
     * Cache completed lines and reload mpv only when the subtitles it already
     * has loaded are about to run out (or already left a gap) at the playback
     * position. Reloading after every batch tears down and redraws the
     * on-screen subtitle, which shows up as continuous flicker.
     *
     * Looks for the earliest translated line mpv does not have yet: once the
     * playhead is within RELOAD_LEAD_MS of that line's start, one reload
     * publishes every cached line at once.
     */
    private static boolean shouldReloadNow(Session s) {
        long cur = currentTimeMs();
        if (cur < 0) return true;
        List<Entry> es = s.entries;
        for (int i = 0; i < es.size(); i++) {
            Entry e = es.get(i);
            if (e.end < cur) continue;
            if (e.trans != null && !e.visible) {
                long at = e.start < cur ? cur : e.start;
                return at - cur <= RELOAD_LEAD_MS;
            }
        }
        return false;
    }

    // =====================================================================
    // mpv track reload
    // =====================================================================
    private static int findSid(Session s, int attempts, long sleepMs) {
        String target = s.outFile.getAbsolutePath();
        String targetName = s.outFile.getName();
        for (int a = 0; a < attempts; a++) {
            try {
                int cnt = Module.mpvInt("track-list/count", 0);
                for (int i = 0; i < cnt; i++) {
                    String fn = Module.mpvStr("track-list/" + i + "/external-filename");
                    if (fn == null || fn.length() == 0) continue;
                    if (fn.equals(target) || fn.endsWith("/" + targetName) || fn.endsWith(targetName)) {
                        int id = Module.mpvInt("track-list/" + i + "/id", -1);
                        if (id >= 0) return id;
                    }
                }
            } catch (Throwable t) {
                log("findSid error: " + t);
            }
            if (s.stop || a + 1 >= attempts) break;
            try { Thread.sleep(sleepMs); } catch (InterruptedException ie) { break; }
        }
        return -1;
    }

    private static void reload(Session s, boolean force) {
        ensureSecondaryVisible();
        long now = System.currentTimeMillis();
        if (!force && now - s.lastReload < RELOAD_MIN_INTERVAL_MS) return;
        if (s.sid < 0) {
            s.sid = findSid(s, force ? 3 : 1, 300L);
        }
        s.lastReload = now;
        if (s.sid >= 0) {
            Module.mpvCmd("sub-reload", String.valueOf(s.sid));
            markVisible(s);
            log("progressive reload sid=" + s.sid + " done=" + s.done + "/" + s.total);
        } else {
            log("progressive reload skipped: sid not found yet (done=" + s.done + "/" + s.total + ")");
        }
    }

    // =====================================================================
    // mpv current time
    // =====================================================================
    private static long currentTimeMs() {
        try {
            double d = Module.mpvDouble("time-pos", Double.NaN);
            if (!Double.isNaN(d) && d >= 0) return (long) (d * 1000.0);
        } catch (Throwable ignored) {}
        try {
            String s = Module.mpvStr("time-pos");
            if (s != null) {
                double d = Double.parseDouble(s.trim());
                if (d >= 0 && !Double.isNaN(d)) return (long) (d * 1000.0);
            }
        } catch (Throwable ignored) {}
        return -1;
    }

    // =====================================================================
    // UI helpers
    // =====================================================================
    private static Method callbackMethod(Class<?> c) {
        Method[] ms = c.getMethods();
        for (int i = 0; i < ms.length; i++) {
            Method m = ms[i];
            if (m.getParameterCount() == 3 && "n".equals(m.getName())
                    && m.getReturnType() == Object.class) {
                return m;
            }
        }
        for (int i = 0; i < ms.length; i++) {
            Method m = ms[i];
            if (m.getParameterCount() == 3 && m.getReturnType() == Object.class
                    && !"invoke".equals(m.getName()) && !"equals".equals(m.getName())) {
                return m;
            }
        }
        return null;
    }

    private static void postProgress(final Session s, final boolean force) {
        if (s.callback == null) return;
        long now = System.currentTimeMillis();
        if (!force && now - s.lastCallback < 900L) return;
        s.lastCallback = now;
        final int done = s.done;
        final int total = s.total;
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override public void run() {
                try {
                    Method m = callbackMethod(s.callback.getClass());
                    if (m == null) return;
                    float f = total > 0 ? Math.min(1f, done / (float) total) : 0f;
                    m.invoke(s.callback, Float.valueOf(f), Integer.valueOf(done), Integer.valueOf(total));
                } catch (Throwable t) {
                    // quiet
                }
            }
        });
    }

    /** After background finishes: set status text back to "Subtitle translation complete". */
    private static void setCzbDone(Session s) {
        Object czb = s.czb != null ? s.czb : Module.lastCzb;
        if (czb == null) return;
        try {
            Object c5 = getField(czb, "C5");
            if (c5 != null) {
                String done = null;
                try { done = s.ctx.getString(0x7f1300bd); } catch (Throwable ignored) {}
                if (done != null) setKveString(c5, done);
            }
            Object b5 = getField(czb, "B5");
            if (b5 != null) {
                try {
                    Method m = b5.getClass().getMethod("m", Object.class, Object.class);
                    m.invoke(b5, null, Float.valueOf(1f));
                } catch (Throwable ignored) {}
            }
        } catch (Throwable t) {
            log("setCzbDone failed: " + t);
        }
    }

    private static void setKveString(Object kve, String value) {
        try {
            Method[] ms = kve.getClass().getMethods();
            for (int i = 0; i < ms.length; i++) {
                Method m = ms[i];
                if ("l".equals(m.getName()) && m.getParameterCount() == 1) {
                    m.invoke(kve, value);
                    return;
                }
            }
        } catch (Throwable ignored) {}
    }

    // =====================================================================
    // HTTP
    // =====================================================================
    static final class HttpResp {
        int code;
        String body;
    }

    private static HttpResp httpPostJson(String url, String key, String body) throws Exception {
        HttpResp r = new HttpResp();
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setConnectTimeout((int) HTTP_CONNECT_MS);
            conn.setReadTimeout((int) HTTP_READ_MS);
            conn.setRequestMethod("POST");
            conn.setDoOutput(true);
            conn.setRequestProperty("Content-Type", "application/json");
            conn.setRequestProperty("Authorization", "Bearer " + key);
            conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
            byte[] out = body.getBytes("UTF-8");
            OutputStream os = conn.getOutputStream();
            try {
                os.write(out);
                os.flush();
            } finally {
                try { os.close(); } catch (Throwable ignored) {}
            }
            r.code = conn.getResponseCode();
            InputStream is = r.code >= 200 && r.code < 400 ? conn.getInputStream() : conn.getErrorStream();
            r.body = is == null ? "" : readAll(is);
        } finally {
            if (conn != null) {
                try { conn.disconnect(); } catch (Throwable ignored) {}
            }
        }
        return r;
    }

    private static String readAll(InputStream is) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        int n;
        while ((n = is.read(buf)) > 0) bos.write(buf, 0, n);
        try { is.close(); } catch (Throwable ignored) {}
        return new String(bos.toByteArray(), "UTF-8");
    }

    // =====================================================================
    // save completed subtitle next to the source video
    // =====================================================================
    private static final Pattern ILLEGAL_NAME_CHARS = Pattern.compile("[\\\\/:*?\"<>|\\u0000-\\u001F]");

    /** Returns the saved file name, or null if not applicable; throws on write failure. */
    private static String saveFinalSubtitle(Session s) throws Exception {
        if (s == null || s.outFile == null || !s.outFile.exists()) return null;
        if (s.done < s.total) return null;
        byte[] data = readAllFile(s.outFile);
        if (data.length == 0) return null;
        String langTag = sanitizeLangTag(s.normLang != null && s.normLang.length() > 0 ? s.normLang : s.lang);
        String videoPath = s.videoPath;
        log("save final: video=" + videoPath + " lang=" + langTag + " bytes=" + data.length);
        if (videoPath == null || videoPath.length() == 0) {
            throw new IllegalStateException("没有源视频路径");
        }
        String directUrl = null;
        String directHeaders = null;
        if (videoPath.startsWith("http://") || videoPath.startsWith("https://")) {
            try {
                String[] d = Module.resolveDirect(videoPath);
                if (d != null) {
                    directUrl = d[0];
                    directHeaders = d[1];
                    log("save final: direct url=" + directUrl);
                }
            } catch (Throwable t) {
                log("save final: resolveDirect failed: " + t);
            }
        }
        if (directUrl != null && (directUrl.startsWith("http://") || directUrl.startsWith("https://"))) {
            return putToWebDav(directUrl, directHeaders, data, langTag);
        }
        if (directUrl != null) {
            throw new IllegalStateException("暂不支持写回该协议: " + schemeOf(directUrl));
        }
        if (videoPath.startsWith("/")) {
            File vf = new File(videoPath);
            File dir = vf.getParentFile();
            if (dir == null || !dir.isDirectory()) throw new IllegalStateException("视频目录不可用");
            String name = buildSubtitleName(stripExtension(vf.getName()), langTag);
            File target = new File(dir, name);
            FileOutputStream fos = new FileOutputStream(target);
            try {
                fos.write(data);
                fos.flush();
            } finally {
                try { fos.close(); } catch (Throwable ignored) {}
            }
            return name;
        }
        if (videoPath.startsWith("content://")) {
            throw new IllegalStateException("content:// 视频暂不支持写回源目录");
        }
        log("save final: no writable video location, skipped");
        return null;
    }

    private static String putToWebDav(String directUrl, String headers, byte[] data, String langTag) throws Exception {
        String clean = directUrl;
        int q = clean.indexOf('?');
        if (q >= 0) clean = clean.substring(0, q);
        int slash = clean.lastIndexOf('/');
        if (slash < 0) throw new IllegalStateException("无法解析视频 URL");
        String dirPart = clean.substring(0, slash + 1);
        String rawName = clean.substring(slash + 1);
        String decoded;
        try {
            decoded = URLDecoder.decode(rawName.replace("+", "%2B"), "UTF-8");
        } catch (Throwable t) {
            decoded = rawName;
        }
        String base = stripExtension(decoded);
        String name = buildSubtitleName(base, langTag);
        String encoded = URLEncoder.encode(name, "UTF-8").replace("+", "%20");
        String targetUrl = dirPart + encoded;
        log("save final: PUT " + targetUrl + " (" + data.length + " bytes)");
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(targetUrl).openConnection();
            conn.setConnectTimeout((int) HTTP_CONNECT_MS);
            conn.setReadTimeout((int) HTTP_READ_MS);
            conn.setRequestMethod("PUT");
            conn.setDoOutput(true);
            conn.setFixedLengthStreamingMode(data.length);
            if (headers != null) {
                String[] lines = headers.replace("\r\n", "\n").split("\n");
                for (int i = 0; i < lines.length; i++) {
                    String l = lines[i];
                    int c = l.indexOf(':');
                    if (c <= 0) continue;
                    String k = l.substring(0, c).trim();
                    String v = l.substring(c + 1).trim();
                    if (k.length() > 0) conn.setRequestProperty(k, v);
                }
            }
            if (conn.getRequestProperty("User-Agent") == null) {
                conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
            }
            conn.setRequestProperty("Content-Type", "application/x-subrip; charset=utf-8");
            OutputStream os = conn.getOutputStream();
            try {
                os.write(data);
                os.flush();
            } finally {
                try { os.close(); } catch (Throwable ignored) {}
            }
            int code = conn.getResponseCode();
            InputStream is = (code >= 200 && code < 300) ? conn.getInputStream() : conn.getErrorStream();
            String body = "";
            if (is != null) {
                try { body = readAll(is); } catch (Throwable ignored) {}
            }
            log("save final: PUT response " + code + " " + shortStr(body));
            if (code >= 200 && code < 300) return name;
            throw new IllegalStateException("视频目录写入被拒绝（HTTP " + code + "）");
        } finally {
            if (conn != null) {
                try { conn.disconnect(); } catch (Throwable ignored) {}
            }
        }
    }

    private static String schemeOf(String url) {
        int i = url.indexOf("://");
        return i > 0 ? url.substring(0, i) : url;
    }

    private static String stripExtension(String name) {
        if (name == null) return "subtitle";
        int d = name.lastIndexOf('.');
        if (d > 0) return name.substring(0, d);
        return name;
    }

    private static String sanitizeLangTag(String tag) {
        String t = tag == null ? "" : tag.trim().toLowerCase(Locale.ROOT);
        t = t.replaceAll("[^a-z0-9_-]", "");
        if (t.length() > 16) t = t.substring(0, 16);
        return t.length() == 0 ? "und" : t;
    }

    private static String buildSubtitleName(String videoBase, String langTag) {
        String b = videoBase == null ? "" : videoBase;
        b = ILLEGAL_NAME_CHARS.matcher(b).replaceAll("_");
        while (b.endsWith(".") || b.endsWith(" ")) b = b.substring(0, b.length() - 1);
        if (b.length() == 0) b = "subtitle";
        return b + "." + langTag + ".srt";
    }

    private static byte[] readAllFile(File f) throws Exception {
        FileInputStream fis = new FileInputStream(f);
        try {
            return readAllBytes(fis, (int) f.length());
        } finally {
            try { fis.close(); } catch (Throwable ignored) {}
        }
    }

    // =====================================================================
    // file text read / decode
    // =====================================================================
    private static String readText(File f) throws Exception {
        FileInputStream fis = new FileInputStream(f);
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try {
            byte[] buf = new byte[16384];
            int n;
            while ((n = fis.read(buf)) > 0) bos.write(buf, 0, n);
        } finally {
            try { fis.close(); } catch (Throwable ignored) {}
        }
        return decode(bos.toByteArray());
    }

    private static String decode(byte[] b) {
        if (b.length >= 3 && (b[0] & 0xFF) == 0xEF && (b[1] & 0xFF) == 0xBB && (b[2] & 0xFF) == 0xBF) {
            return new String(b, 3, b.length - 3, Charset.forName("UTF-8"));
        }
        if (b.length >= 2 && (b[0] & 0xFF) == 0xFF && (b[1] & 0xFF) == 0xFE) {
            return new String(b, 2, b.length - 2, Charset.forName("UTF-16LE"));
        }
        if (b.length >= 2 && (b[0] & 0xFF) == 0xFE && (b[1] & 0xFF) == 0xFF) {
            return new String(b, 2, b.length - 2, Charset.forName("UTF-16BE"));
        }
        String s = strictDecode(b, "UTF-8");
        if (s != null) return s;
        // Invalid UTF-8 bytes (some MKV tracks carry stray binary bytes such as
        // "\x83\x05\xc6" between cues).  A lossy UTF-8 decode keeps every valid
        // character and newline intact, so prefer it whenever the result still
        // looks like SRT.  Never let UTF-16 mis-decode a single-byte text file.
        String lossy = new String(b, Charset.forName("UTF-8"));
        if (looksLikeSrt(lossy)) return lossy;
        s = strictDecode(b, "GBK");
        if (s != null && looksLikeSrt(s)) return s;
        s = strictDecode(b, "GB18030");
        if (s != null && looksLikeSrt(s)) return s;
        s = strictDecode(b, "UTF-16LE");
        if (s != null && looksLikeSrt(s)) return s;
        s = strictDecode(b, "UTF-16BE");
        if (s != null && looksLikeSrt(s)) return s;
        s = strictDecode(b, "GBK");
        if (s != null) return s;
        s = strictDecode(b, "GB18030");
        if (s != null) return s;
        s = strictDecode(b, "UTF-16LE");
        if (s != null && looksLikeText(s)) return s;
        return lossy;
    }

    private static boolean looksLikeSrt(String s) {
        return s != null && s.indexOf("-->") >= 0;
    }

    private static String strictDecode(byte[] b, String cs) {
        try {
            return Charset.forName(cs).newDecoder()
                    .onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT)
                    .decode(ByteBuffer.wrap(b)).toString();
        } catch (Throwable t) {
            return null;
        }
    }

    private static boolean looksLikeText(String s) {
        int letters = 0;
        for (int i = 0; i < s.length(); i++) {
            if (Character.isLetterOrDigit(s.charAt(i))) letters++;
        }
        return letters > 3;
    }

    // =====================================================================
    // engine helpers
    // =====================================================================
    private static boolean isLlmEngine(String name) {
        if (name == null) return false;
        return name.equals("DEEPSEEK") || name.equals("QWEN") || name.equals("GLM")
                || name.equals("GROQ") || name.equals("OPENAI") || name.equals("CUSTOM");
    }

    private static Object currentEngine(Object hw4Obj) throws Throwable {
        Object sj = getField(hw4Obj, "a");
        Object az = getField(sj, "L");
        return invokeNoArg(az, "c");
    }

    // =====================================================================
    // ty2 box (concrete ContinuationImpl subclass loaded in app classloader)
    // =====================================================================
    private static byte[] readAllBytes(InputStream is, int hint) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream(hint > 0 ? hint : 8192);
        byte[] buf = new byte[8192];
        int n;
        while ((n = is.read(buf)) > 0) bos.write(buf, 0, n);
        return bos.toByteArray();
    }

    private static Object newTy2Box(Object completion, Context ctx0) throws Throwable {
        if (sBoxCtor == null) {
            synchronized (Progressive.class) {
                if (sBoxCtor == null) {
                    Context ctx = ctx0 != null ? ctx0 : Module.appCtx;
                    String apk = Module.moduleApkPath();
                    if (apk == null) apk = Module.moduleApkPathFallback();
                    if (ctx == null || apk == null) {
                        throw new IllegalStateException("no module apk/ctx (ctx=" + ctx + " apk=" + apk + ")");
                    }
                    // Android 14+ rejects loading dex from a writable path
                    // (SecurityException: Writable dex file ... is not allowed),
                    // so load the box dex straight from memory instead.
                    ZipFile zf = new ZipFile(apk);
                    byte[] dex;
                    try {
                        ZipEntry en = zf.getEntry("assets/box.dex");
                        if (en == null) throw new IllegalStateException("assets/box.dex missing in module apk");
                        InputStream is = zf.getInputStream(en);
                        try {
                            dex = readAllBytes(is, (int) Math.max(16, en.getSize()));
                        } finally {
                            try { is.close(); } catch (Throwable ignored) {}
                        }
                    } finally {
                        try { zf.close(); } catch (Throwable ignored) {}
                    }
                    InMemoryDexClassLoader dcl = new InMemoryDexClassLoader(
                            ByteBuffer.wrap(dex), Module.appCl);
                    Class<?> c = Class.forName("etaTy2Box", true, dcl);
                    Class<?> ry = Class.forName(Compat.name("cont"), false, Module.appCl);
                    java.lang.reflect.Constructor<?> ct = c.getConstructor(ry);
                    ct.setAccessible(true);
                    sBoxCtor = ct;
                    log("ty2 box ready: " + c.getName() + " super=" + c.getSuperclass());
                }
            }
        }
        return sBoxCtor.newInstance(completion);
    }

    // =====================================================================
    // reflection init
    // =====================================================================
    private static synchronized void initReflect() throws Throwable {
        if (sReflectDone) return;
        ClassLoader cl = Module.appCl;
        if (cl == null) throw new IllegalStateException("no classloader");
        sRy2 = Class.forName(Compat.name("cont"), false, cl);
        sResumeWith = sRy2.getMethod("resumeWith", Object.class);
        sHw4Cls = Class.forName(Compat.name("transrepo"), false, cl);
        Class<?> ty2Cls = Class.forName(Compat.name("contimpl"), false, cl);
        sHw4K = sHw4Cls.getMethod("k", String.class, String.class, ty2Cls);
        sHw4G = sHw4Cls.getMethod("g", String.class);
        sHw4F = sHw4Cls.getMethod("f", String.class);
        Method j = null;
        Method[] ms = sHw4Cls.getMethods();
        for (int i = 0; i < ms.length; i++) {
            if ("j".equals(ms[i].getName()) && ms[i].getParameterCount() == 1) { j = ms[i]; break; }
        }
        if (j == null) throw new NoSuchMethodException("hw4.j");
        sHw4J = j;
        sHw4K.setAccessible(true);
        sHw4J.setAccessible(true);
        sSuspended = Class.forName(Compat.name("suspended"), false, cl).getField("a").get(null);
        sEmptyCtx = Class.forName(Compat.name("emptyctx"), false, cl).getField("a").get(null);
        Class<?> x9d = Class.forName(Compat.name("resultfail"), false, cl);
        sX9dCtor = x9d.getConstructor(Throwable.class);
        Class<?> y9d = Class.forName(Compat.name("resultsuccess"), false, cl);
        sY9dField = y9d.getField("a");
        sY9dField.setAccessible(true);
        sY9dCtor = y9d.getDeclaredConstructor(Object.class);
        sY9dCtor.setAccessible(true);
        sBafCls = Class.forName(Compat.name("translator"), false, cl);
        sReflectDone = true;
        log("progressive reflect ready");
    }

    // generic reflection utils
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

    private static String str(Object o) { return o == null ? "" : String.valueOf(o); }

    private static String shortStr(String s) {
        if (s == null) return "null";
        s = s.replace('\n', ' ').replace('\r', ' ');
        return s.length() > 300 ? s.substring(0, 300) + "…" : s;
    }

    private static void log(String s) {
        Module.logP(s);
    }
}
