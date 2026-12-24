package com.eta.neosubs;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.ThreadFactory;

/**
 * Tiny loopback HTTP range server that serves bytes for an SMB-backed stream
 * directly through NeoPlayer's own smbj session pool with small per-range
 * reads.
 *
 * Why: NeoPlayer's NetworkStreamingProxy (kna) serves Range requests out of
 * its BlockCache, whose block size is 2 MB (4 MB for files > 2 GB).  An MKV
 * subtitle extraction needs one ~4 KB read per cue and the cues are spread
 * across the whole movie, so every cue ended up pulling a fresh 2-3 MB block
 * over SMB (600+ cues => 1+ GB read, ~20 s).  Going straight to the smbj File
 * handle reads exactly the requested bytes (plus the small SMB header) and
 * also lets us answer the native extractor's multipart/byteranges batches in
 * one request.
 *
 * All SMBI classes are reached via reflection through NeoPlayer's classloader
 * because they are bundled in the target APK (and the obfuscated session pool
 * class names come from Compat).
 */
public final class SmbRangeServer {
    private static SmbRangeServer instance;

    private final int port;
    private final ServerSocket server;
    private final Map<String, Session> sessions = new ConcurrentHashMap<String, Session>();
    /** Parallel small-read workers: hide SMB round-trip / disk seek latency. */
    private static final ExecutorService READ_POOL = Executors.newFixedThreadPool(32, new ThreadFactory() {
        @Override
        public Thread newThread(Runnable r) {
            Thread t = new Thread(r, "EtaNeoSubs-smb-read");
            t.setDaemon(true);
            return t;
        }
    });

    private static final class Session {
        final ClassLoader cl;
        final Object diskShare;
        final String share;
        final String path;
        final long total;
        final long created;

        Session(ClassLoader cl, Object diskShare, String share, String path, long total) {
            this.cl = cl;
            this.diskShare = diskShare;
            this.share = share;
            this.path = path;
            this.total = total;
            this.created = System.currentTimeMillis();
        }
    }

    private SmbRangeServer() throws IOException {
        ServerSocket ss = new ServerSocket(0, 64, InetAddress.getByName("127.0.0.1"));
        this.server = ss;
        this.port = ss.getLocalPort();
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                acceptLoop();
            }
        }, "EtaNeoSubs-smb-relay");
        t.setDaemon(true);
        t.start();
    }

    private static synchronized SmbRangeServer ensureServer() throws IOException {
        if (instance == null) instance = new SmbRangeServer();
        return instance;
    }

    /**
     * Register an SMB file for the relay and return {url, headers}.  Must be
     * called on a background thread (binds a loopback socket and talks to the
     * smbj session pool; normally the pool/session/share already exist because
     * the file is being played).
     */
    static String[] offer(ClassLoader cl, Object knaInst, Object conn, String filePath, long total)
            throws Throwable {
        if (cl == null || knaInst == null || conn == null || filePath == null) return null;
        SmbRangeServer srv = ensureServer();

        Object pair = invokeKnaResolve(knaInst, conn, filePath);
        if (pair == null) {
            Module.log("smb relay: kna.v returned null");
            return null;
        }
        String share = str(getField(pair, "a"));
        String path = str(getField(pair, "b"));
        if (share.length() == 0 || path.length() == 0) {
            Module.log("smb relay: bad share/path share=" + share + " path=" + path);
            return null;
        }
        Object disk = getDiskShare(cl, conn, share);
        if (disk == null) {
            Module.log("smb relay: no DiskShare for share=" + share);
            return null;
        }
        String token = Long.toHexString(System.nanoTime()) + Integer.toHexString(System.identityHashCode(conn));
        Session session = new Session(cl, disk, share, path, total);
        srv.sessions.put(token, session);
        // Drop stale sessions (kept only for the lifetime of an extraction).
        long now = System.currentTimeMillis();
        for (Map.Entry<String, Session> e : srv.sessions.entrySet()) {
            if (e.getValue() != session && now - e.getValue().created > 10 * 60 * 1000L) {
                srv.sessions.remove(e.getKey());
            }
        }
        String url = "http://127.0.0.1:" + srv.port + "/" + token;
        Module.log("smb relay ready: share=" + share + " path=" + path + " total=" + total + " url=" + url);
        return new String[]{url, ""};
    }

    private void acceptLoop() {
        while (true) {
            try {
                final Socket sock = server.accept();
                Thread t = new Thread(new Runnable() {
                    @Override
                    public void run() {
                        serve(sock);
                    }
                }, "EtaNeoSubs-smb-relay-conn");
                t.setDaemon(true);
                t.start();
            } catch (Throwable t) {
                try { Thread.sleep(200); } catch (InterruptedException ignored) {}
            }
        }
    }

    private void serve(Socket sock) {
        Object file = null;
        Session session = null;
        Method readMethod = null;
        try {
            sock.setSoTimeout(120000);
            sock.setTcpNoDelay(true);
            InputStream in = new BufferedInputStream(sock.getInputStream(), 16384);
            OutputStream out = sock.getOutputStream();
            while (true) {
                String head = readHeaderBlock(in);
                if (head == null) break;
                String requestLine = head;
                int nl = head.indexOf("\r\n");
                if (nl >= 0) requestLine = head.substring(0, nl);
                String[] rp = requestLine.split(" ");
                if (rp.length < 2 || !rp[0].equals("GET")) {
                    writeSimple(out, 400, "Bad Request");
                    break;
                }
                String target = rp[1];
                int q = target.indexOf('?');
                if (q >= 0) target = target.substring(0, q);
                String token = target.startsWith("/") ? target.substring(1) : target;
                Session ss = sessions.get(token);
                if (ss == null) {
                    writeSimple(out, 404, "Not Found");
                    break;
                }
                if (session != ss) {
                    closeQuietly(file);
                    file = null;
                    session = ss;
                    readMethod = null;
                }
                String range = findHeader(head, "range");
                if (range == null) {
                    writeSimple(out, 416, "Range Required");
                    break;
                }
                if (file == null) {
                    file = openFile(ss);
                    if (file == null) {
                        writeSimple(out, 500, "SMB Open Failed");
                        break;
                    }
                    readMethod = file.getClass().getMethod("read", byte[].class, long.class, int.class, int.class);
                }
                if (!handleRange(ss, file, readMethod, range, out)) break;
            }
        } catch (Throwable t) {
            // Idle timeout / client closed / SMB error: just drop this connection.
        } finally {
            closeQuietly(file);
            try { sock.close(); } catch (Throwable ignored) {}
        }
    }

    /** Returns true if the connection can serve another request. */
    private boolean handleRange(Session ss, Object file, Method readMethod, String range,
                                OutputStream out) throws Exception {
        long t0 = System.currentTimeMillis();
        String spec = range.trim();
        if (!spec.toLowerCase(Locale.ROOT).startsWith("bytes=")) {
            writeSimple(out, 416, "Bad Range");
            return false;
        }
        spec = spec.substring(6).trim();
        String[] parts = spec.split(",");
        List<long[]> ranges = new ArrayList<long[]>();
        for (String p : parts) {
            String one = p.trim();
            int dash = one.indexOf('-');
            if (dash <= 0) continue;
            long start;
            long end;
            try {
                start = Long.parseLong(one.substring(0, dash).trim());
                String es = one.substring(dash + 1).trim();
                end = es.length() == 0 ? ss.total - 1 : Long.parseLong(es);
            } catch (NumberFormatException e) {
                return false;
            }
            if (start < 0 || start >= ss.total) return false;
            if (end >= ss.total) end = ss.total - 1;
            if (end < start) return false;
            if (end - start > (128L << 20)) return false;
            ranges.add(new long[]{start, end});
        }
        if (ranges.isEmpty()) return false;

        // Read the requested bytes first so a transient SMB failure can be
        // retried by the native client (connection simply gets dropped).
        // Multiple ranges are fetched in parallel on a shared pool: a 24-range
        // batch is 24 random HDD reads, issuing them one by one only keeps 12
        // requests in flight across all native workers.
        List<byte[]> datas = new ArrayList<byte[]>(ranges.size());
        long totalBytes = 0;
        if (ranges.size() == 1) {
            long[] r = ranges.get(0);
            datas.add(readRange(file, readMethod, r[0], (int) (r[1] - r[0] + 1)));
            totalBytes = datas.get(0).length;
        } else {
            List<Future<byte[]>> futures = new ArrayList<Future<byte[]>>(ranges.size());
            for (final long[] r : ranges) {
                final Object ffile = file;
                final Method fread = readMethod;
                final int want = (int) (r[1] - r[0] + 1);
                futures.add(READ_POOL.submit(new Callable<byte[]>() {
                    @Override
                    public byte[] call() throws Exception {
                        return readRange(ffile, fread, r[0], want);
                    }
                }));
            }
            for (Future<byte[]> fu : futures) {
                byte[] buf;
                try {
                    buf = fu.get();
                } catch (Exception e) {
                    throw new IOException("SMB parallel read failed: " + e);
                }
                datas.add(buf);
                totalBytes += buf.length;
            }
        }

        if (ranges.size() == 1) {
            long[] r = ranges.get(0);
            byte[] data = datas.get(0);
            StringBuilder h = new StringBuilder();
            h.append("HTTP/1.1 206 Partial Content\r\n");
            h.append("Content-Type: application/octet-stream\r\n");
            h.append("Accept-Ranges: bytes\r\n");
            h.append("Content-Range: bytes ").append(r[0]).append('-')
                    .append(r[0] + data.length - 1).append('/').append(ss.total).append("\r\n");
            h.append("Content-Length: ").append(data.length).append("\r\n");
            h.append("Connection: keep-alive\r\n\r\n");
            out.write(h.toString().getBytes("ISO-8859-1"));
            out.write(data);
            out.flush();
            Module.log("smb relay: range " + r[0] + "+" + data.length + " time="
                    + (System.currentTimeMillis() - t0) + "ms");
            return true;
        }

        String boundary = "neosub" + Long.toHexString(System.nanoTime());
        ByteArrayOutputStream body = new ByteArrayOutputStream((int) totalBytes + 1024 * ranges.size());
        for (int i = 0; i < ranges.size(); i++) {
            long[] r = ranges.get(i);
            byte[] data = datas.get(i);
            String ph = "--" + boundary + "\r\n"
                    + "Content-Type: application/octet-stream\r\n"
                    + "Content-Range: bytes " + r[0] + "-" + (r[0] + data.length - 1)
                    + "/" + ss.total + "\r\n\r\n";
            body.write(ph.getBytes("ISO-8859-1"));
            body.write(data);
            body.write("\r\n".getBytes("ISO-8859-1"));
        }
        body.write(("--" + boundary + "--\r\n").getBytes("ISO-8859-1"));
        byte[] bytes = body.toByteArray();
        StringBuilder h = new StringBuilder();
        h.append("HTTP/1.1 206 Partial Content\r\n");
        h.append("Content-Type: multipart/byteranges; boundary=").append(boundary).append("\r\n");
        h.append("Accept-Ranges: bytes\r\n");
        h.append("Content-Length: ").append(bytes.length).append("\r\n");
        h.append("Connection: keep-alive\r\n\r\n");
        out.write(h.toString().getBytes("ISO-8859-1"));
        out.write(bytes);
        out.flush();
        Module.log("smb relay: multipart n=" + ranges.size() + " bytes=" + totalBytes + " time="
                + (System.currentTimeMillis() - t0) + "ms");
        return true;
    }

    private static byte[] readRange(Object file, Method read, long off, int want) throws Exception {
        byte[] buf = new byte[want];
        int got = readFull(file, read, buf, off, want);
        if (got < want) {
            if (got <= 0) throw new IOException("SMB read failed at " + off);
            byte[] cut = new byte[got];
            System.arraycopy(buf, 0, cut, 0, got);
            buf = cut;
        }
        return buf;
    }

    private static int readFull(Object file, Method read, byte[] buf, long off, int len) throws Exception {
        int got = 0;
        while (got < len) {
            int n;
            try {
                Object o = read.invoke(file, buf, off + got, got, len - got);
                n = o instanceof Number ? ((Number) o).intValue() : -1;
            } catch (InvocationTargetException ite) {
                Throwable cause = ite.getCause() != null ? ite.getCause() : ite;
                throw new IOException("SMB read error: " + cause);
            }
            if (n <= 0) break;
            got += n;
        }
        return got;
    }

    private static Object openFile(Session ss) {
        try {
            Set access = enumSet(ss.cl, "com.hierynomus.msdtyp.AccessMask", "GENERIC_READ");
            Set shareAccess = enumSet(ss.cl, "com.hierynomus.mssmb2.SMB2ShareAccess",
                    "FILE_SHARE_READ", "FILE_SHARE_WRITE", "FILE_SHARE_DELETE");
            Class<?> dispCl = Class.forName("com.hierynomus.mssmb2.SMB2CreateDisposition", false, ss.cl);
            Object disp = Enum.valueOf((Class) dispCl, "FILE_OPEN");
            Class<?> dsCl = ss.diskShare.getClass();
            Method open = dsCl.getMethod("openFile", String.class, Set.class, Set.class, Set.class,
                    dispCl, Set.class);
            open.setAccessible(true);
            Object f = open.invoke(ss.diskShare, ss.path, access, null, shareAccess, disp, null);
            if (f != null) {
                Module.log("smb relay: opened file handle for " + ss.path);
            }
            return f;
        } catch (Throwable t) {
            Throwable c = t instanceof InvocationTargetException && ((InvocationTargetException) t).getCause() != null
                    ? ((InvocationTargetException) t).getCause() : t;
            Module.log("smb relay: openFile failed: " + c);
            return null;
        }
    }

    private static Set enumSet(ClassLoader cl, String className, String... values) throws Exception {
        Class<?> ec = Class.forName(className, false, cl);
        Set set = EnumSet.noneOf((Class) ec);
        for (String v : values) {
            set.add(Enum.valueOf((Class<Enum>) ec, v));
        }
        return set;
    }

    private static Object getDiskShare(ClassLoader cl, Object conn, String share) throws Throwable {
        Class<?> poolCl = Class.forName(Compat.name("smbpool"), false, cl);
        Field fa = poolCl.getDeclaredField("a");
        fa.setAccessible(true);
        Object pool = fa.get(null);
        if (pool == null) {
            Module.log("smb relay: no session pool instance");
            return null;
        }
        Method getSession = null;
        for (Method m : poolCl.getDeclaredMethods()) {
            Class<?>[] pt = m.getParameterTypes();
            if (pt.length == 1 && pt[0].isInstance(conn) && m.getReturnType() != void.class) {
                getSession = m;
                break;
            }
        }
        if (getSession == null) {
            Module.log("smb relay: session pool getter not found");
            return null;
        }
        getSession.setAccessible(true);
        Object wma = getSession.invoke(pool, conn);
        if (wma == null) {
            Module.log("smb relay: session pool returned null");
            return null;
        }
        Method getShare = null;
        for (Method m : wma.getClass().getDeclaredMethods()) {
            Class<?>[] pt = m.getParameterTypes();
            if (pt.length == 1 && pt[0] == String.class
                    && m.getReturnType().getName().endsWith("DiskShare")) {
                getShare = m;
                break;
            }
        }
        if (getShare == null) {
            Module.log("smb relay: share getter not found on " + Compat.name("smbsession"));
            return null;
        }
        getShare.setAccessible(true);
        return getShare.invoke(wma, share);
    }

    /** NeoPlayer's kna.v(NetworkConnection, String) -> d7b(share, pathInShare). */
    private static Object invokeKnaResolve(Object knaInst, Object conn, String filePath) throws Throwable {
        Method mv = null;
        for (Method m : knaInst.getClass().getDeclaredMethods()) {
            Class<?>[] pt = m.getParameterTypes();
            if (pt.length == 2 && pt[0].isInstance(conn) && pt[1] == String.class) {
                mv = m;
                break;
            }
        }
        if (mv == null) return null;
        mv.setAccessible(true);
        return mv.invoke(knaInst, conn, filePath);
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

    private static String str(Object o) {
        return o == null ? "" : String.valueOf(o);
    }

    private static String readHeaderBlock(InputStream in) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream(256);
        int c;
        while ((c = in.read()) >= 0) {
            b.write(c);
            if (b.size() > 65536) return null;
            int n = b.size();
            if (n >= 4) {
                byte[] a = b.toByteArray();
                if (a[n - 4] == '\r' && a[n - 3] == '\n' && a[n - 2] == '\r' && a[n - 1] == '\n') {
                    return new String(a, 0, n, "ISO-8859-1");
                }
            }
        }
        return null;
    }

    private static String findHeader(String head, String lowerName) {
        String[] lines = head.split("\r\n");
        String prefix = lowerName + ":";
        for (int i = 1; i < lines.length; i++) {
            String l = lines[i];
            if (l.toLowerCase(Locale.ROOT).startsWith(prefix)) {
                return l.substring(prefix.length()).trim();
            }
        }
        return null;
    }

    private static void writeSimple(OutputStream out, int code, String text) throws IOException {
        String reason = code == 404 ? "Not Found" : code == 416 ? "Range Not Satisfiable"
                : code == 500 ? "Internal Server Error" : "Bad Request";
        String h = "HTTP/1.1 " + code + " " + reason + "\r\n"
                + "Content-Length: " + text.length() + "\r\n"
                + "Connection: close\r\n\r\n" + text;
        out.write(h.getBytes("ISO-8859-1"));
        out.flush();
    }

    private static void closeQuietly(Object file) {
        if (file == null) return;
        try {
            Method close = file.getClass().getMethod("close");
            close.setAccessible(true);
            close.invoke(file);
        } catch (Throwable ignored) {
        }
    }
}
