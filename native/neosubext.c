// Extract an embedded text subtitle stream using the host app's already-loaded
// libffmpeg.so (resolved at runtime via /proc/self/maps + dlopen).
//
// Fast path for Matroska: use the file's Cues index (CueClusterPosition +
// CueRelativePosition + CueDuration + CueTime) to fetch only the tiny subtitle
// blocks with HTTP Range seeks instead of downloading the whole video.
// Fallback: classic libavformat demux + subtitle decoder (works for MP4
// mov_text, small/local files, MKVs without cue entries for the subtitle track).
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <pthread.h>
#include <jni.h>

#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/avutil.h>

extern int __android_log_print(int prio, const char *tag, const char *fmt, ...);
extern int __android_log_get_minimum_priority(void);
#define ANDROID_LOG_INFO 4

/* ---- dynamic FFmpeg bindings ---- */
static __typeof__(&avformat_open_input)        p_avformat_open_input;
static __typeof__(&avformat_find_stream_info)  p_avformat_find_stream_info;
static __typeof__(&avformat_close_input)       p_avformat_close_input;
static __typeof__(&av_read_frame)              p_av_read_frame;
static __typeof__(&av_dict_set)                p_av_dict_set;
static __typeof__(&av_dict_free)               p_av_dict_free;
static __typeof__(&av_dict_get)                p_av_dict_get;
static __typeof__(&av_log_set_level)           p_av_log_set_level;
static __typeof__(&avformat_network_init)      p_avformat_network_init;
static __typeof__(&avcodec_find_decoder)       p_avcodec_find_decoder;
static __typeof__(&avcodec_alloc_context3)     p_avcodec_alloc_context3;
static __typeof__(&avcodec_parameters_to_context) p_avcodec_parameters_to_context;
static __typeof__(&avcodec_open2)              p_avcodec_open2;
static __typeof__(&avcodec_free_context)       p_avcodec_free_context;
static __typeof__(&av_packet_alloc)            p_av_packet_alloc;
static __typeof__(&av_packet_free)             p_av_packet_free;
static __typeof__(&av_packet_unref)            p_av_packet_unref;
static __typeof__(&avcodec_decode_subtitle2)   p_avcodec_decode_subtitle2;
static __typeof__(&avsubtitle_free)            p_avsubtitle_free;
static __typeof__(&avio_open2)                 p_avio_open2;
static __typeof__(&avio_close)                 p_avio_close;
static __typeof__(&avio_read)                  p_avio_read;
static __typeof__(&avio_seek)                  p_avio_seek;
static __typeof__(&avio_size)                  p_avio_size;
static __typeof__(&avio_write)                 p_avio_write;
static __typeof__(&avio_flush)                 p_avio_flush;
static __typeof__(&avio_read_partial)          p_avio_read_partial;

#define avformat_open_input        (*p_avformat_open_input)
#define avformat_find_stream_info  (*p_avformat_find_stream_info)
#define avformat_close_input       (*p_avformat_close_input)
#define av_read_frame              (*p_av_read_frame)
#define av_dict_set                (*p_av_dict_set)
#define av_dict_free               (*p_av_dict_free)
#define av_dict_get                (*p_av_dict_get)
#define av_log_set_level           (*p_av_log_set_level)
#define avformat_network_init      (*p_avformat_network_init)
#define avcodec_find_decoder       (*p_avcodec_find_decoder)
#define avcodec_alloc_context3     (*p_avcodec_alloc_context3)
#define avcodec_parameters_to_context (*p_avcodec_parameters_to_context)
#define avcodec_open2              (*p_avcodec_open2)
#define avcodec_free_context       (*p_avcodec_free_context)
#define av_packet_alloc            (*p_av_packet_alloc)
#define av_packet_free             (*p_av_packet_free)
#define av_packet_unref            (*p_av_packet_unref)
#define avcodec_decode_subtitle2   (*p_avcodec_decode_subtitle2)
#define avsubtitle_free            (*p_avsubtitle_free)
#define avio_open2                 (*p_avio_open2)
#define avio_close                 (*p_avio_close)
#define avio_read                  (*p_avio_read)
#define avio_seek                  (*p_avio_seek)
#define avio_size                  (*p_avio_size)
#define avio_write                 (*p_avio_write)
#define avio_flush                 (*p_avio_flush)
#define avio_read_partial          (*p_avio_read_partial)

static int g_net_inited = 0;
static int g_bind_state = 0; // 0 = not tried, 1 = ok, <0 = failed

/* Result codes for the network (HTTP Range only) extraction paths.
 * The old "fall back to libavformat sequential demux" behaviour is FORBIDDEN
 * for network URLs: it downloads the whole video.  Every refusal/failure now
 * carries a specific code plus a human readable detail in g_detail. */
#define R_CONNECT_FAILED        -10
#define R_NO_RANGE              -11
#define R_PARSE_FAILED          -12
#define R_NO_CUES               -13
#define R_NO_TEXT_TRACK         -14
#define R_FRAGMENTED_MP4        -15
#define R_NO_MOOV               -16
#define R_UNSUPPORTED_CONTAINER -17
#define R_FETCH_FAILED          -18
/* Internal markers returned by container probes */
#define R_NOT_MKV               -101
#define R_NOT_MP4               -102

static char g_detail[512];
static void set_detail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_detail, sizeof(g_detail), fmt, ap);
    va_end(ap);
}

static int write_all(int fd, const char *buf, int len) {
    int off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, (size_t)(len - off));
        if (n <= 0) return -1;
        off += (int)n;
    }
    return 0;
}

static char *find_loaded_libffmpeg(void) {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 1 << 20;
    char *buf = (char *)malloc(cap);
    if (!buf) { close(fd); return NULL; }
    size_t len = 0;
    for (;;) {
        if (len + 4096 >= cap) {
            size_t ncap = cap * 2;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb; cap = ncap;
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';
    char *res = NULL;
    char *p = buf;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *hit = strstr(p, "/libffmpeg.so");
        if (hit) {
            char *slash = hit;
            while (slash > p && *(slash - 1) != ' ') slash--;
            free(res);
            res = strdup(slash);
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    return res;
}

static int bind_ffmpeg(void) {
    if (g_bind_state != 0) return g_bind_state;
    char *path = find_loaded_libffmpeg();
    void *h = NULL;
    if (path) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] maps libffmpeg=%s", path);
        h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
        if (!h) {
            h = dlopen(path, RTLD_NOW);
        }
        if (!h) __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] dlopen path failed: %s", dlerror());
        free(path);
    }
    if (!h) {
        h = dlopen("libffmpeg.so", RTLD_NOW);
        if (!h) __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] dlopen soname failed: %s", dlerror());
    }
    if (!h) { g_bind_state = -1; return -1; }
#define BIND(name) do { \
        p_##name = (__typeof__(&name))dlsym(h, #name); \
        if (!p_##name) { __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] missing symbol %s", #name); g_bind_state = -2; return -2; } \
    } while (0)
    BIND(avformat_open_input);
    BIND(avformat_find_stream_info);
    BIND(avformat_close_input);
    BIND(av_read_frame);
    BIND(av_dict_set);
    BIND(av_dict_free);
    BIND(av_dict_get);
    BIND(av_log_set_level);
    BIND(avformat_network_init);
    BIND(avcodec_find_decoder);
    BIND(avcodec_alloc_context3);
    BIND(avcodec_parameters_to_context);
    BIND(avcodec_open2);
    BIND(avcodec_free_context);
    BIND(av_packet_alloc);
    BIND(av_packet_free);
    BIND(av_packet_unref);
    BIND(avcodec_decode_subtitle2);
    BIND(avsubtitle_free);
    BIND(avio_open2);
    BIND(avio_close);
    BIND(avio_read);
    BIND(avio_seek);
    BIND(avio_size);
    BIND(avio_write);
    BIND(avio_flush);
    BIND(avio_read_partial);
#undef BIND
    g_bind_state = 1;
    return 1;
}


/* ---- persistent HTTP/1.1 client over FFmpeg's tls:// / tcp:// protocol ----
 * Keeps one TCP/TLS connection alive across many Range requests, so 600 tiny
 * subtitle-block reads cost 600 x RTT instead of 600 x TLS handshakes.
 * Note: avio_open2(READ|WRITE) gives a write-mode AVIOContext; on such a
 * context only avio_write()+avio_flush() and avio_read_partial() are valid. */
typedef struct TlsHttp {
    AVIOContext *pb;
    int tls;
    char host[256];
    int port;
    char *path;
    char *extra;
    int64_t total;
    uint8_t rem[8192];
    int rem_pos, rem_len;
} TlsHttp;

static void th_close(TlsHttp *h) {
    if (h->pb) { avio_close(h->pb); h->pb = NULL; }
    h->rem_pos = h->rem_len = 0;
}

static void th_free(TlsHttp *h) {
    th_close(h);
    if (h->path) free(h->path);
    if (h->extra) free(h->extra);
    memset(h, 0, sizeof(*h));
}

/* FFmpeg's avio_open2()/TLS handshake is not safe to run concurrently from
 * many threads in a plain app_process / LSPosed context (observed Scudo
 * double-free inside libffmpeg when 12 workers connect at once), so all
 * connection establishment is serialized through this mutex.  Data reads
 * after the handshake still run in parallel on separate connections. */
static pthread_mutex_t g_conn_mu = PTHREAD_MUTEX_INITIALIZER;

static int th_connect(TlsHttp *h) {
    th_close(h);
    char uri[512];
    if (strchr(h->host, ':'))
        snprintf(uri, sizeof(uri), "%s://[%s]:%d", h->tls ? "tls" : "tcp", h->host, h->port);
    else
        snprintf(uri, sizeof(uri), "%s://%s:%d", h->tls ? "tls" : "tcp", h->host, h->port);
    pthread_mutex_lock(&g_conn_mu);
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "rw_timeout", "15000000", 0);
    if (h->tls) av_dict_set(&opts, "verify", "0", 0);
    int ret = avio_open2(&h->pb, uri, AVIO_FLAG_READ | AVIO_FLAG_WRITE, NULL, &opts);
    av_dict_free(&opts);
    pthread_mutex_unlock(&g_conn_mu);
    if (ret < 0) { h->pb = NULL; }
    return ret;
}

static char *strcasestr_(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return (char *)hay;
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl) == 0) return (char *)p;
    }
    return NULL;
}

// Read up to n bytes using the write-mode context's passthrough reader.
static int th_raw_read(TlsHttp *h, uint8_t *dst, int n) {
    if (h->rem_pos < h->rem_len) {
        int avail = h->rem_len - h->rem_pos;
        int cp = n < avail ? n : avail;
        memcpy(dst, h->rem + h->rem_pos, cp);
        h->rem_pos += cp;
        return cp;
    }
    return avio_read_partial(h->pb, dst, n);
}

static int th_read_exact(TlsHttp *h, uint8_t *dst, int n) {
    int got = 0;
    while (got < n) {
        int r = th_raw_read(h, dst + got, n - got);
        if (r <= 0) return got;
        got += r;
    }
    return got;
}

// Returns bytes read into out (<= want), or -1 on error.
static int th_request(TlsHttp *h, int64_t off, int want, uint8_t *out) {
    if (want <= 0) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!h->pb && th_connect(h) < 0) continue;
        h->rem_pos = h->rem_len = 0;
        char req[2048];
        int rl = snprintf(req, sizeof(req),
            "GET %s HTTP/1.1\r\nHost: %s:%d\r\nRange: bytes=%lld-%lld\r\n"
            "Connection: keep-alive\r\n%s\r\n",
            h->path, h->host, h->port, (long long)off,
            (long long)(off + want - 1), h->extra ? h->extra : "");
        if (rl <= 0 || rl >= (int)sizeof(req)) { th_close(h); continue; }
        avio_write(h->pb, (const uint8_t *)req, rl);
        avio_flush(h->pb);

        // Read response headers in chunks until CRLFCRLF (bytes kept in h->rem).
        int hdr_done = 0;
        int scan_from = 0;
        while (!hdr_done && h->rem_len < (int)sizeof(h->rem) - 1) {
            int space = (int)sizeof(h->rem) - 1 - h->rem_len;
            if (space > 1024) space = 1024;
            int r = avio_read_partial(h->pb, h->rem + h->rem_len, space);
            if (r <= 0) break;
            int old = h->rem_len;
            h->rem_len += r;
            h->rem[h->rem_len] = 0;
            int start = old > 3 ? old - 3 : 0;
            for (int i = start; i + 3 < h->rem_len; i++) {
                if (h->rem[i] == '\r' && h->rem[i+1] == '\n' &&
                    h->rem[i+2] == '\r' && h->rem[i+3] == '\n') {
                    hdr_done = 1;
                    h->rem_pos = i + 4; // leftover starts here
                    break;
                }
            }
            (void)scan_from;
        }
        if (!hdr_done) { th_close(h); continue; }
        h->rem[h->rem_pos - 1] = 0; // NUL terminate header text
        char *hdr = (char *)h->rem;

        int status = 0;
        char *sp = strchr(hdr, ' ');
        if (sp) status = atoi(sp + 1);
        if (status == 200 && off > 0) {
            th_close(h);
            return -1;
        }
        if (status != 206 && status != 200) {
            __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] http status %d for off=%lld", status, (long long)off);
            th_close(h);
            continue;
        }
        int64_t clen = -1;
        int chunked = 0;
        int will_close = 0;
        char *cl = strcasestr_(hdr, "Content-Length:");
        if (cl) clen = atoll(cl + 15);
        char *cr = strcasestr_(hdr, "Content-Range:");
        if (cr) {
            char *sl = strchr(cr, '/');
            if (sl) h->total = atoll(sl + 1);
        }
        if (strcasestr_(hdr, "Transfer-Encoding:") && strcasestr_(hdr, "chunked")) chunked = 1;
        if (strcasestr_(hdr, "Connection: close")) will_close = 1;

        int got = 0;
        if (chunked) {
            // chunked bodies are rare for Range responses; simple decoder
            while (got < want) {
                char szline[32]; int sn = 0;
                while (sn < (int)sizeof(szline) - 1) {
                    uint8_t c;
                    if (th_read_exact(h, &c, 1) != 1) break;
                    if (c == '\n') break;
                    if (c != '\r') szline[sn++] = (char)c;
                }
                szline[sn] = 0;
                int chunk = (int)strtol(szline, NULL, 16);
                if (chunk <= 0) break;
                int take = chunk;
                while (take > 0) {
                    uint8_t tmp[4096];
                    int tr = take > (int)sizeof(tmp) ? (int)sizeof(tmp) : take;
                    int r = th_read_exact(h, tmp, tr);
                    if (r <= 0) break;
                    if (got < want) {
                        int cp = r;
                        if (got + cp > want) cp = want - got;
                        memcpy(out + got, tmp, cp);
                        got += cp;
                    }
                    take -= r;
                }
                uint8_t crlf[2];
                th_read_exact(h, crlf, 2);
            }
        } else {
            if (clen < 0) clen = want;
            int need = (int)clen;
            while (need > 0) {
                uint8_t tmp[8192];
                int tr = need > (int)sizeof(tmp) ? (int)sizeof(tmp) : need;
                int r = th_read_exact(h, tmp, tr);
                if (r < tr) need = 0;
                if (r > 0) {
                    if (got < want) {
                        int cp = r;
                        if (got + cp > want) cp = want - got;
                        memcpy(out + got, tmp, cp);
                        got += cp;
                    }
                    need -= r;
                }
                if (r < tr) break;
            }
        }
        if (will_close) th_close(h);
        if (got > 0 || (clen == 0)) return got;
        th_close(h);
    }
    return -1;
}

// Batch request: ask for several ranges in one HTTP request (Apache answers
// with 206 multipart/byteranges). Returns malloc'd raw body in *out_body and
// its length via *out_len, and copies the multipart boundary into boundary[]
// (empty string if the server did not answer with multipart).
static int th_request_multi(TlsHttp *h, const int64_t *offs, const int *lens, int n,
                            uint8_t **out_body, int *out_len, char *boundary, int bsz) {
    if (n <= 0) return -1;
    *out_body = NULL; *out_len = 0; boundary[0] = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!h->pb && th_connect(h) < 0) continue;
        h->rem_pos = h->rem_len = 0;
        char *req = (char *)malloc(16384);
        if (!req) return -1;
        int rl = snprintf(req, 16384, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nRange: bytes=",
                          h->path, h->host, h->port);
        for (int i = 0; i < n && rl < 15000; i++) {
            rl += snprintf(req + rl, 16384 - rl, "%s%lld-%lld", i ? "," : "",
                           (long long)offs[i], (long long)(offs[i] + lens[i] - 1));
        }
        rl += snprintf(req + rl, 16384 - rl, "\r\nConnection: keep-alive\r\n%s\r\n", h->extra ? h->extra : "");
        avio_write(h->pb, (const uint8_t *)req, rl);
        avio_flush(h->pb);
        free(req);

        int hdr_done = 0;
        while (!hdr_done && h->rem_len < (int)sizeof(h->rem) - 1) {
            int space = (int)sizeof(h->rem) - 1 - h->rem_len;
            if (space > 1024) space = 1024;
            int r = avio_read_partial(h->pb, h->rem + h->rem_len, space);
            if (r <= 0) break;
            int old = h->rem_len;
            h->rem_len += r;
            h->rem[h->rem_len] = 0;
            int start = old > 3 ? old - 3 : 0;
            for (int i = start; i + 3 < h->rem_len; i++) {
                if (h->rem[i] == '\r' && h->rem[i+1] == '\n' &&
                    h->rem[i+2] == '\r' && h->rem[i+3] == '\n') {
                    hdr_done = 1; h->rem_pos = i + 4;
                    break;
                }
            }
        }
        if (!hdr_done) { th_close(h); continue; }
        h->rem[h->rem_pos - 1] = 0;
        char *hdr = (char *)h->rem;
        int status = 0;
        char *sp = strchr(hdr, ' ');
        if (sp) status = atoi(sp + 1);
        if (status != 206) { th_close(h); continue; }
        int64_t clen = -1;
        int will_close = 0;
        char *cl = strcasestr_(hdr, "Content-Length:");
        if (cl) clen = atoll(cl + 15);
        char *ct = strcasestr_(hdr, "Content-Type:");
        if (ct) {
            char *bd = strcasestr_(ct, "boundary=");
            if (bd) {
                bd += 9;
                if (*bd == '"') bd++;
                int k = 0;
                while (*bd && *bd != '\r' && *bd != '\n' && *bd != '"' && *bd != ' ' && k < bsz - 1)
                    boundary[k++] = *bd++;
                boundary[k] = 0;
            }
        }
        char *cr = strcasestr_(hdr, "Content-Range:");
        if (cr) { char *sl = strchr(cr, '/'); if (sl) h->total = atoll(sl + 1); }
        if (strcasestr_(hdr, "Connection: close")) will_close = 1;
        if (clen < 0) { boundary[0] = 0; if (will_close) th_close(h); continue; }
        if (clen > (1 << 20)) { th_close(h); continue; }
        uint8_t *body = (uint8_t *)malloc((size_t)clen + 1);
        if (!body) { th_close(h); continue; }
        int got = 0;
        while (got < clen) {
            int r = th_read_exact(h, body + got, (int)(clen - got));
            if (r <= 0) break;
            got += r;
        }
        body[got] = 0;
        if (will_close) th_close(h);
        if (got == clen) {
            *out_body = body; *out_len = got;
            return 0;
        }
        free(body);
        th_close(h);
    }
    return -1;
}

// Extract the m-th part's data from a multipart/byteranges body.
// Returns pointer/length via out ptrs, or -1 if not found.
static int multipart_part(const uint8_t *body, int blen, const char *boundary,
                          int64_t expect_start, const uint8_t **out_data, int *out_len) {
    char delim[256];
    snprintf(delim, sizeof(delim), "--%s", boundary);
    int dl = (int)strlen(delim);
    const uint8_t *p = body;
    int remain = blen;
    while (remain > dl) {
        const uint8_t *d = memmem(p, remain, delim, dl);
        if (!d) return -1;
        p = d + dl;
        remain = (int)(body + blen - p);
        if (remain >= 2 && p[0] == '-' && p[1] == '-') return -1; // closing
        if (remain >= 2 && p[0] == '\r' && p[1] == '\n') { p += 2; remain -= 2; }
        const uint8_t *hdr_end = memmem(p, remain, "\r\n\r\n", 4);
        if (!hdr_end) return -1;
        int hlen = (int)(hdr_end - p);
        // parse Content-Range: bytes start-end/total
        char hbuf[512];
        int cp = hlen < (int)sizeof(hbuf) - 1 ? hlen : (int)sizeof(hbuf) - 1;
        memcpy(hbuf, p, cp); hbuf[cp] = 0;
        int64_t pstart = -1, pend = -1;
        char *cr = strcasestr_(hbuf, "Content-Range:");
        if (cr) {
            char *b = strcasestr_(cr, "bytes ");
            if (b) {
                pstart = atoll(b + 6);
                char *dash = strchr(b + 6, '-');
                if (dash) pend = atoll(dash + 1);
            }
        }
        const uint8_t *data = hdr_end + 4;
        int body_remain = (int)(body + blen - data);
        if (pstart == expect_start && pend >= pstart) {
            *out_data = data;
            *out_len = (int)(pend - pstart + 1);
            if (*out_len > body_remain) *out_len = body_remain;
            return 0;
        }
        // skip this part: data length = pend-pstart+1 if known, else search next delimiter
        if (pend >= pstart) {
            int adv = (int)(pend - pstart + 1);
            // account for trailing CRLF before next boundary
            if (adv + 2 <= body_remain && data[adv] == '\r' && data[adv+1] == '\n') adv += 2;
            p = data + adv;
        } else {
            p = data;
        }
        remain = (int)(body + blen - p);
    }
    return -1;
}

static int th_read_at(TlsHttp *h, int64_t off, uint8_t *buf, int len) {
    return th_request(h, off, len, buf);
}

static int th_open(TlsHttp *h, const char *url, const char *headers) {
    memset(h, 0, sizeof(*h));
    const char *p = url;
    if (strncasecmp(p, "https://", 8) == 0) { h->tls = 1; p += 8; }
    else if (strncasecmp(p, "http://", 7) == 0) { h->tls = 0; p += 7; }
    else return -1;
    const char *slash = strchr(p, '/');
    const char *hostend = slash ? slash : p + strlen(p);
    const char *colon = NULL;
    for (const char *q = p; q < hostend; q++) if (*q == ':') colon = q;
    int hl = (int)((colon ? colon : hostend) - p);
    if (hl <= 0 || hl >= (int)sizeof(h->host)) return -1;
    memcpy(h->host, p, hl);
    h->host[hl] = 0;
    if (h->host[0] == '[') {
        int l = (int)strlen(h->host);
        if (l > 1 && h->host[l-1] == ']') {
            memmove(h->host, h->host + 1, l - 2);
            h->host[l - 2] = 0;
        }
    }
    h->port = colon ? atoi(colon + 1) : (h->tls ? 443 : 80);
    if (!slash || !slash[0]) h->path = strdup("/");
    else h->path = strdup(slash);
    char extra[2048];
    extra[0] = 0;
    if (headers && headers[0]) {
        strncat(extra, headers, sizeof(extra) - 200);
        size_t el = strlen(extra);
        if (el == 0 || extra[el-1] != '\n') strcat(extra, "\r\n");
    }
    if (!strcasestr_(extra, "User-Agent:")) strcat(extra, "User-Agent: NeoPlayer\r\n");
    h->extra = strdup(extra);
    h->total = -1;
    if (th_connect(h) < 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] tls connect failed: %s (%d)", h->host, h->port);
        return -1;
    }
    return 0;
}

/* ---- shared helpers ---- */

static int64_t pts_to_ms(int64_t pts, AVRational tb) {
    if (tb.den == 0 || tb.num == 0) return pts / 1000;
    int64_t v = pts * (int64_t)tb.num;
    return (v * 1000) / (int64_t)tb.den;
}

static void fmt_ts(int64_t ms, char *out) {
    if (ms < 0) ms = 0;
    int h = (int)(ms / 3600000); ms %= 3600000;
    int m = (int)(ms / 60000); ms %= 60000;
    int s = (int)(ms / 1000); ms %= 1000;
    snprintf(out, 24, "%02d:%02d:%02d,%03d", h, m, s, (int)ms);
}

/* Drop invalid UTF-8 sequences and control characters so the SRT we emit is
 * always valid UTF-8.  Some Matroska tracks carry stray binary bytes (e.g.
 * "\x83\x05\xc6" between cues) that would make downstream parsers reject
 * the whole file. */
static size_t sanitize_utf8(char *s)
{
    size_t n = strlen(s), w = 0, i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F)) s[w++] = (char)c;
            i++;
            continue;
        }
        int len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else { i++; continue; }
        if (i + len > n) break;
        int ok = 1;
        for (int k = 1; k < len; k++) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = 0; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok || (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
            (len == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            i++;
            continue;
        }
        for (int k = 0; k < len; k++) s[w++] = s[i + k];
        i += len;
    }
    s[w] = 0;
    return w;
}

typedef struct {
    char code;          /* i b u s f */
    char color[8];      /* RRGGBB for 'f' */
} AssStyle;

static void app_str(char *out, size_t *w, const char *s) {
    while (*s) out[(*w)++] = *s++;
}

static void style_open(char *out, size_t *w, const AssStyle *t) {
    switch (t->code) {
        case 'i': app_str(out, w, "<i>"); break;
        case 'b': app_str(out, w, "<b>"); break;
        case 'u': app_str(out, w, "<u>"); break;
        case 's': app_str(out, w, "<s>"); break;
        case 'f':
            app_str(out, w, "<font color=\"#");
            app_str(out, w, t->color);
            app_str(out, w, "\">");
            break;
        default: break;
    }
}

static void style_close(char *out, size_t *w, char code) {
    switch (code) {
        case 'i': app_str(out, w, "</i>"); break;
        case 'b': app_str(out, w, "</b>"); break;
        case 'u': app_str(out, w, "</u>"); break;
        case 's': app_str(out, w, "</s>"); break;
        case 'f': app_str(out, w, "</font>"); break;
        default: break;
    }
}

static void style_open_stack(char *out, size_t *w, AssStyle *stack, int *sp, const AssStyle *t) {
    style_open(out, w, t);
    if (*sp < 8) stack[(*sp)++] = *t;
}

static void style_close_stack(char *out, size_t *w, AssStyle *stack, int *sp, char code) {
    int idx = -1;
    for (int k = *sp - 1; k >= 0; k--) {
        if (stack[k].code == code) { idx = k; break; }
    }
    if (idx < 0) return;
    AssStyle tmp[8];
    int tn = 0;
    while (*sp - 1 > idx) {
        AssStyle t = stack[--(*sp)];
        style_close(out, w, t.code);
        tmp[tn++] = t;
    }
    AssStyle t = stack[--(*sp)];
    style_close(out, w, t.code);
    for (int k = tn - 1; k >= 0; k--) style_open_stack(out, w, stack, sp, &tmp[k]);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse BGR hex from ASS color value and write RRGGBB into out. */
static void parse_ass_color(const char *p, int len, char out[8]) {
    char hex[8] = "000000";
    int k = 0;
    for (int i = 0; i < len && k < 6; i++) {
        if (hexval(p[i]) < 0) continue;
        hex[k++] = p[i];
    }
    /* ASS colors are &HBBGGRR (possibly shorter, right-aligned) */
    while (k < 6) { for (int i = k; i > 0; i--) hex[i] = hex[i - 1]; hex[0] = '0'; k++; }
    /* hex[0..1]=BB, [2..3]=GG, [4..5]=RR -> RRGGBB */
    out[0] = hex[4]; out[1] = hex[5];
    out[2] = hex[2]; out[3] = hex[3];
    out[4] = hex[0]; out[5] = hex[1];
    out[6] = '\0';
}

static void handle_ass_command(const char *cmd, int len, char *out, size_t *w,
                               AssStyle *stack, int *sp) {
    if (len <= 0) return;
    /* color: \c, \c&H...&, \1c&H...& */
    int isColor = (cmd[0] == 'c' && (len == 1 || cmd[1] == '&'))
            || (len >= 2 && cmd[0] == '1' && cmd[1] == 'c');
    if (isColor) {
        const char *val = NULL;
        int vlen = 0;
        if (cmd[0] == '1') {
            if (len >= 3 && cmd[2] == '&') { val = cmd + 3; vlen = len - 3; }
        } else {
            if (len >= 2 && cmd[1] == '&') { val = cmd + 2; vlen = len - 2; }
        }
        if (val && vlen > 0 && (*val == 'H' || *val == 'h')) { val++; vlen--; }
        int any = 0;
        if (val) {
            for (int i = 0; i < vlen && val[i] != '&'; i++) {
                if (hexval(val[i]) >= 0) any = 1;
            }
        }
        if (any) {
            AssStyle t;
            t.code = 'f';
            parse_ass_color(val, vlen, t.color);
            style_close_stack(out, w, stack, sp, 'f');
            style_open_stack(out, w, stack, sp, &t);
        } else {
            style_close_stack(out, w, stack, sp, 'f');
        }
        return;
    }
    /* \an1..\an9 positioning: keep as ASS override block for the Java side/mpv */
    if (len >= 3 && cmd[0] == 'a' && cmd[1] == 'n' && cmd[2] >= '1' && cmd[2] <= '9') {
        app_str(out, w, "{\\an");
        out[(*w)++] = cmd[2];
        out[(*w)++] = '}';
        return;
    }
    /* reset all inline styles */
    if (cmd[0] == 'r') {
        while (*sp > 0) {
            AssStyle t = stack[--(*sp)];
            style_close(out, w, t.code);
        }
        return;
    }
    /* i / b / u / s toggles */
    char code = cmd[0];
    if (code == 'i' || code == 'b' || code == 'u' || code == 's') {
        if (len > 1 && !(cmd[1] >= '0' && cmd[1] <= '9')) return; /* e.g. \blur, \iclip */
        int val = 0;
        for (int i = 1; i < len; i++) {
            if (cmd[i] >= '0' && cmd[i] <= '9') val = val * 10 + (cmd[i] - '0');
            else break;
        }
        int on;
        if (len == 1) on = 0;
        else if (code == 'b') on = (val >= 500 || val == 1);
        else on = (val != 0);
        if (on) {
            AssStyle t;
            t.code = code;
            t.color[0] = 0;
            style_open_stack(out, w, stack, sp, &t);
        } else {
            style_close_stack(out, w, stack, sp, code);
        }
        return;
    }
}

static char *clean_text(const char *src) {
    if (!src) return NULL;
    size_t n = strlen(src);
    char *out = (char *)malloc(n * 4 + 64);
    if (!out) return NULL;
    size_t w = 0;
    AssStyle stack[8];
    int sp = 0;
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        if (c == '{') {
            size_t j = i + 1;
            while (j < n && (src[j] == ' ' || src[j] == '\t')) j++;
            if (j < n && src[j] == '\\') {
                const char *close = strchr(src + j, '}');
                if (close) {
                    const char *p = src + j;
                    const char *end = close;
                    while (p < end) {
                        if (*p == '\\') p++;
                        if (p >= end) break;
                        const char *q = p;
                        while (q < end && *q != '\\') q++;
                        handle_ass_command(p, (int)(q - p), out, &w, stack, &sp);
                        p = q;
                    }
                    i = (size_t)(close - src);
                    continue;
                }
            }
            out[w++] = c;
            continue;
        }
        if (c == '\\' && i + 1 < n) {
            char d = src[i + 1];
            if (d == 'N' || d == 'n') { out[w++] = '\n'; i++; continue; }
            else if (d == 'h') { out[w++] = ' '; i++; continue; }
        }
        if (c == '\r') continue;
        out[w++] = c;
    }
    while (sp > 0) {
        AssStyle t = stack[--sp];
        style_close(out, &w, t.code);
    }
    out[w] = '\0';
    w = sanitize_utf8(out);
    size_t start = 0;
    while (out[start] == ' ' || out[start] == '\t' || out[start] == '\n') start++;
    size_t end = w;
    while (end > start && (out[end - 1] == ' ' || out[end - 1] == '\t' || out[end - 1] == '\n')) end--;
    if (end == start) { free(out); return NULL; }
    char *trimmed = (char *)malloc(end - start + 1);
    if (!trimmed) { free(out); return NULL; }
    memcpy(trimmed, out + start, end - start);
    trimmed[end - start] = '\0';
    free(out);
    return trimmed;
}

static const char *ass_payload_text(const char *ass) {
    if (!ass) return NULL;
    const char *p = ass;
    for (int i = 0; i < 8; i++) {
        p = strchr(p, ',');
        if (!p) return ass;
        p++;
    }
    return p;
}

static int is_bitmap_codec(enum AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        case AV_CODEC_ID_DVD_SUBTITLE:
        case AV_CODEC_ID_DVB_SUBTITLE:
        case AV_CODEC_ID_XSUB:
        case AV_CODEC_ID_DVB_TELETEXT:
            return 1;
        default:
            return 0;
    }
}

/* ---- Matroska Cues based fast extraction ---- */

static int buf_read_at(AVIOContext *pb, int64_t off, uint8_t *buf, int len) {
    (void)pb; (void)off; (void)buf; (void)len;
    return -1; // unused: MKV fast path uses TlsHttp keep-alive client
}

// returns bytes consumed by element header, sets *id and *size (-1 unknown)
static int ebml_header(const uint8_t *b, int len, int pos, uint32_t *id, int64_t *size, int *hdr_len) {
    if (pos >= len) return -1;
    int p = pos;
    uint8_t first = b[p];
    if (!first) return -1;
    int l = 1;
    uint8_t m = 0x80;
    while (!(first & m)) { l++; m >>= 1; if (l > 4) return -1; }
    if (p + l > len) return -1;
    uint32_t idv = 0;
    for (int i = 0; i < l; i++) idv = (idv << 8) | b[p + i];
    p += l;
    if (p >= len) return -1;
    uint8_t f2 = b[p];
    if (!f2) return -1;
    int l2 = 1; uint8_t m2 = 0x80;
    while (!(f2 & m2)) { l2++; m2 >>= 1; if (l2 > 8) return -1; }
    if (p + l2 > len) return -1;
    uint64_t sz = f2 & (m2 - 1);
    for (int i = 1; i < l2; i++) sz = (sz << 8) | b[p + i];
    // unknown size (all ones)
    uint64_t mask = ((uint64_t)1 << (7 * l2)) - 1;
    if (sz == mask) *size = -1; else *size = (int64_t)sz;
    *id = idv;
    *hdr_len = (p + l2) - pos;
    return 0;
}

static uint64_t ebml_uint(const uint8_t *b, int len, int p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n && p + i < len; i++) v = (v << 8) | b[p + i];
    return v;
}

static int vint_num(const uint8_t *b, int len, int p, int *used) {
    if (p >= len) return -1;
    uint8_t first = b[p];
    if (!first) return -1;
    int l = 1; uint8_t m = 0x80;
    while (!(first & m)) { l++; m >>= 1; if (l > 8) return -1; }
    if (p + l > len) return -1;
    uint64_t v = first & (m - 1);
    for (int i = 1; i < l; i++) v = (v << 8) | b[p + i];
    *used = l;
    return (int)v;
}

typedef struct {
    uint64_t num;
    int type;
    char codec[64];
    char name[256];
    char lang[32];
    char lang_bcp[32];
} MkvTrack;

typedef struct {
    int64_t time;
    int64_t cluster;
    int64_t rel;
    int64_t dur;
} MkvCue;

static int parse_tracks(const uint8_t *buf, int len, MkvTrack *tracks, int max_tracks) {
    int n = 0;
    int p = 0;
    while (p < len - 2 && n < max_tracks) {
        uint32_t id; int64_t sz; int hl;
        if (ebml_header(buf, len, p, &id, &sz, &hl) != 0) break;
        int q = p + hl;
        if (sz < 0) break;
        int64_t end = q + sz;
        if (end > len) end = len;
        if (id == 0xAE) {
            MkvTrack t;
            memset(&t, 0, sizeof(t));
            int a = q;
            while (a < end - 2) {
                uint32_t cid; int64_t csz; int chl;
                if (ebml_header(buf, len, a, &cid, &csz, &chl) != 0) break;
                int v = a + chl;
                int64_t cend = v + csz;
                if (cend > end) cend = end;
                if (cid == 0xD7) t.num = ebml_uint(buf, len, v, (int)csz);
                else if (cid == 0x83) t.type = (int)ebml_uint(buf, len, v, (int)csz);
                else if (cid == 0x86) { int cl = (int)csz; if (cl > 63) cl = 63; memcpy(t.codec, buf + v, cl); t.codec[cl] = 0; }
                else if (cid == 0x536E) { int cl = (int)csz; if (cl > 255) cl = 255; memcpy(t.name, buf + v, cl); t.name[cl] = 0; }
                else if (cid == 0x22B59C) { int cl = (int)csz; if (cl > 31) cl = 31; memcpy(t.lang, buf + v, cl); t.lang[cl] = 0; }
                else if (cid == 0x22B59D) { int cl = (int)csz; if (cl > 31) cl = 31; memcpy(t.lang_bcp, buf + v, cl); t.lang_bcp[cl] = 0; }
                a = (int)cend;
            }
            tracks[n++] = t;
        }
        p = (int)end;
    }
    return n;
}

static int lang_equiv(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) return 0;
    if (strcasecmp(a, b) == 0) return 1;
    static const char *const groups[][8] = {
        {"en","eng","english",0}, {"zh","zho","chi","cmn","chs","cht",0},
        {"ja","jpn","jp",0}, {"ko","kor","kr",0}, {"fr","fra","fre",0},
        {"de","deu","ger",0}, {"es","spa",0}, {"ru","rus",0}, {"pt","por",0},
        {"it","ita",0}, {"th","tha",0}, {"vi","vie",0}, {0}
    };
    for (int g = 0; groups[g][0]; g++) {
        int ha = 0, hb = 0;
        for (int k = 0; groups[g][k]; k++) {
            if (strcasecmp(a, groups[g][k]) == 0) ha = 1;
            if (strcasecmp(b, groups[g][k]) == 0) hb = 1;
        }
        if (ha && hb) return 1;
    }
    if (strlen(a) >= 2 && strlen(b) >= 2 && strncasecmp(a, b, 2) == 0) return 1;
    return 0;
}

static int is_text_sub_codec(const char *c) {
    return strcmp(c, "S_TEXT/UTF8") == 0 || strcmp(c, "S_TEXT/ASCII") == 0 ||
           strcmp(c, "S_TEXT/ASS") == 0 || strcmp(c, "S_TEXT/SSA") == 0 ||
           strcmp(c, "S_TEXT/WEBVTT") == 0;
}

static int select_mkv_track(MkvTrack *tracks, int n, const char *want_lang,
                            const char *want_title, const char *want_codec) {
    int best = -1, best_score = -1;
    for (int i = 0; i < n; i++) {
        if (tracks[i].type != 17) continue;
        if (!is_text_sub_codec(tracks[i].codec)) continue;
        int score = 1;
        if (want_title && want_title[0]) {
            if (strcasecmp(tracks[i].name, want_title) == 0) score += 10;
            else if (strstr(tracks[i].name, want_title) || strstr(want_title, tracks[i].name)) score += 4;
        }
        if (want_lang && want_lang[0]) {
            if (lang_equiv(tracks[i].lang, want_lang) || lang_equiv(tracks[i].lang_bcp, want_lang)) score += 5;
        }
        if (want_codec && want_codec[0]) {
            if (strstr(want_codec, "ass") || strstr(want_codec, "ssa")) {
                if (strcmp(tracks[i].codec, "S_TEXT/ASS") == 0 || strcmp(tracks[i].codec, "S_TEXT/SSA") == 0) score += 2;
            } else if (strstr(want_codec, "subrip") || strstr(want_codec, "srt") || strstr(want_codec, "utf8")) {
                if (strcmp(tracks[i].codec, "S_TEXT/UTF8") == 0) score += 2;
            }
        }
        if (score > best_score) { best_score = score; best = i; }
    }
    return best;
}

static int parse_cues(const uint8_t *buf, int len, uint64_t track_num, MkvCue **out_cues, int *out_n) {
    MkvCue *arr = NULL;
    int n = 0, cap = 0;
    int p = 0;
    while (p < len - 2) {
        uint32_t id; int64_t sz; int hl;
        if (ebml_header(buf, len, p, &id, &sz, &hl) != 0) break;
        int q = p + hl;
        if (sz < 0) break;
        int64_t end = q + sz;
        if (end > len) end = len;
        if (id == 0xBB) {
            int64_t time = 0, cluster = -1, rel = -1, dur = 0;
            int a = q;
            while (a < end - 2) {
                uint32_t cid; int64_t csz; int chl;
                if (ebml_header(buf, len, a, &cid, &csz, &chl) != 0) break;
                int v = a + chl;
                int64_t cend = v + csz;
                if (cend > end) cend = end;
                if (cid == 0xB3) time = (int64_t)ebml_uint(buf, len, v, (int)csz);
                else if (cid == 0xB7) {
                    int b = v;
                    int64_t b7end = cend;
                    int64_t tn = -1;
                    while (b < b7end - 2) {
                        uint32_t e3; int64_t s3; int h3;
                        if (ebml_header(buf, len, b, &e3, &s3, &h3) != 0) break;
                        int w = b + h3;
                        int64_t wend = w + s3;
                        if (wend > b7end) wend = b7end;
                        if (e3 == 0xF7) tn = (int64_t)ebml_uint(buf, len, w, (int)s3);
                        else if (e3 == 0xF1) cluster = (int64_t)ebml_uint(buf, len, w, (int)s3);
                        else if (e3 == 0xF0) rel = (int64_t)ebml_uint(buf, len, w, (int)s3);
                        else if (e3 == 0xB2) dur = (int64_t)ebml_uint(buf, len, w, (int)s3);
                        b = (int)wend;
                    }
                    if (tn == (int64_t)track_num && cluster >= 0 && rel >= 0) {
                        if (n == cap) {
                            cap = cap ? cap * 2 : 64;
                            MkvCue *na = (MkvCue *)realloc(arr, cap * sizeof(MkvCue));
                            if (!na) { free(arr); return -1; }
                            arr = na;
                        }
                        arr[n].time = time;
                        arr[n].cluster = cluster;
                        arr[n].rel = rel;
                        arr[n].dur = dur;
                        n++;
                    }
                }
                a = (int)cend;
            }
        }
        p = (int)end;
    }
    *out_cues = arr;
    *out_n = n;
    return 0;
}

static int cmp_cue(const void *a, const void *b) {
    const MkvCue *x = (const MkvCue *)a;
    const MkvCue *y = (const MkvCue *)b;
    if (x->time < y->time) return -1;
    if (x->time > y->time) return 1;
    return 0;
}

// Parse one subtitle block element from an in-memory buffer at position q.
// Returns malloc'd cleaned text or NULL.
static char *parse_sub_from_buf(const uint8_t *buf, int got, int q, const char *codec,
                                int want_track) {
    if (q < 0 || q >= got) return NULL;
    uint32_t id; int64_t sz; int hl;
    if (ebml_header(buf, got, q, &id, &sz, &hl) != 0) return NULL;
    int bstart = q + hl;
    int blk_elem_start = q;
    int64_t blk_sz = sz;
    if (id == 0xA0) {
        int blk = -1, blk_elem = -1;
        int64_t bsz2 = -1;
        int b = bstart;
        int64_t gend = sz >= 0 ? bstart + sz : got;
        if (gend > got) gend = got;
        while (b < gend - 2) {
            uint32_t cid; int64_t csz; int chl;
            if (ebml_header(buf, got, b, &cid, &csz, &chl) != 0) break;
            int v = b + chl;
            int64_t cend = v + csz;
            if (cend > got) cend = got;
            if (cid == 0xA1) { blk = v; blk_elem = b; bsz2 = csz; break; }
            b = (int)cend;
        }
        if (blk < 0) return NULL;
        bstart = blk; blk_elem_start = blk_elem; blk_sz = bsz2;
    } else if (id != 0xA3 && id != 0xA1) {
        return NULL;
    }
    int used = 0;
    int tn = vint_num(buf, got, bstart, &used);
    if (tn < 0 || used <= 0) return NULL;
    /* Cue offsets can land a few bytes before the real BlockGroup and the
     * scan may hit a BlockAdditional or another element first; require the
     * block's track number to match the selected subtitle track. */
    if (want_track > 0 && tn != want_track) return NULL;
    int payload_start = bstart + used + 3;
    if (payload_start > got) return NULL;
    int payload_end = got;
    if (blk_sz >= 0) {
        uint32_t bid; int64_t bsz3; int bhl;
        if (ebml_header(buf, got, blk_elem_start, &bid, &bsz3, &bhl) == 0 && bsz3 >= 0) {
            int pe = blk_elem_start + bhl + (int)bsz3;
            if (pe < payload_end) payload_end = pe;
        }
    }
    if (payload_end <= payload_start) return NULL;
    int plen = payload_end - payload_start;
    char *raw = (char *)malloc(plen + 1);
    if (!raw) return NULL;
    memcpy(raw, buf + payload_start, plen);
    raw[plen] = 0;
    while (plen > 0 && (raw[plen - 1] == '\0' || raw[plen - 1] == '\r' || raw[plen - 1] == '\n' || raw[plen - 1] == ' ')) {
        raw[--plen] = 0;
    }
    if (plen == 0) { free(raw); return NULL; }

    const char *src = raw;
    char *ass_owned = NULL;
    if (strcmp(codec, "S_TEXT/ASS") == 0 || strcmp(codec, "S_TEXT/SSA") == 0) {
        const char *p2 = raw;
        if (strncmp(p2, "Dialogue:", 9) == 0) p2 += 9;
        while (*p2 == ' ') p2++;
        const char *scan = p2;
        int commas = 0, text_pos = -1;
        for (int i = 0; i < 10; i++) {
            const char *c = strchr(scan, ',');
            if (!c) break;
            commas++;
            scan = c + 1;
            if (commas == 9) { text_pos = (int)(scan - p2); break; }
        }
        if (text_pos < 0) {
            scan = p2; commas = 0;
            for (int i = 0; i < 8; i++) {
                const char *c = strchr(scan, ',');
                if (!c) break;
                commas++;
                scan = c + 1;
                if (commas == 8) { text_pos = (int)(scan - p2); break; }
            }
        }
        if (text_pos > 0) {
            int tl = plen - (int)(p2 - raw) - text_pos;
            ass_owned = (char *)malloc(tl + 1);
            if (ass_owned) {
                memcpy(ass_owned, p2 + text_pos, tl);
                ass_owned[tl] = 0;
                src = ass_owned;
            }
        }
    }
    char *clean = clean_text(src);
    if (ass_owned) free(ass_owned);
    free(raw);
    return clean;
}

typedef struct {
    int tid;
    int nthreads;
    const char *url;
    const char *headers;
    MkvCue *cues;
    int ncues;
    const char *codec;
    int64_t seg_start;
    char **results;
    int *done_count;
    pthread_mutex_t *done_mu;
    int missing;
    int track_num;
} MkvWorkerArg;

static void *mkv_worker(void *argp) {
    MkvWorkerArg *w = (MkvWorkerArg *)argp;
    TlsHttp http;
    if (th_open(&http, w->url, w->headers) != 0) {
        w->missing += (w->ncues + w->nthreads - 1 - w->tid) / w->nthreads;
        return NULL;
    }
    TlsHttp *h = &http;
    const int BATCH = 24;
    int last_bucket = -1;
    for (int base = w->tid * BATCH; base < w->ncues; base += w->nthreads * BATCH) {
        int cnt = w->ncues - base;
        if (cnt > BATCH) cnt = BATCH;
        int64_t offs[24];
        int lens[24];
        for (int j = 0; j < cnt; j++) {
            offs[j] = w->seg_start + w->cues[base + j].cluster + w->cues[base + j].rel + 4;
            lens[j] = 4096;
        }
        uint8_t *body = NULL;
        int blen = 0;
        char boundary[128];
        int mret = -1;
        for (int attempt = 0; attempt < 2; attempt++) {
            mret = th_request_multi(h, offs, lens, cnt, &body, &blen, boundary, sizeof(boundary));
            if (mret == 0 && boundary[0]) break;
            if (body) { free(body); body = NULL; }
        }
        if (mret == 0 && boundary[0]) {
            for (int j = 0; j < cnt; j++) {
                const uint8_t *pd = NULL; int pl = 0;
                char *text = NULL;
                if (multipart_part(body, blen, boundary, offs[j], &pd, &pl) == 0 && pd && pl > 0 && pl < 8192) {
                    uint8_t tmp[8200];
                    memcpy(tmp, pd, pl);
                    tmp[pl] = 0;
                    int maxk = pl > 8 ? 8 : pl - 1;
                    for (int k = 0; k <= maxk; k++) {
                        uint8_t b0 = tmp[k];
                        if (b0 != 0xA3 && b0 != 0xA0 && b0 != 0xA1) continue;
                        text = parse_sub_from_buf(tmp, pl, k, w->codec, w->track_num);
                        if (text) break;
                    }
                }
                if (text && text[0]) w->results[base + j] = text;
                else { if (text) free(text); w->missing++; }
            }
            free(body);
        } else {
            if (body) free(body);
            // Fallback: one request per cue on this worker's connection.
            for (int j = 0; j < cnt; j++) {
                uint8_t buf[8192];
                int got = th_read_at(h, offs[j], buf, sizeof(buf) - 1);
                if (got <= 0) { th_close(h); got = th_read_at(h, offs[j], buf, sizeof(buf) - 1); }
                if (got <= 0) { w->missing++; continue; }
                buf[got] = 0;
                char *text = NULL;
                int maxk = got > 8 ? 8 : got - 1;
                for (int k = 0; k <= maxk; k++) {
                    uint8_t b0 = buf[k];
                    if (b0 != 0xA3 && b0 != 0xA0 && b0 != 0xA1) continue;
                    text = parse_sub_from_buf(buf, got, k, w->codec, w->track_num);
                    if (text) break;
                }
                if (text && text[0]) w->results[base + j] = text;
                else { if (text) free(text); w->missing++; }
            }
        }
        pthread_mutex_lock(w->done_mu);
        *w->done_count += cnt;
        int d = *w->done_count;
        if (d / 64 != last_bucket) {
            last_bucket = d / 64;
            __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv progress: %d/%d cues", d, w->ncues);
        }
        pthread_mutex_unlock(w->done_mu);
    }
    th_free(&http);
    return NULL;
}

// Fast Matroska/Cues path.  ONLY uses HTTP Range requests: header (64KB),
// Tracks (<=4MB), Cues (<=64MB) and 4KB per subtitle block.  Never reads the
// video payload.  Returns cues written (>0) or a specific R_* error code with
// g_detail explaining the reason (no whole-file fallback).
static int mkv_cues_extract(const char *path, const char *headers,
                            const char *want_lang, const char *want_title, const char *want_codec,
                            const char *out, int *out_track_num, int *out_codec_is_ass) {
    TlsHttp th;
    if (th_open(&th, path, headers) != 0) {
        set_detail("无法连接视频服务器（TLS/TCP 连接失败）");
        return R_CONNECT_FAILED;
    }
    int result = R_PARSE_FAILED;
    int fd = -1;
    MkvCue *cues = NULL;
    uint8_t *seg = NULL;
    int64_t ts_scale = 1000000;
    int64_t seg_start = -1, tracks_pos = -1, cues_pos = -1;

    // 1. Read first 64KB: EBML header + Segment header + SeekHead/Info/Tracks.
    int first_len = 65536;
    seg = (uint8_t *)malloc(first_len + 1);
    if (!seg) { result = -1; goto done; }
    int got = th_read_at(&th, 0, seg, first_len);
    if (th.total <= 0) {
        set_detail("服务器不支持 HTTP Range（未返回总大小），已拒绝整文件读取");
        result = R_NO_RANGE;
        goto done;
    }
    if (got < 64) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv header read failed got=%d", got);
        set_detail("读取文件头失败（got=%d）", got);
        goto done;
    }
    seg[got] = 0;
    int p = 0;
    uint32_t id; int64_t sz; int hl;
    if (ebml_header(seg, got, p, &id, &sz, &hl) != 0 || id != 0x1A45DFA3) {
        set_detail("不是 Matroska (EBML) 文件");
        result = R_NOT_MKV;
        goto done;
    }
    p += hl + (int)sz;
    if (p >= got) { set_detail("MKV 文件头不完整，无法解析 Segment"); goto done; }
    if (ebml_header(seg, got, p, &id, &sz, &hl) != 0 || id != 0x18538067) {
        set_detail("MKV 缺少 Segment 头，无法解析");
        goto done;
    }
    seg_start = p + hl;
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv segment at %lld total=%lld",
            (long long)seg_start, (long long)th.total);
    int a = (int)seg_start;
    while (a < got - 2) {
        uint32_t eid; int64_t esz; int ehl;
        if (ebml_header(seg, got, a, &eid, &esz, &ehl) != 0) break;
        int v = a + ehl;
        if (eid == 0x1F43B675) break; // Cluster: stop scanning header area
        if (eid == 0x114D9B74) { // SeekHead
            int q = v;
            int64_t send = q + esz;
            if (send > got) send = got;
            while (q < send - 2) {
                uint32_t cid; int64_t csz; int chl;
                if (ebml_header(seg, got, q, &cid, &csz, &chl) != 0) break;
                int w = q + chl;
                int64_t cend = w + csz;
                if (cend > send) cend = send;
                if (cid == 0x4DBB) {
                    int r = w;
                    uint32_t sid = 0; int64_t spos = -1;
                    while (r < cend - 2) {
                        uint32_t xid; int64_t xsz; int xhl;
                        if (ebml_header(seg, got, r, &xid, &xsz, &xhl) != 0) break;
                        int xv = r + xhl;
                        if (xid == 0x53AB) {
                            uint32_t sv = 0;
                            for (int k = 0; k < xsz && k < 4; k++) sv = (sv << 8) | seg[xv + k];
                            sid = sv;
                        } else if (xid == 0x53AC) {
                            spos = (int64_t)ebml_uint(seg, got, xv, (int)xsz);
                        }
                        r = (int)(xv + xsz);
                    }
                    if (sid == 0x1654AE6B) tracks_pos = spos;
                    else if (sid == 0x1C53BB6B) cues_pos = spos;
                }
                q = (int)cend;
            }
        } else if (eid == 0x1549A966) { // Info
            int q = v;
            int64_t iend = q + esz;
            if (iend > got) iend = got;
            while (q < iend - 2) {
                uint32_t cid; int64_t csz; int chl;
                if (ebml_header(seg, got, q, &cid, &csz, &chl) != 0) break;
                int w = q + chl;
                if (cid == 0x2AD7B1) ts_scale = (int64_t)ebml_uint(seg, got, w, (int)csz);
                q = (int)(w + csz);
            }
        } else if (eid == 0x1654AE6B) {
            if (tracks_pos < 0) tracks_pos = a - seg_start;
        } else if (eid == 0x1C53BB6B) {
            if (cues_pos < 0) cues_pos = a - seg_start;
        }
        if (esz < 0) break;
        a = v + (int)esz;
    }
    if (tracks_pos < 0 || cues_pos < 0) {
        if (tracks_pos < 0)
            set_detail("MKV 中未找到 Tracks 段（文件头 64KB 内无 SeekHead/Tracks）");
        else
            set_detail("MKV 缺少 Cues 索引（SeekHead 未索引 Cues 或文件无 Cues），无法定位字幕数据块，已拒绝整文件读取");
        result = cues_pos < 0 ? R_NO_CUES : R_PARSE_FAILED;
        goto done;
    }
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
            "[native] mkv tracks_pos=%lld cues_pos=%lld ts_scale=%lld",
            (long long)tracks_pos, (long long)cues_pos, (long long)ts_scale);

    // 2. Read Tracks
    uint8_t *trbuf = NULL;
    int trlen = 0;
    {
        uint8_t hdr[32];
        int hgot = th_read_at(&th, seg_start + tracks_pos, hdr, sizeof(hdr));
        if (hgot < 8) { set_detail("读取 MKV Tracks 段头失败"); goto done; }
        uint32_t tid; int64_t tsz; int thl;
        if (ebml_header(hdr, hgot, 0, &tid, &tsz, &thl) != 0 || tid != 0x1654AE6B || tsz <= 0) {
            set_detail("MKV Tracks 段格式异常");
            goto done;
        }
        trlen = (int)tsz;
        if (trlen > 4 << 20) { set_detail("MKV Tracks 段过大（%d 字节）", trlen); goto done; }
        trbuf = (uint8_t *)malloc(trlen + 1);
        if (!trbuf) { result = -1; goto done; }
        if (th_read_at(&th, seg_start + tracks_pos + thl, trbuf, trlen) != trlen) {
            free(trbuf);
            set_detail("读取 MKV Tracks 段失败（Range 请求不完整）");
            goto done;
        }
        trbuf[trlen] = 0;
    }
    MkvTrack tracks[64];
    int ntracks = parse_tracks(trbuf, trlen, tracks, 64);
    free(trbuf);
    int sel = select_mkv_track(tracks, ntracks, want_lang, want_title, want_codec);
    if (sel < 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv no suitable text subtitle track among %d", ntracks);
        set_detail("MKV 中没有文本字幕轨（仅图片字幕 PGS/VobSub 或非 UTF-8/ASS/SRT 编码），无法提取文本");
        result = R_NO_TEXT_TRACK;
        goto done;
    }
    for (int i = 0; i < ntracks; i++) {
        if (tracks[i].type == 17) {
            __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
                    "[native] mkv sub track num=%llu codec=%s name=%s lang=%s bcp=%s%s",
                    (unsigned long long)tracks[i].num, tracks[i].codec, tracks[i].name,
                    tracks[i].lang, tracks[i].lang_bcp, i == sel ? "  <== SELECTED" : "");
        }
    }
    *out_track_num = (int)tracks[sel].num;
    *out_codec_is_ass = (strcmp(tracks[sel].codec, "S_TEXT/ASS") == 0 || strcmp(tracks[sel].codec, "S_TEXT/SSA") == 0);

    // 3. Read Cues
    uint8_t *cuebuf = NULL;
    int cuelen_raw = 0;
    {
        uint8_t hdr[32];
        int hgot = th_read_at(&th, seg_start + cues_pos, hdr, sizeof(hdr));
        if (hgot < 8) { set_detail("读取 MKV Cues 段头失败"); goto done; }
        uint32_t cid; int64_t csz; int chl;
        if (ebml_header(hdr, hgot, 0, &cid, &csz, &chl) != 0 || cid != 0x1C53BB6B || csz <= 0) {
            set_detail("MKV Cues 索引头异常，无法定位字幕块");
            goto done;
        }
        cuelen_raw = (int)csz;
        if (cuelen_raw > (64 << 20)) { set_detail("MKV Cues 索引过大（%d 字节）", cuelen_raw); goto done; }
        cuebuf = (uint8_t *)malloc(cuelen_raw + 1);
        if (!cuebuf) { result = -1; goto done; }
        if (th_read_at(&th, seg_start + cues_pos + chl, cuebuf, cuelen_raw) != cuelen_raw) {
            free(cuebuf);
            set_detail("读取 MKV Cues 索引失败（Range 请求不完整）");
            goto done;
        }
        cuebuf[cuelen_raw] = 0;
    }
    int ncues = 0;
    if (parse_cues(cuebuf, cuelen_raw, tracks[sel].num, &cues, &ncues) != 0 || ncues == 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv cues has no entries for track %llu -> refuse full-file fallback", (unsigned long long)tracks[sel].num);
        free(cuebuf);
        set_detail("所选 MKV 字幕轨在 Cues 索引中没有任何条目，无法定位字幕块，已拒绝整文件读取");
        result = R_NO_CUES;
        goto done;
    }
    free(cuebuf);
    qsort(cues, ncues, sizeof(MkvCue), cmp_cue);
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv cues: %d entries for track %llu", ncues, (unsigned long long)tracks[sel].num);

    fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { result = -1; goto done; }

    // Parallel range fetch: each cue lives in a different cluster. Each worker
    // keeps one persistent HTTP/TLS connection; a cue costs one RTT.
    char **results = (char **)calloc((size_t)ncues, sizeof(char *));
    if (!results) { result = -1; goto done; }
    int nthreads = 12;
    if (nthreads > ncues) nthreads = ncues;
    if (nthreads < 1) nthreads = 1;
    pthread_t tids[32];
    MkvWorkerArg args[32];
    int done_count = 0;
    pthread_mutex_t done_mu;
    pthread_mutex_init(&done_mu, NULL);
    int started = 0;
    for (int t = 0; t < nthreads; t++) {
        args[t].tid = t;
        args[t].nthreads = nthreads;
        args[t].url = path;
        args[t].headers = headers;
        args[t].cues = cues;
        args[t].ncues = ncues;
        args[t].codec = tracks[sel].codec;
        args[t].seg_start = seg_start;
        args[t].results = results;
        args[t].done_count = &done_count;
        args[t].done_mu = &done_mu;
        args[t].missing = 0;
        args[t].track_num = (int)tracks[sel].num;
        if (pthread_create(&tids[t], NULL, mkv_worker, &args[t]) != 0) break;
        started++;
    }
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv workers started: %d", started);
    if (started == 0) {
        free(results);
        pthread_mutex_destroy(&done_mu);
        set_detail("无法启动字幕块拉取线程");
        result = R_FETCH_FAILED;
        goto done;
    }
    // If fewer threads started than planned, finish uncovered indices serially.
    if (started < nthreads) {
        for (int i = 0; i < ncues; i++) {
            if (results[i]) continue;
            if ((i % nthreads) < started) continue;
            int64_t base = seg_start + cues[i].cluster + cues[i].rel + 4;
            uint8_t lbuf[8192];
            int got2 = th_read_at(&th, base, lbuf, sizeof(lbuf) - 1);
            if (got2 > 0) {
                lbuf[got2] = 0;
                char *text = NULL;
                int maxk = got2 > 8 ? 8 : got2 - 1;
                for (int k = 0; k <= maxk; k++) {
                    uint8_t b0 = lbuf[k];
                    if (b0 != 0xA3 && b0 != 0xA0 && b0 != 0xA1) continue;
                    text = parse_sub_from_buf(lbuf, got2, k, tracks[sel].codec, (int)tracks[sel].num);
                    if (text) break;
                }
                if (text && text[0]) results[i] = text;
                else if (text) free(text);
            }
        }
    }
    int missing = 0;
    for (int t = 0; t < started; t++) {
        pthread_join(tids[t], NULL);
        missing += args[t].missing;
    }
    pthread_mutex_destroy(&done_mu);
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv parallel fetch done, missing=%d", missing);

    // Retry cues that failed (transient errors) on the main persistent connection.
    int retried = 0, recovered = 0;
    for (int i = 0; i < ncues; i++) {
        if (results[i]) continue;
        retried++;
        for (int attempt = 0; attempt < 5 && !results[i]; attempt++) {
            int64_t base = seg_start + cues[i].cluster + cues[i].rel + 4;
            uint8_t lbuf[8192];
            int got2 = th_read_at(&th, base, lbuf, sizeof(lbuf) - 1);
            if (got2 > 0) {
                lbuf[got2] = 0;
                char *text = NULL;
                int maxk = got2 > 8 ? 8 : got2 - 1;
                for (int k = 0; k <= maxk; k++) {
                    uint8_t b0 = lbuf[k];
                    if (b0 != 0xA3 && b0 != 0xA0 && b0 != 0xA1) continue;
                    text = parse_sub_from_buf(lbuf, got2, k, tracks[sel].codec, (int)tracks[sel].num);
                    if (text) break;
                }
                if (text && text[0]) { results[i] = text; recovered++; }
                else if (text) free(text);
            }
        }
    }
    if (retried > 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv retry: %d retried, %d recovered", retried, recovered);
    }

    int index = 0;
    for (int i = 0; i < ncues; i++) {
        char *text = results[i];
        if (!text || !text[0]) { if (text) free(text); continue; }
        int64_t start_ms = cues[i].time * ts_scale / 1000000;
        int64_t end_ms;
        if (cues[i].dur > 0) end_ms = start_ms + cues[i].dur * ts_scale / 1000000;
        else if (i + 1 < ncues) end_ms = cues[i + 1].time * ts_scale / 1000000;
        else end_ms = start_ms + 2000;
        if (end_ms <= start_ms) end_ms = start_ms + 1000;
        char t1[24], t2[24], hdrb[96];
        fmt_ts(start_ms, t1);
        fmt_ts(end_ms, t2);
        index++;
        int hlen = snprintf(hdrb, sizeof(hdrb), "%d\n%s --> %s\n", index, t1, t2);
        write_all(fd, hdrb, hlen);
        write_all(fd, text, (int)strlen(text));
        write_all(fd, "\n\n", 2);
        free(text);
    }
    free(results);
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv fast path done: %d cues (missing %d)", index, missing);
    if (index > 0) {
        set_detail("MKV 快速路径：字幕轨 #%llu (%s)，%d 条字幕，缺失 %d 条，仅用 Range 读取索引与字幕块",
                   (unsigned long long)tracks[sel].num, tracks[sel].codec, index, missing);
        result = index;
    } else {
        set_detail("MKV 快速路径未取到任何字幕（%d 条缺失；可能是服务器不支持多段 Range 或字幕块解析失败）", missing);
        result = R_FETCH_FAILED;
    }

done:
    if (fd >= 0) close(fd);
    if (cues) free(cues);
    if (seg) free(seg);
    th_free(&th);
    return result;
}

/* ---- MP4 / MOV sample-table fast extraction (non-fragmented) ----
 * Reads only the top-level box headers, the 'moov' box (sample tables) and
 * the subtitle samples themselves via HTTP Range.  Never reads mdat payload
 * (i.e. never reads the video/audio payload). */

#define MP4_MAX_TRACKS 32

typedef struct {
    int id;
    uint32_t timescale;
    int64_t media_time; /* from elst, -1 if none */
    char lang[8];
    char handler[8];
    char hname[128];
    char fmt[8];
    uint32_t *stts_cnt;
    uint32_t *stts_delta;
    int nstts;
    struct { uint32_t first_chunk, spc, sdi; } *stsc;
    int nstsc;
    uint64_t *chunks;
    int nchunks;
    uint32_t *sizes;
    uint32_t const_size;
    int nsamples;
    int is_text;
} Mp4Track;

typedef struct {
    int64_t off;
    uint32_t size;
    int64_t start_ms;
    int64_t dur_ms;
} Mp4Sample;

static uint16_t mp4_rb16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t mp4_rb32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mp4_rb64(const uint8_t *p)
{
    return ((uint64_t)mp4_rb32(p) << 32) | (uint64_t)mp4_rb32(p + 4);
}

static int mp4_box_hdr(const uint8_t *b, int len, int pos, char *type, int64_t *size, int *hdr)
{
    if (pos < 0 || pos + 8 > len) return -1;
    uint64_t sz = mp4_rb32(b + pos);
    memcpy(type, b + pos + 4, 4);
    type[4] = 0;
    int h = 8;
    if (sz == 1) {
        if (pos + 16 > len) return -1;
        sz = mp4_rb64(b + pos + 8);
        h = 16;
    } else if (sz == 0) {
        sz = (uint64_t)(len - pos);
    }
    if (sz < (uint64_t)h) return -1;
    *size = (int64_t)sz;
    *hdr = h;
    return 0;
}

static void mp4_parse_stbl(const uint8_t *b, int len, int off, int end, Mp4Track *t)
{
    int pos = off;
    while (pos + 8 <= end) {
        char typ[8]; int64_t sz; int h;
        if (mp4_box_hdr(b, len, pos, typ, &sz, &h) != 0) break;
        int p = pos + h;
        int64_t pe64 = (int64_t)pos + sz;
        if (pe64 > end) pe64 = end;
        int pe = (int)pe64;
        if (p <= pe) {
            if (!strcmp(typ, "stsd")) {
                if (p + 16 <= pe) {
                    uint32_t n = mp4_rb32(b + p + 4);
                    if (n > 0) { memcpy(t->fmt, b + p + 12, 4); t->fmt[4] = 0; }
                }
            } else if (!strcmp(typ, "stts")) {
                if (p + 8 <= pe) {
                    uint32_t n = mp4_rb32(b + p + 4);
                    if (n > 0 && n < 200000 && (int64_t)p + 8 + (int64_t)n * 8 <= pe) {
                        free(t->stts_cnt); free(t->stts_delta);
                        t->stts_cnt = (uint32_t *)calloc(n, sizeof(uint32_t));
                        t->stts_delta = (uint32_t *)calloc(n, sizeof(uint32_t));
                        if (t->stts_cnt && t->stts_delta) {
                            for (uint32_t i = 0; i < n; i++) {
                                t->stts_cnt[i] = mp4_rb32(b + p + 8 + 8 * i);
                                t->stts_delta[i] = mp4_rb32(b + p + 12 + 8 * i);
                            }
                            t->nstts = (int)n;
                        }
                    }
                }
            } else if (!strcmp(typ, "stsc")) {
                if (p + 8 <= pe) {
                    uint32_t n = mp4_rb32(b + p + 4);
                    if (n > 0 && n < 200000 && (int64_t)p + 8 + (int64_t)n * 12 <= pe) {
                        free(t->stsc);
                        t->stsc = calloc(n, sizeof(*t->stsc));
                        if (t->stsc) {
                            for (uint32_t i = 0; i < n; i++) {
                                t->stsc[i].first_chunk = mp4_rb32(b + p + 8 + 12 * i);
                                t->stsc[i].spc = mp4_rb32(b + p + 12 + 12 * i);
                                t->stsc[i].sdi = mp4_rb32(b + p + 16 + 12 * i);
                            }
                            t->nstsc = (int)n;
                        }
                    }
                }
            } else if (!strcmp(typ, "stsz")) {
                if (p + 12 <= pe) {
                    uint32_t csz = mp4_rb32(b + p + 4);
                    uint32_t n = mp4_rb32(b + p + 8);
                    if (n < 500000) {
                        free(t->sizes); t->sizes = NULL;
                        t->const_size = csz;
                        t->nsamples = (int)n;
                        if (csz == 0 && n > 0 && (int64_t)p + 12 + (int64_t)n * 4 <= pe) {
                            t->sizes = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
                            if (t->sizes) {
                                for (uint32_t i = 0; i < n; i++)
                                    t->sizes[i] = mp4_rb32(b + p + 12 + 4 * i);
                            }
                        }
                    }
                }
            } else if (!strcmp(typ, "stco") || !strcmp(typ, "co64")) {
                int wide = !strcmp(typ, "co64");
                if (p + 8 <= pe) {
                    uint32_t n = mp4_rb32(b + p + 4);
                    int esz = wide ? 8 : 4;
                    if (n > 0 && n < 500000 && (int64_t)p + 8 + (int64_t)n * esz <= pe) {
                        free(t->chunks);
                        t->chunks = (uint64_t *)malloc((size_t)n * sizeof(uint64_t));
                        if (t->chunks) {
                            for (uint32_t i = 0; i < n; i++)
                                t->chunks[i] = wide ? mp4_rb64(b + p + 8 + 8 * i) : (uint64_t)mp4_rb32(b + p + 8 + 4 * i);
                            t->nchunks = (int)n;
                        }
                    }
                }
            }
        }
        if (sz <= 0) break;
        pos = pe;
    }
}

static void mp4_parse_minf(const uint8_t *b, int len, int off, int end, Mp4Track *t)
{
    int pos = off;
    while (pos + 8 <= end) {
        char typ[8]; int64_t sz; int h;
        if (mp4_box_hdr(b, len, pos, typ, &sz, &h) != 0) break;
        int p = pos + h;
        int64_t pe64 = (int64_t)pos + sz;
        if (pe64 > end) pe64 = end;
        int pe = (int)pe64;
        if (!strcmp(typ, "stbl") && p <= pe) mp4_parse_stbl(b, len, p, pe, t);
        if (sz <= 0) break;
        pos = pe;
    }
}

static void mp4_parse_mdia(const uint8_t *b, int len, int off, int end, Mp4Track *t)
{
    int pos = off;
    while (pos + 8 <= end) {
        char typ[8]; int64_t sz; int h;
        if (mp4_box_hdr(b, len, pos, typ, &sz, &h) != 0) break;
        int p = pos + h;
        int64_t pe64 = (int64_t)pos + sz;
        if (pe64 > end) pe64 = end;
        int pe = (int)pe64;
        if (p <= pe) {
            if (!strcmp(typ, "mdhd")) {
                if (p + 4 <= pe) {
                    uint8_t ver = b[p];
                    if (ver == 1) {
                        if (p + 36 <= pe) {
                            t->timescale = mp4_rb32(b + p + 20);
                            uint16_t l = mp4_rb16(b + p + 32);
                            if (l) { t->lang[0] = (char)(((l >> 10) & 31) + 0x60); t->lang[1] = (char)(((l >> 5) & 31) + 0x60); t->lang[2] = (char)((l & 31) + 0x60); t->lang[3] = 0; }
                        }
                    } else {
                        if (p + 24 <= pe) {
                            t->timescale = mp4_rb32(b + p + 12);
                            uint16_t l = mp4_rb16(b + p + 20);
                            if (l) { t->lang[0] = (char)(((l >> 10) & 31) + 0x60); t->lang[1] = (char)(((l >> 5) & 31) + 0x60); t->lang[2] = (char)((l & 31) + 0x60); t->lang[3] = 0; }
                        }
                    }
                }
            } else if (!strcmp(typ, "hdlr")) {
                if (p + 24 <= pe) {
                    memcpy(t->handler, b + p + 8, 4);
                    t->handler[4] = 0;
                    int nlen = pe - (p + 24);
                    if (nlen > (int)sizeof(t->hname) - 1) nlen = (int)sizeof(t->hname) - 1;
                    if (nlen > 0) {
                        memcpy(t->hname, b + p + 24, nlen);
                        t->hname[nlen] = 0;
                        for (int i = 0; i < nlen; i++) if (t->hname[i] == 0) break;
                        t->hname[nlen] = 0;
                    }
                }
            } else if (!strcmp(typ, "minf")) {
                mp4_parse_minf(b, len, p, pe, t);
            }
        }
        if (sz <= 0) break;
        pos = pe;
    }
}

static void mp4_parse_trak(const uint8_t *b, int len, int off, int end, Mp4Track *t)
{
    int pos = off;
    while (pos + 8 <= end) {
        char typ[8]; int64_t sz; int h;
        if (mp4_box_hdr(b, len, pos, typ, &sz, &h) != 0) break;
        int p = pos + h;
        int64_t pe64 = (int64_t)pos + sz;
        if (pe64 > end) pe64 = end;
        int pe = (int)pe64;
        if (p <= pe) {
            if (!strcmp(typ, "tkhd")) {
                if (p + 4 <= pe) {
                    uint8_t ver = b[p];
                    if (ver == 1 && p + 24 <= pe) t->id = (int)mp4_rb32(b + p + 20);
                    else if (ver == 0 && p + 16 <= pe) t->id = (int)mp4_rb32(b + p + 12);
                }
            } else if (!strcmp(typ, "edts")) {
                int q = p;
                while (q + 8 <= pe) {
                    char et[8]; int64_t esz; int eh;
                    if (mp4_box_hdr(b, len, q, et, &esz, &eh) != 0) break;
                    int ep = q + eh;
                    int64_t epe = (int64_t)q + esz; if (epe > pe) epe = pe;
                    if (!strcmp(et, "elst") && ep + 8 <= epe) {
                        uint8_t ver = b[ep];
                        uint32_t n = mp4_rb32(b + ep + 4);
                        if (n > 0) {
                            if (ver == 1 && ep + 28 <= epe) {
                                int64_t mt = (int64_t)mp4_rb64(b + ep + 16);
                                if (mt > 0) t->media_time = mt;
                            } else if (ver == 0 && ep + 20 <= epe) {
                                int32_t mt = (int32_t)mp4_rb32(b + ep + 12);
                                if (mt > 0) t->media_time = mt;
                            }
                        }
                    }
                    if (esz <= 0) break;
                    q = (int)epe;
                }
            } else if (!strcmp(typ, "mdia")) {
                mp4_parse_mdia(b, len, p, pe, t);
            }
        }
        if (sz <= 0) break;
        pos = pe;
    }
    if (!t->lang[0]) strcpy(t->lang, "und");
    t->is_text = (!strcmp(t->handler, "text") || !strcmp(t->handler, "sbtl") ||
                  !strcmp(t->handler, "subt") || !strcmp(t->handler, "clcp")) &&
                 !strcmp(t->fmt, "tx3g");
}

static void mp4_free_track(Mp4Track *t)
{
    free(t->stts_cnt); free(t->stts_delta); free(t->stsc); free(t->chunks); free(t->sizes);
    t->stts_cnt = NULL; t->stts_delta = NULL; t->stsc = NULL; t->chunks = NULL; t->sizes = NULL;
}

static int mp4_select_track(Mp4Track *tracks, int n, int stream_index,
                            const char *want_lang, const char *want_title, const char *want_codec)
{
    if (stream_index >= 0 && stream_index < n && tracks[stream_index].is_text &&
        tracks[stream_index].nsamples > 0)
        return stream_index;
    int best = -1, best_score = -1;
    for (int i = 0; i < n; i++) {
        Mp4Track *t = &tracks[i];
        if (!t->is_text || t->nsamples <= 0 || t->nstsc <= 0 || t->nchunks <= 0) continue;
        int score = 1;
        if (want_title && want_title[0] && t->hname[0]) {
            if (strcasecmp(t->hname, want_title) == 0) score += 10;
            else if (strstr(t->hname, want_title) || strstr(want_title, t->hname)) score += 4;
        }
        if (want_lang && want_lang[0] && lang_equiv(t->lang, want_lang)) score += 5;
        if (score > best_score) { best_score = score; best = i; }
    }
    (void)want_codec;
    return best;
}

static int mp4_build_samples(Mp4Track *t, Mp4Sample **out_samples)
{
    int ns = t->nsamples;
    if (ns <= 0 || t->nchunks <= 0 || t->nstsc <= 0) return -1;
    if (!t->sizes && t->const_size == 0) return -1;
    Mp4Sample *arr = (Mp4Sample *)calloc((size_t)ns, sizeof(Mp4Sample));
    if (!arr) return -1;
    int si = 0, e = 0;
    for (int c = 1; c <= t->nchunks && si < ns; c++) {
        while (e + 1 < t->nstsc && (int64_t)t->stsc[e + 1].first_chunk <= c) e++;
        uint32_t spc = t->stsc[e].spc;
        if (spc == 0) spc = 1;
        uint64_t off = t->chunks[c - 1];
        for (uint32_t k = 0; k < spc && si < ns; k++) {
            uint32_t sz = t->sizes ? t->sizes[si] : t->const_size;
            arr[si].off = (int64_t)off;
            arr[si].size = sz;
            off += sz;
            si++;
        }
    }
    if (si == 0) { free(arr); return -1; }
    uint32_t ts = t->timescale ? t->timescale : 1000;
    int idx = 0;
    int64_t tt = 0;
    for (int i = 0; i < t->nstts && idx < ns; i++) {
        uint32_t cnt = t->stts_cnt[i];
        uint32_t delta = t->stts_delta[i];
        for (uint32_t j = 0; j < cnt && idx < ns; j++) {
            arr[idx].start_ms = (int64_t)((tt * 1000LL) / ts);
            arr[idx].dur_ms = (int64_t)(((int64_t)delta * 1000LL) / ts);
            tt += delta;
            idx++;
        }
    }
    for (; idx < ns; idx++) {
        arr[idx].start_ms = idx > 0 ? arr[idx - 1].start_ms + arr[idx - 1].dur_ms : 0;
        arr[idx].dur_ms = 1000;
    }
    if (t->media_time > 0) {
        int64_t shift = (int64_t)((t->media_time * 1000LL) / ts);
        for (int i = 0; i < ns; i++) {
            arr[i].start_ms -= shift;
            if (arr[i].start_ms < 0) arr[i].start_ms = 0;
        }
    }
    for (int i = 0; i < ns; i++) {
        if (arr[i].dur_ms <= 0) {
            if (i + 1 < ns && arr[i + 1].start_ms > arr[i].start_ms)
                arr[i].dur_ms = arr[i + 1].start_ms - arr[i].start_ms;
            else
                arr[i].dur_ms = 1000;
        }
    }
    *out_samples = arr;
    return si;
}

typedef struct {
    int start, end;         /* inclusive character (UTF-16 unit) range */
    unsigned char flags;    /* 1 bold, 2 italic, 4 underline */
    unsigned char r, g, b, a;
} Tx3gStyle;

typedef struct {
    char *p;
    size_t n, cap;
} Tx3gSink;

static int tx3g_put(Tx3gSink *s, const char *t, size_t len) {
    if (s->n + len + 1 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        while (nc < s->n + len + 1) nc *= 2;
        char *np = (char *)realloc(s->p, nc);
        if (!np) return 0;
        s->p = np;
        s->cap = nc;
    }
    memcpy(s->p + s->n, t, len);
    s->n += len;
    s->p[s->n] = 0;
    return 1;
}

static int tx3g_puts(Tx3gSink *s, const char *t) {
    return tx3g_put(s, t, strlen(t));
}

static int tx3g_fmt_color(Tx3gSink *s, const Tx3gStyle *st) {
    char buf[32];
    snprintf(buf, sizeof(buf), "<font color=\"#%02x%02x%02x\">", st->r, st->g, st->b);
    return tx3g_puts(s, buf);
}

/* True when the style differs from the default (upright white). */
static int tx3g_style_visible(const Tx3gStyle *st) {
    return (st->flags & 7) != 0 || !(st->r == 255 && st->g == 255 && st->b == 255);
}

static int tx3g_same_style(const Tx3gStyle *a, const Tx3gStyle *b) {
    return (a->flags & 7) == (b->flags & 7)
            && a->r == b->r && a->g == b->g && a->b == b->b;
}

static void tx3g_close(Tx3gSink *s, const Tx3gStyle *st) {
    if (!tx3g_style_visible(st)) return;
    if (st->flags & 4) tx3g_puts(s, "</u>");
    if (st->flags & 2) tx3g_puts(s, "</i>");
    if (st->flags & 1) tx3g_puts(s, "</b>");
    if (!(st->r == 255 && st->g == 255 && st->b == 255)) tx3g_puts(s, "</font>");
}

static void tx3g_open(Tx3gSink *s, const Tx3gStyle *st) {
    if (!tx3g_style_visible(st)) return;
    if (!(st->r == 255 && st->g == 255 && st->b == 255)) tx3g_fmt_color(s, st);
    if (st->flags & 1) tx3g_puts(s, "<b>");
    if (st->flags & 2) tx3g_puts(s, "<i>");
    if (st->flags & 4) tx3g_puts(s, "<u>");
}

/*
 * MP4 mov_text (tx3g) samples carry per-run style boxes ("styl") after the
 * text: face-style flags (bold/italic/underline) and colour. Turn them into
 * HTML-style tags so the italic/styled runs survive extraction into SRT.
 * Returns a newly allocated styled copy of txt, or NULL when nothing to do.
 */
static char *tx3g_apply_styles(const char *txt, int tl, const uint8_t *rest, int rlen) {
    Tx3gStyle styles[64];
    int ns = 0;
    int p = 0;
    while (p + 8 <= rlen) {
        uint32_t bs = ((uint32_t)rest[p] << 24) | ((uint32_t)rest[p + 1] << 16)
                | ((uint32_t)rest[p + 2] << 8) | (uint32_t)rest[p + 3];
        if (bs < 8 || p + (int)bs > rlen) break;
        if (memcmp(rest + p + 4, "styl", 4) == 0 && bs >= 10) {
            const uint8_t *q = rest + p + 8;
            int cnt = ((int)q[0] << 8) | q[1];
            q += 2;
            for (int i = 0; i < cnt && ns < 64; i++) {
                if ((int)(q - rest) + 12 > p + (int)bs) break;
                Tx3gStyle st;
                st.start = ((int)q[0] << 8) | q[1];
                st.end   = ((int)q[2] << 8) | q[3];
                /* font id (2) + flags (1) + font size (1) */
                st.flags = q[6];
                st.r = q[8]; st.g = q[9]; st.b = q[10]; st.a = q[11];
                if (st.end >= st.start) styles[ns++] = st;
                q += 12;
            }
        }
        p += (int)bs;
    }
    if (ns == 0) return NULL;
    int anyVisible = 0;
    for (int i = 0; i < ns; i++) if (tx3g_style_visible(&styles[i])) anyVisible = 1;
    if (!anyVisible) return NULL;

    Tx3gSink out;
    memset(&out, 0, sizeof(out));
    int cur = -1;          /* currently open style index, -1 = none */
    Tx3gStyle none;
    memset(&none, 0, sizeof(none));
    none.r = none.g = none.b = 255;
    int u16 = 0;           /* UTF-16 code unit index of the codepoint being emitted */
    int bi = 0;
    while (bi < tl) {
        unsigned char c = (unsigned char)txt[bi];
        int clen = 1;
        if ((c & 0xE0) == 0xC0) clen = 2;
        else if ((c & 0xF0) == 0xE0) clen = 3;
        else if ((c & 0xF8) == 0xF0) clen = 4;
        if (bi + clen > tl) clen = 1;
        int units = clen == 4 ? 2 : 1;
        int found = -1;
        for (int i = 0; i < ns; i++) {
            if (u16 >= styles[i].start && u16 <= styles[i].end) { found = i; break; }
        }
        Tx3gStyle want = found >= 0 ? styles[found] : none;
        Tx3gStyle prev = cur >= 0 ? styles[cur] : none;
        if (found != cur && !tx3g_same_style(&want, &prev)) {
            tx3g_close(&out, &prev);
            tx3g_open(&out, &want);
        }
        cur = found;
        if (!tx3g_put(&out, txt + bi, (size_t)clen)) { free(out.p); return NULL; }
        u16 += units;
        bi += clen;
    }
    Tx3gStyle prev = cur >= 0 ? styles[cur] : none;
    tx3g_close(&out, &prev);
    if (!out.p) return NULL;

    /* Re-apply the generic clean-up (escapes, UTF-8 sanitize, trim) around the
     * tagged text; HTML-style tags are left intact by clean_text. */
    char *clean = clean_text(out.p);
    free(out.p);
    return clean;
}

static char *parse_tx3g_sample(const uint8_t *p, int len)
{
    if (!p || len < 2) return NULL;
    int tl = ((int)p[0] << 8) | p[1];
    if (tl <= 0) return NULL;
    if (tl > len - 2) tl = len - 2;
    if (tl <= 0) return NULL;
    char *raw = (char *)malloc((size_t)tl + 1);
    if (!raw) return NULL;
    memcpy(raw, p + 2, (size_t)tl);
    raw[tl] = 0;
    char *clean = NULL;
    if (len > 2 + tl) clean = tx3g_apply_styles(raw, tl, p + 2 + tl, len - 2 - tl);
    if (!clean) clean = clean_text(raw);
    free(raw);
    return clean;
}

typedef struct {
    int tid;
    int nthreads;
    const char *url;
    const char *headers;
    Mp4Sample *samples;
    int nsamples;
    int64_t total;
    char **results;
    int *done_count;
    pthread_mutex_t *done_mu;
    int missing;
} Mp4WorkerArg;

static void *mp4_worker(void *argp)
{
    Mp4WorkerArg *w = (Mp4WorkerArg *)argp;
    TlsHttp http;
    if (th_open(&http, w->url, w->headers) != 0) {
        w->missing += (w->nsamples + w->nthreads - 1 - w->tid) / w->nthreads;
        return NULL;
    }
    TlsHttp *h = &http;
    const int BATCH = 24;
    int last_bucket = -1;
    for (int base = w->tid * BATCH; base < w->nsamples; base += w->nthreads * BATCH) {
        int cnt = w->nsamples - base;
        if (cnt > BATCH) cnt = BATCH;

        /* Per-sample clamped [start, end] intervals. */
        int64_t ss[24], se[24];
        int sl[24];
        int valid[24];
        int64_t total = w->total;
        for (int j = 0; j < cnt; j++) {
            Mp4Sample *sm = &w->samples[base + j];
            int64_t st = sm->off;
            int64_t want = (int64_t)sm->size + 8;
            if (want < 64) want = 64;
            int64_t en = st + want - 1;
            if (total > 0 && en >= total) en = total - 1;
            valid[j] = (st >= 0 && en >= st);
            ss[j] = st; se[j] = valid[j] ? en : st - 1;
            sl[j] = valid[j] ? (int)(en - st + 1) : 0;
            if (sl[j] > 65536) { sl[j] = 65536; se[j] = st + sl[j] - 1; }
        }

        /* Sort sample indices by start offset, then merge overlapping /
         * adjacent intervals so the server never has to coalesce ranges
         * itself (Apache merges overlapping ranges and breaks the mapping). */
        int order[24];
        int norder = 0;
        for (int j = 0; j < cnt; j++) if (valid[j]) order[norder++] = j;
        for (int a = 1; a < norder; a++) {
            int key = order[a];
            int b = a - 1;
            while (b >= 0 && ss[order[b]] > ss[key]) { order[b + 1] = order[b]; b--; }
            order[b + 1] = key;
        }
        int64_t ms[24], me[24];
        int mg[24]; /* sample j -> merged group */
        int mcnt = 0;
        for (int a = 0; a < norder; a++) {
            int j = order[a];
            if (mcnt > 0 && ss[j] <= me[mcnt - 1] + 1) {
                if (se[j] > me[mcnt - 1]) me[mcnt - 1] = se[j];
                mg[j] = mcnt - 1;
            } else {
                ms[mcnt] = ss[j]; me[mcnt] = se[j];
                mg[j] = mcnt;
                mcnt++;
            }
        }

        uint8_t *body = NULL;
        int blen = 0;
        char boundary[128];
        int mret = -1;
        if (mcnt > 0) {
            int64_t roffs[24];
            int rlens[24];
            for (int g = 0; g < mcnt; g++) {
                roffs[g] = ms[g];
                int64_t l = me[g] - ms[g] + 1;
                rlens[g] = l > 65536 ? 65536 : (int)l;
            }
            for (int attempt = 0; attempt < 2; attempt++) {
                mret = th_request_multi(h, roffs, rlens, mcnt, &body, &blen, boundary, sizeof(boundary));
                if (mret == 0 && boundary[0]) break;
                if (body) { free(body); body = NULL; }
            }
        }
        int got_multi = (mcnt > 0 && mret == 0 && boundary[0]);
        if (got_multi) {
            /* Cache the located part pointer per merged group. */
            const uint8_t *gdata[24];
            int glen[24];
            int gloaded[24];
            memset(gdata, 0, sizeof(gdata));
            memset(glen, 0, sizeof(glen));
            memset(gloaded, 0, sizeof(gloaded));
            for (int j = 0; j < cnt; j++) {
                if (!valid[j] || w->samples[base + j].size <= 2) continue;
                int g = mg[j];
                if (!gloaded[g]) {
                    gloaded[g] = 1;
                    const uint8_t *pd = NULL; int pl = 0;
                    if (multipart_part(body, blen, boundary, ms[g], &pd, &pl) == 0 && pd && pl > 0) {
                        gdata[g] = pd; glen[g] = pl;
                    }
                }
                char *text = NULL;
                if (gdata[g]) {
                    int64_t delta = ss[j] - ms[g];
                    if (delta >= 0 && delta < glen[g]) {
                        int pl = glen[g] - (int)delta;
                        if (pl > sl[j]) pl = sl[j];
                        text = parse_tx3g_sample(gdata[g] + delta, pl);
                    }
                }
                if (text && text[0]) w->results[base + j] = text;
                else { if (text) free(text); w->missing++; }
            }
            free(body);
        } else {
            if (body) free(body);
            for (int j = 0; j < cnt; j++) {
                if (!valid[j] || w->samples[base + j].size <= 2) continue;
                uint8_t buf[8192];
                int want = sl[j];
                if (want > (int)sizeof(buf) - 1) want = (int)sizeof(buf) - 1;
                if (want < 64) want = 64;
                int got = th_read_at(h, ss[j], buf, want);
                if (got <= 0) { th_close(h); got = th_read_at(h, ss[j], buf, want); }
                if (got <= 0) { w->missing++; continue; }
                buf[got] = 0;
                char *text = parse_tx3g_sample(buf, got);
                if (text && text[0]) w->results[base + j] = text;
                else { if (text) free(text); w->missing++; }
            }
        }
        pthread_mutex_lock(w->done_mu);
        *w->done_count += cnt;
        int d = *w->done_count;
        if (d / 64 != last_bucket) {
            last_bucket = d / 64;
            __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mp4 progress: %d/%d samples", d, w->nsamples);
        }
        pthread_mutex_unlock(w->done_mu);
    }
    th_free(&http);
    return NULL;
}
// Fast MP4 path: Range-read top-level box headers + moov + subtitle samples only.
// Returns samples written (>0) or R_* error code with detail in g_detail.
static int mp4_extract(const char *path, const char *headers, int stream_index,
                       const char *want_lang, const char *want_title, const char *want_codec,
                       const char *out)
{
    TlsHttp th;
    if (th_open(&th, path, headers) != 0) {
        set_detail("无法连接视频服务器（TLS/TCP 连接失败）");
        return R_CONNECT_FAILED;
    }
    int result = R_PARSE_FAILED;
    int fd = -1;
    uint8_t *moov = NULL;
    Mp4Track tracks[MP4_MAX_TRACKS];
    memset(tracks, 0, sizeof(tracks));
    Mp4Sample *samples = NULL;
    char **results = NULL;
    int ns = 0;
    int64_t total = -1;

    // 1. First 64KB: check container brand, also obtains total size from Content-Range.
    uint8_t *head = (uint8_t *)malloc(65537);
    if (!head) { result = -1; goto done; }
    int hgot = th_read_at(&th, 0, head, 65536);
    if (th.total <= 0) {
        free(head);
        set_detail("服务器不支持 HTTP Range（未返回总大小），已拒绝整文件读取");
        result = R_NO_RANGE;
        goto done;
    }
    total = th.total;
    if (hgot < 16) {
        free(head);
        set_detail("读取 MP4 文件头失败（got=%d）", hgot);
        goto done;
    }
    if (memcmp(head + 4, "ftyp", 4) != 0 && memcmp(head + 4, "styp", 4) != 0 &&
        memcmp(head + 4, "moov", 4) != 0 && memcmp(head + 4, "mdat", 4) != 0 &&
        memcmp(head + 4, "free", 4) != 0 && memcmp(head + 4, "wide", 4) != 0 &&
        memcmp(head + 4, "skip", 4) != 0) {
        free(head);
        set_detail("不是 MP4/MOV 文件（文件头类型 %c%c%c%c）",
                   head[4], head[5], head[6], head[7]);
        result = R_NOT_MP4;
        goto done;
    }
    free(head);

    // 2. Walk top-level boxes by only reading each box header (16 bytes), skip mdat via size.
    int64_t moov_off = -1, moov_sz = 0;
    int moov_hdr = 0;
    int64_t pos = 0;
    int boxes = 0;
    while (pos + 8 <= total && boxes < 64) {
        uint8_t bh[16];
        int bgot = th_read_at(&th, pos, bh, 16);
        if (bgot < 8) break;
        uint64_t bsz = mp4_rb32(bh);
        char typ[8];
        memcpy(typ, bh + 4, 4);
        typ[4] = 0;
        int bhdr = 8;
        if (bsz == 1) {
            if (bgot < 16) break;
            bsz = mp4_rb64(bh + 8);
            bhdr = 16;
        } else if (bsz == 0) {
            bsz = (uint64_t)(total - pos);
        }
        if (bsz < (uint64_t)bhdr) break;
        if (!strcmp(typ, "moov")) {
            moov_off = pos; moov_sz = (int64_t)bsz; moov_hdr = bhdr;
            break;
        }
        pos += (int64_t)bsz;
        boxes++;
    }
    if (moov_off < 0) {
        set_detail("MP4 中未找到 moov 索引盒（可能未写完或已损坏）");
        result = R_NO_MOOV;
        goto done;
    }
    int64_t moov_payload = moov_sz - moov_hdr;
    if (moov_payload <= 0 || moov_payload > (64LL << 20)) {
        set_detail("MP4 moov 索引大小异常（%lld 字节）", (long long)moov_payload);
        goto done;
    }
    moov = (uint8_t *)malloc((size_t)moov_payload + 1);
    if (!moov) { result = -1; goto done; }
    if (th_read_at(&th, moov_off + moov_hdr, moov, (int)moov_payload) != (int)moov_payload) {
        set_detail("读取 MP4 moov 索引失败（Range 请求不完整）");
        goto done;
    }
    moov[moov_payload] = 0;
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
            "[native] mp4 moov at %lld size %lld (payload %lld of total %lld)",
            (long long)moov_off, (long long)moov_sz, (long long)moov_payload, (long long)total);

    // 3. Parse moov children: tracks + fragmented (mvex) detection.
    int fragmented = 0;
    int ntracks = 0;
    {
        int p = 0;
        int mlen = (int)moov_payload;
        while (p + 8 <= mlen) {
            char typ[8]; int64_t sz; int h;
            if (mp4_box_hdr(moov, mlen, p, typ, &sz, &h) != 0) break;
            int q = p + h;
            int64_t qe64 = (int64_t)p + sz;
            if (qe64 > mlen) qe64 = mlen;
            int qe = (int)qe64;
            if (!strcmp(typ, "mvex")) fragmented = 1;
            if (!strcmp(typ, "trak") && ntracks < MP4_MAX_TRACKS && q <= qe) {
                memset(&tracks[ntracks], 0, sizeof(tracks[ntracks]));
                tracks[ntracks].media_time = -1;
                mp4_parse_trak(moov, mlen, q, qe, &tracks[ntracks]);
                ntracks++;
            }
            if (sz <= 0) break;
            p = qe;
        }
    }
    if (fragmented) {
        set_detail("fragmented MP4（moov 内带 mvex，常见于流媒体录制），没有集中 sample table，无法仅取字幕样本，已拒绝整文件读取");
        result = R_FRAGMENTED_MP4;
        goto done;
    }
    if (ntracks <= 0) {
        set_detail("MP4 中没有解析到任何轨道");
        goto done;
    }
    for (int i = 0; i < ntracks; i++) {
        Mp4Track *t = &tracks[i];
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
                "[native] mp4 track[%d] id=%d handler=%s fmt=%s lang=%s name=%s samples=%d chunks=%d%s",
                i, t->id, t->handler, t->fmt, t->lang, t->hname, t->nsamples, t->nchunks,
                t->is_text ? " TEXT" : "");
    }
    int sel = mp4_select_track(tracks, ntracks, stream_index, want_lang, want_title, want_codec);
    if (sel < 0) {
        set_detail("MP4 中没有 mov_text(tx3g) 文本字幕轨（可能只有图片字幕或字幕格式不支持）");
        result = R_NO_TEXT_TRACK;
        goto done;
    }
    ns = mp4_build_samples(&tracks[sel], &samples);
    if (ns <= 0) {
        set_detail("MP4 字幕轨 sample table 解析失败（stsc/stsz/stco 不完整）");
        goto done;
    }
    // sanity: all samples must be inside file
    for (int i = 0; i < ns; i++) {
        if (samples[i].off < 0 || samples[i].off + samples[i].size > total) {
            set_detail("MP4 字幕轨样本偏移超出文件范围（sample %d off=%lld size=%u total=%lld）",
                       i, (long long)samples[i].off, samples[i].size, (long long)total);
            result = R_PARSE_FAILED;
            goto done;
        }
    }
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
            "[native] mp4 selected track[%d] id=%d fmt=%s lang=%s name=%s: %d samples",
            sel, tracks[sel].id, tracks[sel].fmt, tracks[sel].lang, tracks[sel].hname, ns);

    fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { result = -1; goto done; }

    results = (char **)calloc((size_t)ns, sizeof(char *));
    if (!results) { result = -1; goto done; }
    int nthreads = 12;
    if (nthreads > ns) nthreads = ns;
    if (nthreads < 1) nthreads = 1;
    pthread_t tids[32];
    Mp4WorkerArg args[32];
    int done_count = 0;
    pthread_mutex_t done_mu;
    pthread_mutex_init(&done_mu, NULL);
    int started = 0;
    for (int t = 0; t < nthreads; t++) {
        args[t].tid = t;
        args[t].nthreads = nthreads;
        args[t].url = path;
        args[t].headers = headers;
        args[t].samples = samples;
        args[t].nsamples = ns;
        args[t].total = total;
        args[t].results = results;
        args[t].done_count = &done_count;
        args[t].done_mu = &done_mu;
        args[t].missing = 0;
        if (pthread_create(&tids[t], NULL, mp4_worker, &args[t]) != 0) break;
        started++;
    }
    if (started == 0) {
        pthread_mutex_destroy(&done_mu);
        set_detail("无法启动字幕样本拉取线程");
        result = R_FETCH_FAILED;
        goto done;
    }
    int missing = 0;
    for (int t = 0; t < started; t++) {
        pthread_join(tids[t], NULL);
        missing += args[t].missing;
    }
    pthread_mutex_destroy(&done_mu);

    // Retry failed samples serially on the main connection.
    int retried = 0, recovered = 0;
    for (int i = 0; i < ns; i++) {
        if (results[i] || samples[i].size <= 2) continue;
        retried++;
        for (int attempt = 0; attempt < 3 && !results[i]; attempt++) {
            uint8_t lbuf[8192];
            int want = (int)samples[i].size + 8;
            if (want > (int)sizeof(lbuf) - 1) want = (int)sizeof(lbuf) - 1;
            if (want < 64) want = 64;
            int got2 = th_read_at(&th, samples[i].off, lbuf, want);
            if (got2 > 0) {
                char *text = parse_tx3g_sample(lbuf, got2);
                if (text && text[0]) { results[i] = text; recovered++; }
                else if (text) free(text);
            }
        }
    }
    if (retried > 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
                "[native] mp4 retry: %d retried, %d recovered", retried, recovered);
    }

    int index = 0;
    for (int i = 0; i < ns; i++) {
        char *text = results[i];
        if (!text || !text[0]) { if (text) free(text); continue; }
        int64_t start_ms = samples[i].start_ms;
        int64_t end_ms = start_ms + samples[i].dur_ms;
        if (end_ms <= start_ms) end_ms = start_ms + 1000;
        char t1[24], t2[24], hdrb[96];
        fmt_ts(start_ms, t1);
        fmt_ts(end_ms, t2);
        index++;
        int hlen = snprintf(hdrb, sizeof(hdrb), "%d\n%s --> %s\n", index, t1, t2);
        write_all(fd, hdrb, hlen);
        write_all(fd, text, (int)strlen(text));
        write_all(fd, "\n\n", 2);
        free(text);
        results[i] = NULL;
    }
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
            "[native] mp4 fast path done: %d cues (missing %d)", index, missing);
    if (index > 0) {
        set_detail("MP4 快速路径：轨道 #%d (%s/%s)，%d 条字幕，%d 样本，仅用 Range 读取 moov 与字幕样本（总读取约 %lld KB）",
                   tracks[sel].id, tracks[sel].handler, tracks[sel].hname, index, ns,
                   (long long)((moov_payload + (int64_t)ns * 4096) / 1024));
        result = index;
    } else {
        set_detail("MP4 快速路径未取到任何字幕（%d 个样本缺失；可能是服务器不支持多段 Range 或 tx3g 解析失败）", missing);
        result = R_FETCH_FAILED;
    }

done:
    if (fd >= 0) close(fd);
    if (results) {
        for (int i = 0; i < ns; i++) { if (results[i]) free(results[i]); }
        free(results);
    }
    if (samples) free(samples);
    if (moov) free(moov);
    for (int i = 0; i < MP4_MAX_TRACKS; i++) mp4_free_track(&tracks[i]);
    th_free(&th);
    return result;
}

/* ---- Legacy demux/decoder path (LOCAL FILES ONLY; never used for URLs) ---- */

static int legacy_demux_extract(const char *path, const char *headers,
                                int stream_index, const char *want_lang,
                                const char *want_title, const char *out) {
    int result = 0;
    int fd = -1;
    AVFormatContext *fmt = NULL;
    AVCodecContext *cc = NULL;
    AVPacket *pkt = NULL;
    AVDictionary *opts = NULL;

    if (headers && headers[0]) av_dict_set(&opts, "headers", headers, 0);
    av_dict_set(&opts, "rw_timeout", "60000000", 0);
    av_dict_set(&opts, "multiple_requests", "1", 0);
    av_dict_set(&opts, "seekable", "1", 0);

    int ret = avformat_open_input(&fmt, path, NULL, &opts);
    av_dict_free(&opts);
    if (ret < 0 || !fmt) { result = -3; goto done; }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) { result = -3; goto done; }

    for (int i = 0; i < (int)fmt->nb_streams; i++) {
        AVStream *s2 = fmt->streams[i];
        if (!s2 || !s2->codecpar) continue;
        AVDictionaryEntry *le = av_dict_get(s2->metadata, "language", NULL, 0);
        AVDictionaryEntry *te = av_dict_get(s2->metadata, "title", NULL, 0);
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
                "[native] stream %d type=%d codec=%d lang=%s title=%s",
                i, (int)s2->codecpar->codec_type, (int)s2->codecpar->codec_id,
                le ? le->value : "", te ? te->value : "");
    }

    int chosen = -1;
    if (stream_index >= 0 && stream_index < (int)fmt->nb_streams) {
        AVStream *s2 = fmt->streams[stream_index];
        if (s2 && s2->codecpar && s2->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) chosen = stream_index;
    }
    if (chosen < 0) {
        int best_score = -1;
        for (int i = 0; i < (int)fmt->nb_streams; i++) {
            AVStream *s2 = fmt->streams[i];
            if (!s2 || !s2->codecpar || s2->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
            if (is_bitmap_codec(s2->codecpar->codec_id)) continue;
            AVDictionaryEntry *le = av_dict_get(s2->metadata, "language", NULL, 0);
            AVDictionaryEntry *te = av_dict_get(s2->metadata, "title", NULL, 0);
            int score = 1;
            if (want_title && want_title[0] && te && te->value) {
                if (strcasecmp(te->value, want_title) == 0) score += 10;
                else if (strstr(te->value, want_title) || strstr(want_title, te->value)) score += 4;
            }
            if (want_lang && want_lang[0] && le && le->value && lang_equiv(le->value, want_lang)) score += 5;
            if (score > best_score) { best_score = score; chosen = i; }
        }
    }
    if (chosen < 0) { result = -4; goto done; }
    if (chosen != stream_index) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
                "[native] remapped stream index %d -> %d", (int)stream_index, chosen);
    }
    AVStream *st = fmt->streams[chosen];
    enum AVCodecID cid = st->codecpar->codec_id;
    if (is_bitmap_codec(cid)) { result = -2; goto done; }
    const AVCodec *dec = avcodec_find_decoder(cid);
    if (!dec) { result = -5; goto done; }
    cc = avcodec_alloc_context3(dec);
    if (!cc) { result = -5; goto done; }
    if (avcodec_parameters_to_context(cc, st->codecpar) < 0) { result = -5; goto done; }
    cc->pkt_timebase = st->time_base;
    if (avcodec_open2(cc, dec, NULL) < 0) { result = -5; goto done; }
    pkt = av_packet_alloc();
    if (!pkt) { result = -5; goto done; }
    fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { result = -1; goto done; }

    int index = 0;
    int last_err = 0;
    int64_t max_reads = 0;
    while ((ret = av_read_frame(fmt, pkt)) >= 0) {
        if (pkt->stream_index == chosen) {
            AVSubtitle sub;
            memset(&sub, 0, sizeof(sub));
            int got = 0;
            int dr = avcodec_decode_subtitle2(cc, &sub, &got, pkt);
            if (dr < 0) last_err = dr;
            else if (got && sub.num_rects > 0) {
                char *text = NULL;
                size_t text_len = 0;
                for (unsigned i = 0; i < sub.num_rects; i++) {
                    AVSubtitleRect *r = sub.rects[i];
                    if (!r) continue;
                    const char *raw = NULL;
                    if (r->ass && r->ass[0]) {
                        raw = ass_payload_text(r->ass);
                        if (raw == r->ass && strncmp(raw, "Dialogue:", 9) == 0) {
                            const char *p2 = raw;
                            for (int k = 0; k < 9; k++) {
                                const char *q = strchr(p2, ',');
                                if (!q) break;
                                p2 = q + 1;
                            }
                            raw = p2;
                        }
                    } else if (r->text && r->text[0]) raw = r->text;
                    if (!raw || !raw[0]) continue;
                    char *ct = clean_text(raw);
                    if (!ct || !ct[0]) { if (ct) free(ct); continue; }
                    size_t cl = strlen(ct);
                    char *nt = (char *)realloc(text, text_len + (text_len ? 1 : 0) + cl + 1);
                    if (!nt) { free(ct); break; }
                    text = nt;
                    if (text_len) text[text_len++] = '\n';
                    memcpy(text + text_len, ct, cl);
                    text_len += cl;
                    text[text_len] = '\0';
                    free(ct);
                }
                if (text && text_len > 0) {
                    int64_t base_us;
                    if (sub.pts != AV_NOPTS_VALUE) base_us = sub.pts;
                    else if (pkt->pts != AV_NOPTS_VALUE) base_us = pts_to_ms(pkt->pts, st->time_base) * 1000;
                    else base_us = 0;
                    int64_t base_ms = base_us / 1000;
                    int64_t start_ms = base_ms + (int64_t)sub.start_display_time;
                    int64_t end_ms = base_ms + (int64_t)sub.end_display_time;
                    if (end_ms <= start_ms) {
                        if (pkt->duration > 0) end_ms = start_ms + pts_to_ms(pkt->duration, st->time_base);
                        else end_ms = start_ms + 2000;
                    }
                    char ts1[24], ts2[24], hdrb[96];
                    fmt_ts(start_ms, ts1);
                    fmt_ts(end_ms, ts2);
                    index++;
                    int hl = snprintf(hdrb, sizeof(hdrb), "%d\n%s --> %s\n", index, ts1, ts2);
                    write_all(fd, hdrb, hl);
                    write_all(fd, text, (int)text_len);
                    write_all(fd, "\n\n", 2);
                    free(text);
                } else if (text) free(text);
            }
            avsubtitle_free(&sub);
        }
        av_packet_unref(pkt);
        max_reads++;
    }
    if (index == 0) result = last_err < 0 ? -6 : 0;
    else result = index;

done:
    if (fd >= 0) close(fd);
    if (pkt) av_packet_free(&pkt);
    if (cc) avcodec_free_context(&cc);
    if (fmt) avformat_close_input(&fmt);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_eta_neosubs_NativeExtract_extractSubtitle(
        JNIEnv *env, jclass cls,
        jstring jpath, jstring jheaders, jint stream_index,
        jstring jlang, jstring jtitle, jstring jcodec, jstring jout) {
    if (!jpath || !jout) return -1;
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    const char *headers = jheaders ? (*env)->GetStringUTFChars(env, jheaders, NULL) : NULL;
    const char *out = (*env)->GetStringUTFChars(env, jout, NULL);
    const char *want_lang = jlang ? (*env)->GetStringUTFChars(env, jlang, NULL) : NULL;
    const char *want_title = jtitle ? (*env)->GetStringUTFChars(env, jtitle, NULL) : NULL;
    const char *want_codec = jcodec ? (*env)->GetStringUTFChars(env, jcodec, NULL) : NULL;
    int result = -1;
    g_detail[0] = 0;
    if (path && out) {
        if (bind_ffmpeg() <= 0) {
            set_detail("无法加载播放器自带的 libffmpeg.so");
            result = -7;
        } else {
            if (!g_net_inited) { avformat_network_init(); g_net_inited = 1; }
            av_log_set_level(AV_LOG_ERROR);
            int is_net = (strncasecmp(path, "http://", 7) == 0 || strncasecmp(path, "https://", 8) == 0);
            if (is_net) {
                /* NETWORK: Range-only fast paths.  Whole-file sequential demux
                 * is strictly forbidden here; on any mismatch we return a
                 * specific error + reason instead. */
                int tnum = -1, is_ass = 0;
                int r = mkv_cues_extract(path, headers, want_lang, want_title, want_codec, out, &tnum, &is_ass);
                if (r > 0) {
                    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] fast MKV path result=%d track=%d ass=%d detail=%s", r, tnum, is_ass, g_detail);
                    result = r;
                } else if (r == R_NOT_MKV) {
                    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] not MKV (%s), trying MP4 fast path", g_detail);
                    int r2 = mp4_extract(path, headers, (int)stream_index, want_lang, want_title, want_codec, out);
                    if (r2 == R_NOT_MP4) {
                        char why[192];
                        snprintf(why, sizeof(why), "%s", g_detail);
                        set_detail("不支持的容器（%s），且不是 MKV/MP4，无法仅按索引取字幕块；已拒绝整文件读取", why);
                        result = R_UNSUPPORTED_CONTAINER;
                    } else {
                        result = r2;
                    }
                    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] MP4 fast path result=%d detail=%s", result, g_detail);
                } else {
                    /* MKV detected but cannot use Range fast path: refuse full-file fallback. */
                    result = r;
                    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] MKV fast path refused result=%d detail=%s", result, g_detail);
                }
            } else {
                set_detail("本地文件：使用 FFmpeg 本地解复用（不联网、不下载视频流）");
                result = legacy_demux_extract(path, headers, (int)stream_index, want_lang, want_title, out);
                __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] local demux result=%d detail=%s", result, g_detail);
            }
        }
    } else {
        set_detail("参数为空");
    }
    if (path) (*env)->ReleaseStringUTFChars(env, jpath, path);
    if (headers) (*env)->ReleaseStringUTFChars(env, jheaders, headers);
    if (out) (*env)->ReleaseStringUTFChars(env, jout, out);
    if (want_lang) (*env)->ReleaseStringUTFChars(env, jlang, want_lang);
    if (want_title) (*env)->ReleaseStringUTFChars(env, jtitle, want_title);
    if (want_codec) (*env)->ReleaseStringUTFChars(env, jcodec, want_codec);
    return (jint)result;
}

JNIEXPORT jstring JNICALL
Java_com_eta_neosubs_NativeExtract_lastStatus(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, g_detail[0] ? g_detail : "");
}
