#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* KDE screen-cast through the desktop portal.
 *
 * Uses org.freedesktop.portal.ScreenCast over sd-bus. The user sees one KDE
 * permission dialog; the returned restore token lets later sessions start
 * without a dialog.
 */

#include "tr_portal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define TR_PORTAL_DEST        "org.freedesktop.portal.Desktop"
#define TR_PORTAL_PATH        "/org/freedesktop/portal/desktop"
#define TR_PORTAL_IFACE       "org.freedesktop.portal.ScreenCast"
#define TR_PORTAL_REQUEST     "org.freedesktop.portal.Request"
#define TR_PORTAL_TOKEN_FILE  "tailremote/portal-token"
#define TR_PORTAL_MAX_STREAMS 4
#define TR_PORTAL_TIMEOUT_US  (180 * 1000 * 1000ULL)

typedef struct {
    uint32_t id;
    int32_t  x;
    int32_t  y;
    int32_t  width;
    int32_t  height;
} portal_stream_desc_t;

typedef struct {
    char        want_path[256];
    bool        received;
    uint32_t    response;
    char        session_handle[256];
    char        restore_token[512];
    portal_stream_desc_t streams[TR_PORTAL_MAX_STREAMS];
    int         stream_count;
} response_ctx_t;

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static void random_token(char *out, size_t cap) {
    unsigned char buf[8] = {0};
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    bool ok = false;
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof(buf));
        ok = (n == (ssize_t)sizeof(buf));
        close(fd);
    }
    if (!ok) {
        uint64_t v = (uint64_t)mono_us() ^ ((uint64_t)getpid() << 32);
        memcpy(buf, &v, sizeof(buf));
    }
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(buf) && pos + 3 < cap; ++i) {
        pos += (size_t)snprintf(out + pos, cap - pos, "%02x", buf[i]);
    }
    if (cap > 0) {
        out[pos < cap ? pos : cap - 1] = '\0';
    }
}

static void token_path(char *out, size_t cap) {
    const char *cfg = getenv("XDG_CONFIG_HOME");
    if (cfg && cfg[0]) {
        snprintf(out, cap, "%s/%s", cfg, TR_PORTAL_TOKEN_FILE);
    } else {
        const char *home = getenv("HOME");
        snprintf(out, cap, "%s/.config/%s", home && home[0] ? home : ".", TR_PORTAL_TOKEN_FILE);
    }
}

int tr_portal_token_save(const char *token) {
    if (!token || !token[0]) {
        return -1;
    }
    char path[512];
    token_path(path, sizeof(path));

    char dir[512];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) {
        return -1;
    }
    *slash = '\0';
    (void)mkdir(dir, 0700);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(token);
    ssize_t w = write(fd, token, len);
    close(fd);
    if (w != (ssize_t)len) {
        return -1;
    }
    return 0;
}

void tr_portal_token_load(char *out, size_t cap) {
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    char path[512];
    token_path(path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }
    out[n] = '\0';
    char *nl = strchr(out, '\n');
    if (nl) {
        *nl = '\0';
    }
}

void tr_desktop_wake_display(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0) {
        return;
    }
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.freedesktop.ScreenSaver",
                               "/org/freedesktop/ScreenSaver",
                               "org.freedesktop.ScreenSaver",
                               "SimulateUserActivity", &error, &reply, "");
    if (r < 0) {
        sd_bus_error_free(&error);
        /* KDE also exposes the same method on this name when the screen saver
         * service is started on demand. One failed call is not fatal. */
        error = SD_BUS_ERROR_NULL;
        (void)sd_bus_call_method(bus, "org.kde.screensaver",
                                 "/ScreenSaver",
                                 "org.freedesktop.ScreenSaver",
                                 "SimulateUserActivity", &error, &reply, "");
    }
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&error);
    sd_bus_flush_close_unref(bus);
}

/* ---------- response parsing ---------- */

static int parse_streams(sd_bus_message *m, response_ctx_t *ctx) {
    int r = sd_bus_message_enter_container(m, 'a', "(ua{sv})");
    if (r < 0) {
        return r;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', NULL)) > 0) {
        uint32_t id = 0;
        if ((r = sd_bus_message_read(m, "u", &id)) < 0) {
            return r;
        }
        portal_stream_desc_t desc;
        memset(&desc, 0, sizeof(desc));
        desc.id = id;

        r = sd_bus_message_enter_container(m, 'a', "{sv}");
        if (r < 0) {
            return r;
        }
        while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
            const char *key = NULL;
            if ((r = sd_bus_message_read(m, "s", &key)) < 0) {
                return r;
            }
            if ((r = sd_bus_message_enter_container(m, 'v', NULL)) < 0) {
                return r;
            }
            const char *sig = sd_bus_message_get_signature(m, 1);
            if (key && strcmp(key, "size") == 0 && sig && strcmp(sig, "(ii)") == 0) {
                int32_t w = 0, h = 0;
                if ((r = sd_bus_message_read(m, "(ii)", &w, &h)) < 0) {
                    return r;
                }
                desc.width = w;
                desc.height = h;
            } else if (key && strcmp(key, "position") == 0 && sig && strcmp(sig, "(ii)") == 0) {
                int32_t x = 0, y = 0;
                if ((r = sd_bus_message_read(m, "(ii)", &x, &y)) < 0) {
                    return r;
                }
                desc.x = x;
                desc.y = y;
            } else if ((r = sd_bus_message_skip(m, NULL)) < 0) {
                return r;
            }
            if ((r = sd_bus_message_exit_container(m)) < 0) {
                return r;
            }
            if ((r = sd_bus_message_exit_container(m)) < 0) {
                return r;
            }
        }
        if (r < 0) {
            return r;
        }
        if ((r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
        if (ctx->stream_count < TR_PORTAL_MAX_STREAMS) {
            ctx->streams[ctx->stream_count++] = desc;
        }
    }
    if (r < 0) {
        return r;
    }
    return sd_bus_message_exit_container(m);
}

static int parse_results(sd_bus_message *m, response_ctx_t *ctx) {
    uint32_t response = 2;
    int r = sd_bus_message_read(m, "u", &response);
    if (r < 0) {
        return r;
    }
    ctx->response = response;

    r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (r < 0) {
        return 0;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char *key = NULL;
        if ((r = sd_bus_message_read(m, "s", &key)) < 0) {
            return r;
        }
        if ((r = sd_bus_message_enter_container(m, 'v', NULL)) < 0) {
            return r;
        }
        const char *sig = sd_bus_message_get_signature(m, 1);
        if (key && strcmp(key, "session_handle") == 0 && sig && strcmp(sig, "s") == 0) {
            const char *handle = NULL;
            if ((r = sd_bus_message_read(m, "s", &handle)) < 0) {
                return r;
            }
            if (handle) {
                snprintf(ctx->session_handle, sizeof(ctx->session_handle), "%s", handle);
            }
        } else if (key && strcmp(key, "restore_token") == 0 && sig && strcmp(sig, "s") == 0) {
            const char *token = NULL;
            if ((r = sd_bus_message_read(m, "s", &token)) < 0) {
                return r;
            }
            if (token) {
                snprintf(ctx->restore_token, sizeof(ctx->restore_token), "%s", token);
            }
        } else if (key && strcmp(key, "streams") == 0 && sig &&
                   strncmp(sig, "a(ua{sv})", 10) == 0) {
            if ((r = parse_streams(m, ctx)) < 0) {
                return r;
            }
        } else if ((r = sd_bus_message_skip(m, NULL)) < 0) {
            return r;
        }
        if ((r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
        if ((r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
    }
    if (r < 0) {
        return r;
    }
    return sd_bus_message_exit_container(m);
}

static int on_response(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    response_ctx_t *ctx = (response_ctx_t *)userdata;
    if (!sd_bus_message_is_signal(m, TR_PORTAL_REQUEST, "Response")) {
        return 0;
    }
    const char *path = sd_bus_message_get_path(m);
    if (!path || strcmp(path, ctx->want_path) != 0) {
        return 0;
    }
    if (parse_results(m, ctx) < 0) {
        ctx->response = 2;
    }
    ctx->received = true;
    return 0;
}

/* Expected request object path for a handle token, per the portal spec:
 * /org/freedesktop/portal/desktop/request/<sender>/<token>
 */
static void expected_request_path(sd_bus *bus, const char *token, char *out, size_t cap) {
    const char *unique = NULL;
    if (sd_bus_get_unique_name(bus, &unique) < 0) {
        unique = NULL;
    }
    char sender[128];
    size_t pos = 0;
    if (unique && unique[0] == ':') {
        unique++;
    }
    for (const char *p = unique ? unique : ""; *p && pos + 1 < sizeof(sender); ++p) {
        sender[pos++] = (*p == '.') ? '_' : *p;
    }
    sender[pos] = '\0';
    snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
}

static int wait_for_response(sd_bus *bus, response_ctx_t *ctx) {
    int64_t deadline = mono_us() + (int64_t)TR_PORTAL_TIMEOUT_US;
    while (!ctx->received) {
        int r = sd_bus_process(bus, NULL);
        if (r < 0) {
            return -1;
        }
        if (ctx->received) {
            break;
        }
        if (r == 0) {
            int64_t left = deadline - mono_us();
            if (left <= 0) {
                return -1;
            }
            if (sd_bus_wait(bus, (uint64_t)left) < 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* ---------- message helpers ---------- */

static int opt_string(sd_bus_message *m, const char *key, const char *value) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    if ((r = sd_bus_message_append(m, "s", key)) < 0) return r;
    if ((r = sd_bus_message_append(m, "v", "s", value)) < 0) return r;
    return sd_bus_message_close_container(m);
}

static int opt_u32(sd_bus_message *m, const char *key, uint32_t value) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    if ((r = sd_bus_message_append(m, "s", key)) < 0) return r;
    if ((r = sd_bus_message_append(m, "v", "u", value)) < 0) return r;
    return sd_bus_message_close_container(m);
}

static int opt_bool(sd_bus_message *m, const char *key, bool value) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    if ((r = sd_bus_message_append(m, "s", key)) < 0) return r;
    if ((r = sd_bus_message_append(m, "v", "b", (int)value)) < 0) return r;
    return sd_bus_message_close_container(m);
}

static int start_request(sd_bus *bus, const char *member, const char *token,
                         response_ctx_t *ctx, sd_bus_message **out) {
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(bus, &m, TR_PORTAL_DEST, TR_PORTAL_PATH,
                                           TR_PORTAL_IFACE, member);
    if (r < 0) {
        return r;
    }
    ctx->received = false;
    ctx->response = 2;
    expected_request_path(bus, token, ctx->want_path, sizeof(ctx->want_path));
    *out = m;
    return 0;
}

static int read_request_handle(sd_bus_message *reply, response_ctx_t *ctx) {
    const char *request_path = NULL;
    if (sd_bus_message_read(reply, "o", &request_path) < 0 || !request_path) {
        return -1;
    }
    snprintf(ctx->want_path, sizeof(ctx->want_path), "%s", request_path);
    return 0;
}

int tr_portal_open_screencast(int cursor_mode, tr_portal_stream_t *out,
                              char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    sd_bus *bus = NULL;
    int r = sd_bus_open_user(&bus);
    if (r < 0) {
        if (err) snprintf(err, err_cap, "Cannot connect to the session bus (%s)", strerror(-r));
        return -1;
    }

    sd_bus_error error = SD_BUS_ERROR_NULL;
    response_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    sd_bus_slot *slot = NULL;
    r = sd_bus_add_match(bus, &slot,
                         "type='signal',interface='org.freedesktop.portal.Request',member='Response'",
                         on_response, &ctx);
    if (r < 0) {
        if (err) snprintf(err, err_cap, "Cannot subscribe to portal signals");
        sd_bus_flush_close_unref(bus);
        return -1;
    }

    char session_token[40];
    char handle_token[40];
    random_token(session_token, sizeof(session_token));
    random_token(handle_token, sizeof(handle_token));

    /* CreateSession */
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    if (start_request(bus, "CreateSession", handle_token, &ctx, &m) < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = opt_string(m, "handle_token", handle_token);
    if (r >= 0) r = opt_string(m, "session_handle_token", session_token);
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_message_unref(m);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_call(bus, m, TR_PORTAL_TIMEOUT_US, &error, &reply);
    sd_bus_message_unref(m);
    m = NULL;
    if (r < 0 || !reply || read_request_handle(reply, &ctx) < 0) {
        if (err) {
            snprintf(err, err_cap, "CreateSession failed: %s",
                     error.message ? error.message : "no answer from the portal");
        }
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    sd_bus_message_unref(reply);
    reply = NULL;

    if (wait_for_response(bus, &ctx) < 0 || ctx.response != 0 || !ctx.session_handle[0]) {
        if (err) snprintf(err, err_cap, "The portal refused a screen-cast session");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    char session_handle[256];
    snprintf(session_handle, sizeof(session_handle), "%s", ctx.session_handle);

    char restore[512];
    tr_portal_token_load(restore, sizeof(restore));

    /* SelectSources */
    random_token(handle_token, sizeof(handle_token));
    memset(&ctx, 0, sizeof(ctx));
    if (start_request(bus, "SelectSources", handle_token, &ctx, &m) < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_message_append(m, "os", session_handle, "");
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = opt_string(m, "handle_token", handle_token);
    if (r >= 0) r = opt_u32(m, "types", 1);          /* MONITOR */
    if (r >= 0) r = opt_bool(m, "multiple", false);
    if (r >= 0) r = opt_u32(m, "cursor_mode", (uint32_t)cursor_mode);
    if (r >= 0) r = opt_u32(m, "persist_mode", 2);   /* persistent */
    if (r >= 0 && restore[0]) r = opt_string(m, "restore_token", restore);
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_message_unref(m);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_call(bus, m, TR_PORTAL_TIMEOUT_US, &error, &reply);
    sd_bus_message_unref(m);
    m = NULL;
    if (r < 0 || !reply || read_request_handle(reply, &ctx) < 0) {
        if (err) {
            snprintf(err, err_cap, "SelectSources failed: %s",
                     error.message ? error.message : "no answer from the portal");
        }
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    sd_bus_message_unref(reply);
    reply = NULL;

    if (wait_for_response(bus, &ctx) < 0 || ctx.response != 0) {
        if (err) snprintf(err, err_cap, "The portal refused the selected screen source");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }

    /* Start (the permission dialog is shown here) */
    random_token(handle_token, sizeof(handle_token));
    memset(&ctx, 0, sizeof(ctx));
    if (start_request(bus, "Start", handle_token, &ctx, &m) < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_message_append(m, "os", session_handle, "");
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = opt_string(m, "handle_token", handle_token);
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r < 0) {
        if (err) snprintf(err, err_cap, "Cannot build the portal request");
        sd_bus_message_unref(m);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    r = sd_bus_call(bus, m, TR_PORTAL_TIMEOUT_US, &error, &reply);
    sd_bus_message_unref(m);
    m = NULL;
    if (r < 0 || !reply || read_request_handle(reply, &ctx) < 0) {
        if (err) {
            snprintf(err, err_cap, "Screen cast start failed: %s",
                     error.message ? error.message : "no answer from the portal");
        }
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    sd_bus_message_unref(reply);
    reply = NULL;

    if (wait_for_response(bus, &ctx) < 0) {
        if (err) snprintf(err, err_cap, "No answer from the portal dialog");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    if (ctx.response == 1) {
        if (err) snprintf(err, err_cap, "Screen sharing was cancelled in the portal dialog");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    if (ctx.response != 0 || ctx.stream_count <= 0) {
        if (err) snprintf(err, err_cap, "The portal returned no screen-cast stream");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }

    r = sd_bus_call_method(bus, TR_PORTAL_DEST, TR_PORTAL_PATH, TR_PORTAL_IFACE,
                           "OpenPipeWireRemote", &error, &reply, "oa{sv}",
                           session_handle, 0);
    if (r < 0 || !reply) {
        if (err) {
            snprintf(err, err_cap, "OpenPipeWireRemote failed: %s",
                     error.message ? error.message : "no answer");
        }
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }

    int portal_fd = -1;
    r = sd_bus_message_read(reply, "h", &portal_fd);
    sd_bus_message_unref(reply);
    if (r < 0 || portal_fd < 0) {
        if (err) snprintf(err, err_cap, "The portal returned no PipeWire file descriptor");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    int dup_fd = fcntl(portal_fd, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0) {
        if (err) snprintf(err, err_cap, "Cannot duplicate the PipeWire file descriptor");
        sd_bus_error_free(&error);
        sd_bus_slot_unref(slot);
        sd_bus_flush_close_unref(bus);
        return -1;
    }

    out->fd = dup_fd;
    out->node_id = ctx.streams[0].id;
    out->width = ctx.streams[0].width;
    out->height = ctx.streams[0].height;
    out->x = ctx.streams[0].x;
    out->y = ctx.streams[0].y;
    if (ctx.restore_token[0]) {
        snprintf(out->restore_token, sizeof(out->restore_token), "%s", ctx.restore_token);
        out->restore_token_valid = true;
    }

    sd_bus_error_free(&error);
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(bus);
    return 0;
}
