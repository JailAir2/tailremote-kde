#include "tr_tailscale.h"
#include "tr_json.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    TR_TS_CMD_TIMEOUT_MS = 5000,
};

static int64_t ts_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void ts_close_fds_from(int min_fd) {
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned int)min_fd, ~0U, 0U) == 0) return;
#endif
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int dfd = dirfd(dir);
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            char *end = NULL;
            long fd = strtol(de->d_name, &end, 10);
            if (end && *end == '\0' && fd >= min_fd && fd != dfd) {
                close((int)fd);
            }
        }
        closedir(dir);
        return;
    }
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0) max_fd = 1024;
    for (int fd = min_fd; fd < (int)max_fd; ++fd) {
        close(fd);
    }
}

static int ts_reap_child_until(pid_t pid, int64_t deadline_ms, bool force_kill) {
    int status = 0;
    if (force_kill) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (ts_monotonic_ms() >= deadline_ms) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
}

/* Locate the tailscale CLI. deck-tailscale installs it in /opt/tailscale, which
 * is often not on PATH (systemd user units, desktop launchers). */
static const char *ts_cli_path(void) {
    static char resolved[PATH_MAX];
    static bool done = false;
    if (done) return resolved;
    done = true;

    const char *env = getenv("TAILREMOTE_TAILSCALE");
    if (env && env[0] && access(env, X_OK) == 0) {
        snprintf(resolved, sizeof(resolved), "%s", env);
        return resolved;
    }

    const char *fixed[] = {
        "/opt/tailscale/tailscale",
        "/opt/tailscale/bin/tailscale",
        "/usr/bin/tailscale",
        "/usr/local/bin/tailscale",
        "/usr/sbin/tailscale",
    };
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
        if (access(fixed[i], X_OK) == 0) {
            snprintf(resolved, sizeof(resolved), "%s", fixed[i]);
            return resolved;
        }
    }

    const char *path = getenv("PATH");
    while (path && *path) {
        const char *colon = strchr(path, ':');
        size_t dir_len = colon ? (size_t)(colon - path) : strlen(path);
        if (dir_len > 0 && dir_len + 12 < sizeof(resolved)) {
            snprintf(resolved, sizeof(resolved), "%.*s/tailscale", (int)dir_len, path);
            if (access(resolved, X_OK) == 0) return resolved;
        }
        if (!colon) break;
        path = colon + 1;
    }

    snprintf(resolved, sizeof(resolved), "tailscale");
    return resolved;
}

static bool parse_digits(const char *s, size_t n, int *out) {
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

int64_t tr_parse_rfc3339_utc(const char *s) {
    if (!s || !s[0]) return 0;
    size_t len = strlen(s);
    if (len < 20 || s[4] != '-' || s[7] != '-' ||
        (s[10] != 'T' && s[10] != 't' && s[10] != ' ') ||
        s[13] != ':' || s[16] != ':') {
        return 0;
    }
    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    if (!parse_digits(s + 0, 4, &year) || year < 2000 ||
        !parse_digits(s + 5, 2, &mon) || mon < 1 || mon > 12 ||
        !parse_digits(s + 8, 2, &day) || day < 1 || day > 31 ||
        !parse_digits(s + 11, 2, &hour) || hour < 0 || hour > 23 ||
        !parse_digits(s + 14, 2, &min) || min < 0 || min > 59 ||
        !parse_digits(s + 17, 2, &sec) || sec < 0 || sec > 60) {
        return 0;
    }
    size_t idx = 19;
    if (idx < len && s[idx] == '.') {
        ++idx;
        while (idx < len && s[idx] >= '0' && s[idx] <= '9') ++idx;
    }
    int64_t tz_offset = 0;
    if (idx >= len) return 0;
    if (s[idx] == 'Z' || s[idx] == 'z') {
        ++idx;
    } else if (s[idx] == '+' || s[idx] == '-') {
        int sign = (s[idx] == '+') ? 1 : -1;
        int tzh = 0, tzm = 0;
        if (idx + 6 > len || s[idx + 3] != ':' ||
            !parse_digits(s + idx + 1, 2, &tzh) ||
            !parse_digits(s + idx + 4, 2, &tzm)) {
            return 0;
        }
        tz_offset = (int64_t)sign * ((int64_t)tzh * 3600 + (int64_t)tzm * 60);
        idx += 6;
    } else {
        return 0;
    }
    if (idx != len) return 0;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = mon - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = min;
    t.tm_sec = sec > 59 ? 59 : sec;
    time_t epoch = timegm(&t);
    if (epoch <= 0) return 0;
    return (int64_t)epoch - tz_offset;
}

static void strip_trailing_dot(char *s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == '.') {
        s[--len] = '\0';
    }
}

/* Run argv[] without a shell and capture stdout (up to max_bytes) with a bounded timeout.
 * Returns exit code or -1 on error/timeout. */
static int run_cmd_capture(char *const argv[], char **out_buf, size_t *out_len, size_t max_bytes) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) {
            (void)dup2(dn, STDIN_FILENO);
            if (dn > 2) close(dn);
        }
        close(pipefd[0]);
        (void)dup2(pipefd[1], STDOUT_FILENO);
        (void)dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        ts_close_fds_from(3);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pipefd[1]);
    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        (void)ts_reap_child_until(pid, 0, true);
        return -1;
    }

    const int64_t deadline = ts_monotonic_ms() + TR_TS_CMD_TIMEOUT_MS;
    bool timed_out = false;
    bool io_err = false;

    for (;;) {
        int64_t rem = deadline - ts_monotonic_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            io_err = true;
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            if (len + 1024 >= cap && cap < max_bytes) {
                size_t ncap = cap * 2;
                if (ncap > max_bytes) ncap = max_bytes;
                char *nb = (char *)realloc(buf, ncap);
                if (nb) {
                    buf = nb;
                    cap = ncap;
                }
            }
            if (len + 1 >= cap) {
                char discard[1024];
                ssize_t r = read(pipefd[0], discard, sizeof(discard));
                if (r == 0) break;
                if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    io_err = true;
                    break;
                }
                continue;
            }
            ssize_t r = read(pipefd[0], buf + len, cap - len - 1);
            if (r > 0) {
                len += (size_t)r;
            } else if (r == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                io_err = true;
                break;
            }
        } else if (pfd.revents & (POLLERR | POLLNVAL)) {
            io_err = true;
            break;
        }
    }

    buf[len] = '\0';
    close(pipefd[0]);

    if (timed_out || io_err) {
        (void)ts_reap_child_until(pid, 0, true);
        free(buf);
        return -1;
    }

    int exit_code = ts_reap_child_until(pid, deadline, false);
    if (exit_code < 0) {
        free(buf);
        return -1;
    }

    if (out_buf) {
        *out_buf = buf;
    } else {
        free(buf);
    }
    if (out_len) *out_len = len;
    return exit_code;
}

static void extract_ips(const tr_jv_t *ips_arr, char *ipv4, size_t v4_cap, char *ipv6, size_t v6_cap) {
    if (!tr_jv_is_arr(ips_arr)) return;
    size_t n = tr_jv_len(ips_arr);
    for (size_t i = 0; i < n; ++i) {
        const char *ip = tr_jv_str(tr_jv_at(ips_arr, i), NULL);
        if (!ip) continue;
        if (strchr(ip, ':') == NULL) {
            if (ipv4 && !ipv4[0]) snprintf(ipv4, v4_cap, "%s", ip);
        } else {
            if (ipv6 && !ipv6[0]) snprintf(ipv6, v6_cap, "%s", ip);
        }
    }
}

int tr_tailscale_query(tr_ts_status_t *out, uint16_t https_port) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;

    char *argv[] = { (char *)ts_cli_path(), "status", "--json", NULL };
    char *raw = NULL;
    size_t raw_len = 0;
    int rc = run_cmd_capture(argv, &raw, &raw_len, 2 * 1024 * 1024);
    if (rc != 0 || !raw || raw_len == 0) {
        snprintf(out->error, sizeof(out->error),
                 rc == 127 ? "tailscale CLI not found" : "tailscale is not running");
        free(raw);
        return -1;
    }

    out->available = true;
    tr_jv_t *root = tr_json_parse(raw, raw_len);
    free(raw);
    if (!tr_jv_is_obj(root)) {
        snprintf(out->error, sizeof(out->error), "Invalid tailscale status JSON");
        tr_json_free(root);
        return -1;
    }

    const char *state = tr_jv_str(tr_jv_get(root, "BackendState"), "");
    snprintf(out->backend_state, sizeof(out->backend_state), "%s", state);
    out->running = (strcmp(state, "Running") == 0);

    const tr_jv_t *self = tr_jv_get(root, "Self");
    if (tr_jv_is_obj(self)) {
        snprintf(out->hostname, sizeof(out->hostname), "%s",
                 tr_jv_str(tr_jv_get(self, "HostName"), ""));
        snprintf(out->dns, sizeof(out->dns), "%s",
                 tr_jv_str(tr_jv_get(self, "DNSName"), ""));
        strip_trailing_dot(out->dns);
        extract_ips(tr_jv_get(self, "TailscaleIPs"),
                    out->ipv4, sizeof(out->ipv4),
                    out->ipv6, sizeof(out->ipv6));
        if (out->dns[0]) {
            if (https_port == 443) {
                snprintf(out->authority, sizeof(out->authority), "%s", out->dns);
            } else {
                snprintf(out->authority, sizeof(out->authority), "%s:%u", out->dns, (unsigned)https_port);
            }
            snprintf(out->url, sizeof(out->url), "https://%s", out->authority);
        }
    }

    const tr_jv_t *peers = tr_jv_get(root, "Peer");
    if (tr_jv_is_obj(peers)) {
        for (size_t i = 0; i < peers->u.obj.count && out->peer_count < TR_TS_MAX_PEERS; ++i) {
            const tr_jv_t *p = peers->u.obj.pairs[i].val;
            if (!tr_jv_is_obj(p)) continue;
            tr_ts_peer_t *dst = &out->peers[out->peer_count];
            memset(dst, 0, sizeof(*dst));
            snprintf(dst->id, sizeof(dst->id), "%s",
                     tr_jv_str(tr_jv_get(p, "ID"), peers->u.obj.pairs[i].key));
            snprintf(dst->hostname, sizeof(dst->hostname), "%s",
                     tr_jv_str(tr_jv_get(p, "HostName"), ""));
            snprintf(dst->dns, sizeof(dst->dns), "%s",
                     tr_jv_str(tr_jv_get(p, "DNSName"), ""));
            strip_trailing_dot(dst->dns);
            snprintf(dst->os, sizeof(dst->os), "%s",
                     tr_jv_str(tr_jv_get(p, "OS"), ""));
            extract_ips(tr_jv_get(p, "TailscaleIPs"),
                        dst->ipv4, sizeof(dst->ipv4),
                        dst->ipv6, sizeof(dst->ipv6));
            snprintf(dst->cur_addr, sizeof(dst->cur_addr), "%s",
                     tr_jv_str(tr_jv_get(p, "CurAddr"), ""));
            snprintf(dst->relay, sizeof(dst->relay), "%s",
                     tr_jv_str(tr_jv_get(p, "Relay"), ""));
            snprintf(dst->last_seen, sizeof(dst->last_seen), "%s",
                     tr_jv_str(tr_jv_get(p, "LastSeen"), ""));
            dst->last_seen_epoch = tr_parse_rfc3339_utc(dst->last_seen);
            dst->online = tr_jv_bool(tr_jv_get(p, "Online"), false);
            out->peer_count++;
        }
    }

    tr_json_free(root);
    if (!out->running) {
        snprintf(out->error, sizeof(out->error), "Tailscale state: %s",
                 out->backend_state[0] ? out->backend_state : "stopped");
        return -1;
    }
    return 0;
}

int tr_tailscale_serve_start(uint16_t local_port, uint16_t https_port, char *err_out, size_t err_cap) {
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;
    char https_arg[32];
    char target_arg[64];
    snprintf(https_arg, sizeof(https_arg), "--https=%u", (unsigned)https_port);
    snprintf(target_arg, sizeof(target_arg), "http://127.0.0.1:%u", (unsigned)local_port);

    char *argv[] = { (char *)ts_cli_path(), "serve", "--bg", https_arg, target_arg, NULL };
    char *out = NULL;
    size_t out_len = 0;
    int rc = run_cmd_capture(argv, &out, &out_len, 8192);
    if (rc != 0) {
        if (err_out && err_cap > 0) {
            if (out && out_len > 0) {
                while (out_len > 0 && (out[out_len - 1] == '\n' || out[out_len - 1] == '\r')) {
                    out[--out_len] = '\0';
                }
                snprintf(err_out, err_cap, "%s", out);
            } else {
                snprintf(err_out, err_cap, "tailscale serve failed (exit %d)", rc);
            }
        }
        free(out);
        return -1;
    }
    free(out);
    return 0;
}

int tr_tailscale_serve_stop(uint16_t https_port) {
    if (https_port == 0) https_port = TR_TS_DEFAULT_HTTPS_PORT;
    char https_arg[32];
    snprintf(https_arg, sizeof(https_arg), "--https=%u", (unsigned)https_port);
    char *argv[] = { (char *)ts_cli_path(), "serve", https_arg, "off", NULL };
    int rc = run_cmd_capture(argv, NULL, NULL, 4096);
    return rc == 0 ? 0 : -1;
}

bool tr_tailscale_peer_network_path(const tr_ts_status_t *st, const char *peer_ip,
                                    char *out, size_t out_cap) {
    if (!st || !peer_ip || !peer_ip[0] || !out || out_cap == 0) return false;
    for (size_t i = 0; i < st->peer_count; ++i) {
        const tr_ts_peer_t *p = &st->peers[i];
        if ((p->ipv4[0] && strcmp(p->ipv4, peer_ip) == 0) ||
            (p->ipv6[0] && strcmp(p->ipv6, peer_ip) == 0)) {
            if (p->cur_addr[0]) {
                snprintf(out, out_cap, "direct");
                return true;
            }
            if (p->relay[0]) {
                snprintf(out, out_cap, "relay:%s", p->relay);
                return true;
            }
            return false;
        }
    }
    return false;
}

size_t tr_tailscale_local_ipv4s(char out[][64], size_t max_out) {
    if (!out || max_out == 0) return 0;
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return 0;

    size_t count = 0;
    for (struct ifaddrs *ifa = ifaddr; ifa && count < max_out; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[64];
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
        bool dup = false;
        for (size_t j = 0; j < count; ++j) {
            if (strcmp(out[j], ip) == 0) { dup = true; break; }
        }
        if (!dup) {
            snprintf(out[count++], 64, "%s", ip);
        }
    }
    freeifaddrs(ifaddr);
    return count;
}
