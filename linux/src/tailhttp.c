#include "tailhttp.h"
#include "tr_json.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TAILHTTP_MAX_HEADER_BYTES (64 * 1024)
#define TAILHTTP_MAX_BODY_BYTES   (4 * 1024 * 1024)
#define TAILHTTP_MAX_CONNS        64

struct tailhttp_conn {
    int fd;
    char peer_ip[64];
    uint8_t *rx_buf;
    size_t rx_len;
    size_t rx_pos;
    size_t rx_cap;
    int64_t content_length;
    bool chunked;
    bool response_sent;
    tailhttp_server_t *srv;
};

struct tailhttp_server {
    char bind_addr[64];
    uint16_t port;
    int listen_fd;
    int wake_pipe[2];
    tailhttp_handler_cb on_request;
    tailhttp_is_streaming_cb is_streaming;
    void *userdata;
    pthread_t accept_thread;
    bool started;
    atomic_bool running;
    atomic_int active_conns;
};

#define TAILHTTP_PACER_INITIAL_YIELD_CAP_BPS (2ULL * 1024ULL * 1024ULL)
#define TAILHTTP_PACER_MIN_YIELD_CAP_BPS     (512ULL * 1024ULL)
#define TAILHTTP_PACER_MAX_YIELD_CAP_BPS     (32ULL * 1024ULL * 1024ULL)
#define TAILHTTP_PACER_DECREASE_COOLDOWN_NS  500000000ULL
#define TAILHTTP_PACER_RECOVERY_DELAY_NS     2000000000ULL
#define TAILHTTP_PACER_RECOVERY_STEP_NS      1000000000ULL
#define TAILHTTP_PACER_MAX_BURST_NS          20000000ULL
#define TAILHTTP_PACER_MAX_SINGLE_WAIT_NS    250000000ULL
#define TAILHTTP_PACER_ABORT_SLICE_NS        50000000ULL

typedef struct {
    pthread_mutex_t mu;
    _Atomic uint64_t cap_bps;
    int active_sessions;
    uint64_t last_congestion_ns;
    uint64_t last_adjust_ns;
    uint64_t next_allowed_ns;
} tailhttp_pacer_t;

static tailhttp_pacer_t g_pacer = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cap_bps = 0,
    .active_sessions = 0,
    .last_congestion_ns = 0,
    .last_adjust_ns = 0,
    .next_allowed_ns = 0,
};

static uint64_t pacer_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t tailhttp_pacer_current_cap_bps(void) {
    return atomic_load_explicit(&g_pacer.cap_bps, memory_order_acquire);
}

void tailhttp_pacer_session_started(void) {
    pthread_mutex_lock(&g_pacer.mu);
    g_pacer.active_sessions++;
    pthread_mutex_unlock(&g_pacer.mu);
}

void tailhttp_pacer_session_ended(void) {
    pthread_mutex_lock(&g_pacer.mu);
    if (g_pacer.active_sessions > 0) {
        g_pacer.active_sessions--;
    }
    if (g_pacer.active_sessions == 0) {
        atomic_store_explicit(&g_pacer.cap_bps, 0, memory_order_release);
        g_pacer.last_congestion_ns = 0;
        g_pacer.last_adjust_ns = 0;
        g_pacer.next_allowed_ns = 0;
    }
    pthread_mutex_unlock(&g_pacer.mu);
}

void tailhttp_pacer_note_congestion(void) {
    uint64_t now = pacer_monotonic_ns();
    pthread_mutex_lock(&g_pacer.mu);
    if (g_pacer.active_sessions <= 0) {
        pthread_mutex_unlock(&g_pacer.mu);
        return;
    }
    g_pacer.last_congestion_ns = now;
    uint64_t cap = atomic_load_explicit(&g_pacer.cap_bps, memory_order_relaxed);
    if (cap == 0) {
        atomic_store_explicit(&g_pacer.cap_bps, TAILHTTP_PACER_INITIAL_YIELD_CAP_BPS, memory_order_release);
        g_pacer.last_adjust_ns = now;
    } else if (now >= g_pacer.last_adjust_ns &&
               (now - g_pacer.last_adjust_ns) >= TAILHTTP_PACER_DECREASE_COOLDOWN_NS) {
        uint64_t next_cap = cap / 2ULL;
        if (next_cap < TAILHTTP_PACER_MIN_YIELD_CAP_BPS) {
            next_cap = TAILHTTP_PACER_MIN_YIELD_CAP_BPS;
        }
        atomic_store_explicit(&g_pacer.cap_bps, next_cap, memory_order_release);
        g_pacer.last_adjust_ns = now;
    }
    pthread_mutex_unlock(&g_pacer.mu);
}

static uint64_t pacer_reserve_deadline_ns(size_t bytes) {
    if (bytes == 0 || atomic_load_explicit(&g_pacer.cap_bps, memory_order_acquire) == 0) {
        return 0;
    }
    uint64_t now = pacer_monotonic_ns();
    pthread_mutex_lock(&g_pacer.mu);
    uint64_t cap = atomic_load_explicit(&g_pacer.cap_bps, memory_order_relaxed);
    if (cap == 0 || g_pacer.active_sessions <= 0) {
        pthread_mutex_unlock(&g_pacer.mu);
        return 0;
    }
    uint64_t recovery_start = g_pacer.last_congestion_ns + TAILHTTP_PACER_RECOVERY_DELAY_NS;
    if (now >= recovery_start) {
        uint64_t rbase = recovery_start - TAILHTTP_PACER_RECOVERY_STEP_NS;
        uint64_t base = g_pacer.last_adjust_ns > rbase ? g_pacer.last_adjust_ns : rbase;
        if (now >= base) {
            uint64_t steps = (now - base) / TAILHTTP_PACER_RECOVERY_STEP_NS;
            if (steps > 0) {
                for (uint64_t i = 0; i < steps; ++i) {
                    cap += cap / 2ULL;
                    if (cap >= TAILHTTP_PACER_MAX_YIELD_CAP_BPS) {
                        atomic_store_explicit(&g_pacer.cap_bps, 0, memory_order_release);
                        g_pacer.next_allowed_ns = 0;
                        pthread_mutex_unlock(&g_pacer.mu);
                        return 0;
                    }
                }
                atomic_store_explicit(&g_pacer.cap_bps, cap, memory_order_release);
                g_pacer.last_adjust_ns = base + steps * TAILHTTP_PACER_RECOVERY_STEP_NS;
            }
        }
    }
    uint64_t slot_ns = ((uint64_t)bytes > (UINT64_MAX / 1000000000ULL))
                           ? TAILHTTP_PACER_MAX_SINGLE_WAIT_NS
                           : (((uint64_t)bytes * 1000000000ULL) / cap);
    uint64_t floor_ns = now > TAILHTTP_PACER_MAX_BURST_NS ? (now - TAILHTTP_PACER_MAX_BURST_NS) : 0;
    uint64_t base_ns = floor_ns > g_pacer.next_allowed_ns ? floor_ns : g_pacer.next_allowed_ns;
    uint64_t next_ns = base_ns + slot_ns;
    g_pacer.next_allowed_ns = next_ns;
    pthread_mutex_unlock(&g_pacer.mu);
    return next_ns > now ? next_ns : 0ULL;
}

void tailhttp_pacer_pace(tailhttp_conn_t *conn, size_t bytes, bool check_rdhup) {
    uint64_t target = pacer_reserve_deadline_ns(bytes);
    if (target == 0) return;
    tailhttp_server_t *srv = conn ? conn->srv : NULL;
    int fd = conn ? conn->fd : -1;
    uint64_t slice_ns = (srv || fd >= 0) ? TAILHTTP_PACER_ABORT_SLICE_NS : TAILHTTP_PACER_MAX_SINGLE_WAIT_NS;
    for (;;) {
        if (srv && !atomic_load_explicit(&srv->running, memory_order_relaxed)) {
            return;
        }
        uint64_t now = pacer_monotonic_ns();
        if (now >= target || atomic_load_explicit(&g_pacer.cap_bps, memory_order_acquire) == 0) {
            return;
        }
        uint64_t rem = target - now;
        uint64_t wait_ns = rem < slice_ns ? rem : slice_ns;
        if (wait_ns < 1000000ULL) {
            return;
        }
        if (fd >= 0) {
            int timeout_ms = (int)(wait_ns / 1000000ULL);
            if (timeout_ms < 1) timeout_ms = 1;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = 0;
#ifdef POLLRDHUP
            if (check_rdhup) pfd.events = POLLRDHUP;
#else
            (void)check_rdhup;
#endif
            pfd.revents = 0;
            int prc = poll(&pfd, 1, timeout_ms);
            if (prc > 0) {
                short disc_mask = POLLHUP | POLLERR | POLLNVAL;
#ifdef POLLRDHUP
                if (check_rdhup) disc_mask |= POLLRDHUP;
#endif
                if (pfd.revents & disc_mask) {
                    return;
                }
            }
        } else {
            struct timespec ts;
            ts.tv_sec = (time_t)(wait_ns / 1000000000ULL);
            ts.tv_nsec = (long)(wait_ns % 1000000000ULL);
            nanosleep(&ts, NULL);
        }
    }
}

static const char *status_text(int status) {
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 412: return "Precondition Failed";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default:  return "OK";
    }
}

static ssize_t send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t left = len;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (left > 0) {
        ssize_t n = send(fd, p, left, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        left -= (size_t)n;
    }
    return (ssize_t)len;
}

static ssize_t recv_more(tailhttp_conn_t *conn, uint8_t *dst, size_t max_len) {
    if (conn->rx_pos < conn->rx_len) {
        size_t avail = conn->rx_len - conn->rx_pos;
        size_t take = avail < max_len ? avail : max_len;
        memcpy(dst, conn->rx_buf + conn->rx_pos, take);
        conn->rx_pos += take;
        return (ssize_t)take;
    }
    for (;;) {
        ssize_t n = recv(conn->fd, dst, max_len, 0);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

typedef enum {
    LINE_OK = 0,
    LINE_EOF = 1,
    LINE_TOO_LONG = 2,
    LINE_INVALID = 3,
} line_status_t;

static line_status_t conn_fill_line(tailhttp_conn_t *conn, char *line, size_t cap) {
    size_t out = 0;
    for (;;) {
        while (conn->rx_pos < conn->rx_len) {
            uint8_t b = conn->rx_buf[conn->rx_pos++];
            if (b == '\0') return LINE_INVALID;
            if (b == '\n') {
                if (out > 0 && line[out - 1] == '\r') out--;
                line[out] = '\0';
                return LINE_OK;
            }
            if (out + 1 >= cap) return LINE_TOO_LONG;
            line[out++] = (char)b;
        }
        conn->rx_pos = 0;
        conn->rx_len = 0;
        ssize_t n = recv(conn->fd, conn->rx_buf, conn->rx_cap, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return LINE_EOF;
        }
        conn->rx_len = (size_t)n;
    }
}

static bool is_tchar(unsigned char c) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        return true;
    }
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
    case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
    default:
        return false;
    }
}

static bool is_bad_ctl(unsigned char c) {
    return (c < 0x20 && c != '\t') || c == 0x7f;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool tailhttp_percent_decode(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) return false;
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0'; ++i) {
        char c = src[i];
        if (c == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_digit(src[i + 1]);
            int lo = hex_digit(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                char decoded = (char)((hi << 4) | lo);
                if (decoded == '\0') return false;
                if (out + 1 >= dst_cap) return false;
                dst[out++] = decoded;
                i += 2;
                continue;
            }
        }
        if (out + 1 >= dst_cap) return false;
        dst[out++] = c;
    }
    dst[out] = '\0';
    return true;
}

const char *tailhttp_header(const tailhttp_req_t *req, const char *name) {
    if (!req || !name) return NULL;
    for (size_t i = 0; i < req->header_count; ++i) {
        if (strcasecmp(req->headers[i].name, name) == 0) {
            return req->headers[i].value;
        }
    }
    return NULL;
}

bool tailhttp_query_param(const tailhttp_req_t *req, const char *key, char *out, size_t out_cap) {
    if (!req || !key || !out || out_cap == 0) return false;
    size_t klen = strlen(key);
    const char *p = req->query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq) {
            size_t nlen = (size_t)(eq - p);
            if (nlen == klen && memcmp(p, key, klen) == 0) {
                size_t vlen = seg_len - nlen - 1;
                char tmp[1024];
                if (vlen >= sizeof(tmp)) return false;
                for (size_t i = 0; i < vlen; ++i) {
                    tmp[i] = (eq[1 + i] == '+') ? ' ' : eq[1 + i];
                }
                tmp[vlen] = '\0';
                return tailhttp_percent_decode(tmp, out, out_cap);
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

bool tailhttp_cookie(const tailhttp_req_t *req, const char *name, char *out, size_t out_cap) {
    const char *hdr = tailhttp_header(req, "Cookie");
    if (!hdr || !name || !out || out_cap == 0) return false;
    size_t nlen = strlen(name);
    const char *p = hdr;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        const char *semi = strchr(p, ';');
        size_t seg_len = semi ? (size_t)(semi - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq) {
            size_t klen = (size_t)(eq - p);
            while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) klen--;
            if (klen == nlen && memcmp(p, name, nlen) == 0) {
                const char *v = eq + 1;
                size_t vlen = seg_len - (size_t)(v - p);
                while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
                if (vlen + 1 > out_cap) return false;
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return true;
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
    return false;
}

bool tailhttp_const_time_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t maxl = la > lb ? la : lb;
    volatile uint8_t diff = (uint8_t)(la ^ lb);
    for (size_t i = 0; i < maxl; ++i) {
        uint8_t ca = i < la ? (uint8_t)a[i] : 0;
        uint8_t cb = i < lb ? (uint8_t)b[i] : 0;
        diff |= (uint8_t)(ca ^ cb);
    }
    return diff == 0 && la > 0;
}

bool tailhttp_origin_matches(const char *origin_hdr, const char *expected_origin) {
    if (!origin_hdr || !origin_hdr[0]) return true;
    if (!expected_origin || !expected_origin[0]) return false;
    return strcasecmp(origin_hdr, expected_origin) == 0;
}

const char *tailhttp_mime_for_path(const char *path) {
    if (!path) return "application/octet-stream";
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (strcasecmp(dot, ".html") == 0 || strcasecmp(dot, ".htm") == 0) return "text/html; charset=utf-8";
    if (strcasecmp(dot, ".js") == 0 || strcasecmp(dot, ".mjs") == 0) return "application/javascript; charset=utf-8";
    if (strcasecmp(dot, ".css") == 0) return "text/css; charset=utf-8";
    if (strcasecmp(dot, ".svg") == 0) return "image/svg+xml";
    if (strcasecmp(dot, ".png") == 0) return "image/png";
    if (strcasecmp(dot, ".ico") == 0) return "image/x-icon";
    if (strcasecmp(dot, ".json") == 0) return "application/json; charset=utf-8";
    if (strcasecmp(dot, ".webmanifest") == 0) return "application/manifest+json; charset=utf-8";
    if (strcasecmp(dot, ".woff2") == 0) return "font/woff2";
    return "application/octet-stream";
}

int tailhttp_stream_body(tailhttp_conn_t *conn, tailhttp_body_chunk_cb cb, void *userdata) {
    if (!conn || !cb) return -1;
    uint8_t buf[65536];

    if (conn->chunked) {
        char line[128];
        for (;;) {
            if (conn_fill_line(conn, line, sizeof(line)) != LINE_OK) return -1;
            char *semi = strchr(line, ';');
            if (semi) *semi = '\0';
            size_t llen = strlen(line);
            while (llen > 0 && (line[llen - 1] == ' ' || line[llen - 1] == '\t')) {
                line[--llen] = '\0';
            }
            if (llen == 0 || !isxdigit((unsigned char)line[0])) return -1;
            errno = 0;
            char *ep = NULL;
            unsigned long long chunk_size = strtoull(line, &ep, 16);
            if (errno == ERANGE || !ep || ep == line || *ep != '\0') return -1;
            if (chunk_size == 0) {
                for (;;) {
                    line_status_t ls = conn_fill_line(conn, line, sizeof(line));
                    if (ls != LINE_OK) return -1;
                    if (line[0] == '\0') return 0;
                }
            }
            unsigned long long rem = chunk_size;
            while (rem > 0) {
                size_t want = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
                ssize_t n = recv_more(conn, buf, want);
                if (n <= 0) return -1;
                if (!cb(buf, (size_t)n, userdata)) return -1;
                rem -= (unsigned long long)n;
            }
            if (conn_fill_line(conn, line, sizeof(line)) != LINE_OK || line[0] != '\0') return -1;
        }
    }

    if (conn->content_length <= 0) {
        return 0;
    }

    int64_t rem = conn->content_length;
    while (rem > 0) {
        size_t want = (uint64_t)rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
        ssize_t n = recv_more(conn, buf, want);
        if (n <= 0) return -1;
        if (!cb(buf, (size_t)n, userdata)) return -1;
        rem -= (int64_t)n;
    }
    return 0;
}

int tailhttp_send_bytes(tailhttp_conn_t *conn, int status, const char *content_type,
                       const void *data, size_t len, const char *extra_headers) {
    if (!conn) return -1;
    conn->response_sent = true;
    char hdr[4096];
    int n = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n"
        "%s"
        "\r\n",
        status, status_text(status),
        content_type ? content_type : "application/octet-stream",
        len,
        extra_headers ? extra_headers : "");
    if (n <= 0 || (size_t)n >= sizeof(hdr)) return -1;
    if (send_all(conn->fd, hdr, (size_t)n) < 0) return -1;
    if (data && len > 0) {
        if (send_all(conn->fd, data, len) < 0) return -1;
    }
    return 0;
}

int tailhttp_send_json(tailhttp_conn_t *conn, int status, const char *json, size_t len,
                      const char *extra_headers) {
    char combined[2048];
    snprintf(combined, sizeof(combined),
             "Cache-Control: no-store\r\n%s",
             extra_headers ? extra_headers : "");
    return tailhttp_send_bytes(conn, status, "application/json; charset=utf-8",
                              json ? json : "{}", json ? len : 2, combined);
}

int tailhttp_send_error(tailhttp_conn_t *conn, int status, const char *message,
                       const char *code, bool auth_required) {
    tr_jb_t jb;
    tr_jb_init(&jb, 192);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "error", message ? message : "Error");
    if (code && code[0]) tr_jb_kv_str(&jb, "code", code);
    if (auth_required) tr_jb_kv_bool(&jb, "authRequired", true);
    tr_jb_obj_end(&jb);
    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    int rc = tailhttp_send_json(conn, status, json ? json : "{\"error\":\"Error\"}",
                               json ? len : 17, NULL);
    free(json);
    return rc;
}

int tailhttp_send_file(tailhttp_conn_t *conn, const char *filepath, const char *content_type,
                      const char *extra_headers) {
    if (!conn || !filepath) return -1;
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }

    conn->response_sent = true;
    char hdr[4096];
    int n = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %llu\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n"
        "%s"
        "\r\n",
        content_type ? content_type : "application/octet-stream",
        (unsigned long long)st.st_size,
        extra_headers ? extra_headers : "");
    if (n <= 0 || (size_t)n >= sizeof(hdr) || send_all(conn->fd, hdr, (size_t)n) < 0) {
        close(fd);
        return -1;
    }

    bool pace_transfer = (st.st_size >= (256 * 1024));
    uint8_t buf[65536];
    for (;;) {
        if (conn->srv && !atomic_load_explicit(&conn->srv->running, memory_order_relaxed)) {
            close(fd);
            return -1;
        }
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        if (pace_transfer) {
            tailhttp_pacer_pace(conn, (size_t)r, false);
            if (conn->srv && !atomic_load_explicit(&conn->srv->running, memory_order_relaxed)) {
                close(fd);
                return -1;
            }
        }
        if (send_all(conn->fd, buf, (size_t)r) < 0) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

int tailhttp_serve_static(tailhttp_conn_t *conn, const char *web_dir, const char *req_path) {
    if (!conn || !web_dir || !req_path) return -1;
    if (strstr(req_path, "..") != NULL || strchr(req_path, '\\') != NULL) {
        return tailhttp_send_error(conn, 403, "Forbidden", NULL, false);
    }
    const char *rel = req_path;
    while (*rel == '/') rel++;
    if (*rel == '\0') rel = "index.html";

    char root_real[PATH_MAX];
    if (!realpath(web_dir, root_real)) {
        return tailhttp_send_error(conn, 404, "Not found", NULL, false);
    }
    char full[PATH_MAX];
    int n = snprintf(full, sizeof(full), "%s/%s", root_real, rel);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        return tailhttp_send_error(conn, 404, "Not found", NULL, false);
    }
    char resolved[PATH_MAX];
    if (!realpath(full, resolved)) {
        return tailhttp_send_error(conn, 404, "Not found", NULL, false);
    }
    size_t root_len = strlen(root_real);
    if (strncmp(resolved, root_real, root_len) != 0 ||
        (resolved[root_len] != '/' && resolved[root_len] != '\0')) {
        return tailhttp_send_error(conn, 403, "Forbidden", NULL, false);
    }

    const char *mime = tailhttp_mime_for_path(resolved);
    const char *extra = "Cache-Control: no-cache\r\n";
    if (tailhttp_send_file(conn, resolved, mime, extra) != 0) {
        return tailhttp_send_error(conn, 404, "Not found", NULL, false);
    }
    return 0;
}

static void free_req(tailhttp_req_t *req) {
    for (size_t i = 0; i < req->header_count; ++i) {
        free(req->headers[i].name);
        free(req->headers[i].value);
    }
    free(req->body);
    memset(req, 0, sizeof(*req));
}

typedef enum {
    PARSE_OK = 0,
    PARSE_EOF = 1,
    PARSE_BAD_REQUEST = 2,
    PARSE_HEADER_TOO_LARGE = 3,
} parse_status_t;

static parse_status_t parse_request_head(tailhttp_conn_t *conn, tailhttp_req_t *req) {
    memset(req, 0, sizeof(*req));
    req->content_length = -1;
    snprintf(req->peer_ip, sizeof(req->peer_ip), "%s", conn->peer_ip);

    char line[4096];
    line_status_t rls = conn_fill_line(conn, line, sizeof(line));
    if (rls == LINE_EOF) return PARSE_EOF;
    if (rls == LINE_TOO_LONG) return PARSE_HEADER_TOO_LARGE;
    if (rls == LINE_INVALID) return PARSE_BAD_REQUEST;

    char *sp1 = strchr(line, ' ');
    if (!sp1 || sp1 == line) return PARSE_BAD_REQUEST;
    *sp1++ = '\0';
    char *sp2 = strchr(sp1, ' ');
    if (!sp2 || sp2 == sp1) return PARSE_BAD_REQUEST;
    *sp2++ = '\0';

    if (strcmp(sp2, "HTTP/1.1") != 0 && strcmp(sp2, "HTTP/1.0") != 0) {
        return PARSE_BAD_REQUEST;
    }

    size_t mlen = strlen(line);
    if (mlen == 0 || mlen >= sizeof(req->method)) return PARSE_BAD_REQUEST;
    for (size_t i = 0; i < mlen; ++i) {
        if (line[i] < 'A' || line[i] > 'Z') return PARSE_BAD_REQUEST;
    }
    if (sp1[0] != '/' || strlen(sp1) >= sizeof(req->raw_target)) return PARSE_BAD_REQUEST;
    for (const char *p = sp1; *p; ++p) {
        unsigned char uc = (unsigned char)*p;
        if (uc < 0x20 || uc == 0x7f) return PARSE_BAD_REQUEST;
    }

    snprintf(req->method, sizeof(req->method), "%s", line);
    snprintf(req->raw_target, sizeof(req->raw_target), "%s", sp1);

    char *q = strchr(sp1, '?');
    if (q) {
        *q++ = '\0';
        if (strlen(q) >= sizeof(req->query)) return PARSE_BAD_REQUEST;
        snprintf(req->query, sizeof(req->query), "%s", q);
    }
    if (!tailhttp_percent_decode(sp1, req->path, sizeof(req->path))) {
        return PARSE_BAD_REQUEST;
    }

    size_t total_hdr = 0;
    for (;;) {
        line_status_t ls = conn_fill_line(conn, line, sizeof(line));
        if (ls == LINE_EOF) {
            free_req(req);
            return PARSE_EOF;
        }
        if (ls == LINE_TOO_LONG) {
            free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        if (ls == LINE_INVALID) {
            free_req(req);
            return PARSE_BAD_REQUEST;
        }
        if (line[0] == '\0') break;
        total_hdr += strlen(line) + 2;
        if (total_hdr > TAILHTTP_MAX_HEADER_BYTES) {
            free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        char *colon = strchr(line, ':');
        if (!colon || colon == line) {
            free_req(req);
            return PARSE_BAD_REQUEST;
        }
        *colon++ = '\0';
        for (const char *p = line; *p; ++p) {
            if (!is_tchar((unsigned char)*p)) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
        }
        while (*colon == ' ' || *colon == '\t') colon++;
        size_t vlen = strlen(colon);
        while (vlen > 0 && (colon[vlen - 1] == ' ' || colon[vlen - 1] == '\t')) {
            colon[--vlen] = '\0';
        }
        for (size_t i = 0; i < vlen; ++i) {
            if (is_bad_ctl((unsigned char)colon[i])) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
        }
        if (req->header_count >= TAILHTTP_MAX_HEADERS) {
            free_req(req);
            return PARSE_HEADER_TOO_LARGE;
        }
        char *hname = strdup(line);
        char *hval = strdup(colon);
        if (!hname || !hval) {
            free(hname);
            free(hval);
            free_req(req);
            return PARSE_BAD_REQUEST;
        }
        req->headers[req->header_count].name = hname;
        req->headers[req->header_count].value = hval;
        req->header_count++;
    }

    bool seen_cl = false;
    bool seen_te = false;
    for (size_t i = 0; i < req->header_count; ++i) {
        if (strcasecmp(req->headers[i].name, "Content-Length") == 0) {
            const char *cl = req->headers[i].value;
            if (!cl[0]) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
            for (const char *p = cl; *p; ++p) {
                if (*p < '0' || *p > '9') {
                    free_req(req);
                    return PARSE_BAD_REQUEST;
                }
            }
            errno = 0;
            char *ep = NULL;
            long long v = strtoll(cl, &ep, 10);
            if (errno == ERANGE || !ep || ep == cl || *ep != '\0' || v < 0) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
            if (seen_cl && req->content_length != (int64_t)v) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
            req->content_length = (int64_t)v;
            seen_cl = true;
        } else if (strcasecmp(req->headers[i].name, "Transfer-Encoding") == 0) {
            const char *te = req->headers[i].value;
            if (seen_te || strcasecmp(te, "chunked") != 0) {
                free_req(req);
                return PARSE_BAD_REQUEST;
            }
            req->chunked = true;
            seen_te = true;
        }
    }
    if (req->chunked && seen_cl) {
        free_req(req);
        return PARSE_BAD_REQUEST;
    }

    conn->content_length = req->content_length;
    conn->chunked = req->chunked;
    return PARSE_OK;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool overflow;
} body_accum_t;

static bool accum_chunk(const uint8_t *data, size_t len, void *userdata) {
    body_accum_t *a = (body_accum_t *)userdata;
    if (a->len + len > TAILHTTP_MAX_BODY_BYTES) {
        a->overflow = true;
        return false;
    }
    if (a->len + len + 1 > a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 4096;
        while (ncap < a->len + len + 1) ncap *= 2;
        if (ncap > TAILHTTP_MAX_BODY_BYTES + 1) ncap = TAILHTTP_MAX_BODY_BYTES + 1;
        char *nb = (char *)realloc(a->buf, ncap);
        if (!nb) {
            a->overflow = true;
            return false;
        }
        a->buf = nb;
        a->cap = ncap;
    }
    memcpy(a->buf + a->len, data, len);
    a->len += len;
    a->buf[a->len] = '\0';
    return true;
}

static void *conn_worker(void *arg) {
    tailhttp_conn_t *conn = (tailhttp_conn_t *)arg;
    tailhttp_server_t *srv = conn->srv;

    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(conn->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(conn->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(conn->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int nodelay = 1;
    setsockopt(conn->fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    tailhttp_req_t req;
    parse_status_t ps = parse_request_head(conn, &req);
    if (ps == PARSE_BAD_REQUEST) {
        tailhttp_send_error(conn, 400, "Bad request", NULL, false);
    } else if (ps == PARSE_HEADER_TOO_LARGE) {
        tailhttp_send_error(conn, 431, "Request header fields too large", NULL, false);
    } else if (ps == PARSE_OK) {
        bool streaming = srv->is_streaming && srv->is_streaming(&req, srv->userdata);
        bool body_ok = true;
        if (!streaming && (req.chunked || req.content_length > 0)) {
            if (!req.chunked && req.content_length > TAILHTTP_MAX_BODY_BYTES) {
                tailhttp_send_error(conn, 413, "Payload too large", NULL, false);
                body_ok = false;
            } else {
                body_accum_t acc = {0};
                if (tailhttp_stream_body(conn, accum_chunk, &acc) != 0) {
                    free(acc.buf);
                    tailhttp_send_error(conn, acc.overflow ? 413 : 400,
                                        acc.overflow ? "Payload too large" : "Invalid request body",
                                        NULL, false);
                    body_ok = false;
                } else {
                    req.body = acc.buf;
                    req.body_len = acc.len;
                }
            }
        }
        if (body_ok && srv->on_request) {
            srv->on_request(conn, &req, srv->userdata);
            if (!conn->response_sent) {
                tailhttp_send_error(conn, 404, "Not found", NULL, false);
            }
        }
        free_req(&req);
    }

    close(conn->fd);
    free(conn->rx_buf);
    free(conn);
    atomic_fetch_sub(&srv->active_conns, 1);
    return NULL;
}

static void *accept_loop(void *arg) {
    tailhttp_server_t *srv = (tailhttp_server_t *)arg;
    struct pollfd pfds[2];
    pfds[0].fd = srv->listen_fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = srv->wake_pipe[0];
    pfds[1].events = POLLIN;

    while (atomic_load(&srv->running)) {
        int rc = poll(pfds, 2, 500);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        if (pfds[1].revents & POLLIN) {
            char drain[16];
            ssize_t ign = read(srv->wake_pipe[0], drain, sizeof(drain));
            (void)ign;
            if (!atomic_load(&srv->running)) break;
        }
        if (pfds[0].revents & POLLIN) {
            struct sockaddr_storage ss;
            socklen_t slen = sizeof(ss);
            int cfd = accept(srv->listen_fd, (struct sockaddr *)&ss, &slen);
            if (cfd < 0) continue;

            if (atomic_load(&srv->active_conns) >= TAILHTTP_MAX_CONNS) {
                close(cfd);
                continue;
            }

            tailhttp_conn_t *conn = (tailhttp_conn_t *)calloc(1, sizeof(*conn));
            if (!conn) {
                close(cfd);
                continue;
            }
            conn->fd = cfd;
            conn->srv = srv;
            conn->rx_cap = 16384;
            conn->rx_buf = (uint8_t *)malloc(conn->rx_cap);
            if (!conn->rx_buf) {
                close(cfd);
                free(conn);
                continue;
            }
            if (ss.ss_family == AF_INET) {
                struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
                inet_ntop(AF_INET, &s4->sin_addr, conn->peer_ip, sizeof(conn->peer_ip));
            } else if (ss.ss_family == AF_INET6) {
                struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
                inet_ntop(AF_INET6, &s6->sin6_addr, conn->peer_ip, sizeof(conn->peer_ip));
            }

            atomic_fetch_add(&srv->active_conns, 1);
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &attr, conn_worker, conn) != 0) {
                atomic_fetch_sub(&srv->active_conns, 1);
                close(cfd);
                free(conn->rx_buf);
                free(conn);
            }
            pthread_attr_destroy(&attr);
        }
    }
    return NULL;
}

tailhttp_server_t *tailhttp_create(const tailhttp_config_t *cfg) {
    if (!cfg || !cfg->on_request) return NULL;
    tailhttp_server_t *srv = (tailhttp_server_t *)calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    snprintf(srv->bind_addr, sizeof(srv->bind_addr), "%s",
             (cfg->bind_addr && cfg->bind_addr[0]) ? cfg->bind_addr : "127.0.0.1");
    srv->port = cfg->port;
    srv->listen_fd = -1;
    srv->wake_pipe[0] = -1;
    srv->wake_pipe[1] = -1;
    srv->on_request = cfg->on_request;
    srv->is_streaming = cfg->is_streaming;
    srv->userdata = cfg->userdata;
    atomic_init(&srv->running, false);
    atomic_init(&srv->active_conns, 0);
    return srv;
}

int tailhttp_start(tailhttp_server_t *srv) {
    if (!srv || srv->started) return -1;
    if (pipe(srv->wake_pipe) != 0) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(srv->port);
    if (inet_pton(AF_INET, srv->bind_addr, &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        close(fd);
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
        srv->port = ntohs(addr.sin_port);
    }

    srv->listen_fd = fd;
    atomic_store(&srv->running, true);
    if (pthread_create(&srv->accept_thread, NULL, accept_loop, srv) != 0) {
        atomic_store(&srv->running, false);
        close(fd);
        srv->listen_fd = -1;
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return -1;
    }
    srv->started = true;
    return 0;
}

void tailhttp_stop(tailhttp_server_t *srv) {
    if (!srv || !srv->started) return;
    atomic_store(&srv->running, false);
    if (srv->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t ign = write(srv->wake_pipe[1], &b, 1);
        (void)ign;
    }
    pthread_join(srv->accept_thread, NULL);
    while (atomic_load(&srv->active_conns) > 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000L };
        nanosleep(&ts, NULL);
    }
    srv->started = false;
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->wake_pipe[0] >= 0) {
        close(srv->wake_pipe[0]);
        srv->wake_pipe[0] = -1;
    }
    if (srv->wake_pipe[1] >= 0) {
        close(srv->wake_pipe[1]);
        srv->wake_pipe[1] = -1;
    }
}

void tailhttp_destroy(tailhttp_server_t *srv) {
    if (!srv) return;
    tailhttp_stop(srv);
    free(srv);
}

uint16_t tailhttp_port(const tailhttp_server_t *srv) {
    return srv ? srv->port : 0;
}
