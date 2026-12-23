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

static int th_connect(TlsHttp *h) {
    th_close(h);
    char uri[512];
    snprintf(uri, sizeof(uri), "%s://%s:%d", h->tls ? "tls" : "tcp", h->host, h->port);
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "rw_timeout", "15000000", 0);
    if (h->tls) av_dict_set(&opts, "verify", "0", 0);
    int ret = avio_open2(&h->pb, uri, AVIO_FLAG_READ | AVIO_FLAG_WRITE, NULL, &opts);
    av_dict_free(&opts);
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

static char *clean_text(const char *src) {
    if (!src) return NULL;
    size_t n = strlen(src);
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    size_t w = 0;
    int in_brace = 0;
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        if (c == '{') { in_brace = 1; continue; }
        if (c == '}' && in_brace) { in_brace = 0; continue; }
        if (in_brace) continue;
        if (c == '\\' && i + 1 < n) {
            char d = src[i + 1];
            if (d == 'N' || d == 'n') { out[w++] = '\n'; i++; continue; }
            else if (d == 'h') { out[w++] = ' '; i++; continue; }
        }
        if (c == '\r') continue;
        out[w++] = c;
    }
    out[w] = '\0';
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
static char *parse_sub_from_buf(const uint8_t *buf, int got, int q, const char *codec) {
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
                        text = parse_sub_from_buf(tmp, pl, k, w->codec);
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
                    text = parse_sub_from_buf(buf, got, k, w->codec);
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

// Try the fast Matroska/Cues path.
// Returns cues written (>0), or -8 when this path is not applicable (fallback).
static int mkv_cues_extract(const char *path, const char *headers,
                            const char *want_lang, const char *want_title, const char *want_codec,
                            const char *out, int *out_track_num, int *out_codec_is_ass) {
    TlsHttp th;
    if (th_open(&th, path, headers) != 0) {
        return -8;
    }
    int result = -8;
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
    if (got < 64) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv header read failed got=%d", got);
        goto done;
    }
    seg[got] = 0;
    int p = 0;
    uint32_t id; int64_t sz; int hl;
    if (ebml_header(seg, got, p, &id, &sz, &hl) != 0 || id != 0x1A45DFA3) goto done;
    p += hl + (int)sz;
    if (p >= got) goto done;
    if (ebml_header(seg, got, p, &id, &sz, &hl) != 0 || id != 0x18538067) goto done;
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
    if (tracks_pos < 0 || cues_pos < 0) goto done;
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs",
            "[native] mkv tracks_pos=%lld cues_pos=%lld ts_scale=%lld",
            (long long)tracks_pos, (long long)cues_pos, (long long)ts_scale);

    // 2. Read Tracks
    uint8_t *trbuf = NULL;
    int trlen = 0;
    {
        uint8_t hdr[32];
        int hgot = th_read_at(&th, seg_start + tracks_pos, hdr, sizeof(hdr));
        if (hgot < 8) goto done;
        uint32_t tid; int64_t tsz; int thl;
        if (ebml_header(hdr, hgot, 0, &tid, &tsz, &thl) != 0 || tid != 0x1654AE6B || tsz <= 0) goto done;
        trlen = (int)tsz;
        if (trlen > 4 << 20) goto done;
        trbuf = (uint8_t *)malloc(trlen + 1);
        if (!trbuf) goto done;
        if (th_read_at(&th, seg_start + tracks_pos + thl, trbuf, trlen) != trlen) { free(trbuf); goto done; }
        trbuf[trlen] = 0;
    }
    MkvTrack tracks[64];
    int ntracks = parse_tracks(trbuf, trlen, tracks, 64);
    free(trbuf);
    int sel = select_mkv_track(tracks, ntracks, want_lang, want_title, want_codec);
    if (sel < 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv no suitable text subtitle track among %d", ntracks);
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
        if (hgot < 8) goto done;
        uint32_t cid; int64_t csz; int chl;
        if (ebml_header(hdr, hgot, 0, &cid, &csz, &chl) != 0 || cid != 0x1C53BB6B || csz <= 0) goto done;
        cuelen_raw = (int)csz;
        if (cuelen_raw > (64 << 20)) goto done;
        cuebuf = (uint8_t *)malloc(cuelen_raw + 1);
        if (!cuebuf) goto done;
        if (th_read_at(&th, seg_start + cues_pos + chl, cuebuf, cuelen_raw) != cuelen_raw) { free(cuebuf); goto done; }
        cuebuf[cuelen_raw] = 0;
    }
    int ncues = 0;
    if (parse_cues(cuebuf, cuelen_raw, tracks[sel].num, &cues, &ncues) != 0 || ncues == 0) {
        __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv cues has no entries for track %llu -> fallback", (unsigned long long)tracks[sel].num);
        free(cuebuf);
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
        if (pthread_create(&tids[t], NULL, mkv_worker, &args[t]) != 0) break;
        started++;
    }
    __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] mkv workers started: %d", started);
    if (started == 0) {
        free(results);
        pthread_mutex_destroy(&done_mu);
        result = -8;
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
                    text = parse_sub_from_buf(lbuf, got2, k, tracks[sel].codec);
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
                    text = parse_sub_from_buf(lbuf, got2, k, tracks[sel].codec);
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
    result = index > 0 ? index : -8;

done:
    if (fd >= 0) close(fd);
    if (cues) free(cues);
    if (seg) free(seg);
    th_free(&th);
    return result;
}

/* ---- Legacy demux/decoder path (all formats) ---- */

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
    if (path && out) {
        if (bind_ffmpeg() <= 0) {
            result = -7;
        } else {
            if (!g_net_inited) { avformat_network_init(); g_net_inited = 1; }
            av_log_set_level(AV_LOG_ERROR);
            int tnum = -1, is_ass = 0;
            int fast = mkv_cues_extract(path, headers, want_lang, want_title, want_codec, out, &tnum, &is_ass);
            if (fast > 0) {
                __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] fast MKV path result=%d track=%d ass=%d", fast, tnum, is_ass);
                result = fast;
            } else if (fast != -8 && fast != 0) {
                result = fast;
            } else {
                __android_log_print(ANDROID_LOG_INFO, "EtaNeoSubs", "[native] fallback to demux path");
                result = legacy_demux_extract(path, headers, (int)stream_index, want_lang, want_title, out);
            }
        }
    }
    if (path) (*env)->ReleaseStringUTFChars(env, jpath, path);
    if (headers) (*env)->ReleaseStringUTFChars(env, jheaders, headers);
    if (out) (*env)->ReleaseStringUTFChars(env, jout, out);
    if (want_lang) (*env)->ReleaseStringUTFChars(env, jlang, want_lang);
    if (want_title) (*env)->ReleaseStringUTFChars(env, jtitle, want_title);
    if (want_codec) (*env)->ReleaseStringUTFChars(env, jcodec, want_codec);
    return (jint)result;
}
