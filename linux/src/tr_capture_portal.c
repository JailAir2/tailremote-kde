#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* KDE Plasma screen capture.
 *
 * The desktop portal (org.freedesktop.portal.ScreenCast) hands us a PipeWire
 * node and a remote file descriptor. A PipeWire stream consumes that node and
 * forwards every frame to the existing encoder callback.
 *
 * Only monitor capture is supported. Plasma has no API for creating virtual
 * outputs, so the headless helpers report "not supported" instead of failing
 * silently.
 */

#include "tr_capture.h"
#include "tr_outputs.h"
#include "tr_portal.h"

#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

struct tr_capture {
    char         display_id[64];
    int          target_fps;
    tr_frame_cb  on_frame;
    tr_cursor_cb on_cursor;
    void        *userdata;

    pthread_t    thread;
    bool         started;
    atomic_bool  active;
    atomic_bool  stop_req;
    atomic_bool  settle_req;
    atomic_bool  show_cursor;
    atomic_bool  dmabuf_disabled;
    int          wake_fd;

    /* PipeWire (capture thread only) */
    struct pw_thread_loop *loop;
    struct pw_stream      *stream;
    int                    pw_fd;
    uint32_t               node_id;

    struct spa_video_info_raw fmt;
    bool                      have_format;
    uint32_t                  drm_format;
    int32_t                   stream_w;
    int32_t                   stream_h;

    uint64_t frames;
    uint64_t drop_log_ms;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    int n = tr_outputs_list(out, max_out);
    if (n < 0) {
        fprintf(stderr, "[capture] cannot list Wayland outputs "
                        "(is WAYLAND_DISPLAY set for this process?)\n");
    }
    return n;
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    (void)width; (void)height; (void)fps; (void)scale;
    if (out_name && out_cap) out_name[0] = '\0';
    fprintf(stderr,
            "[capture] virtual displays are not supported on KDE Plasma; "
            "use a physical output or the Steam Deck screen\n");
    return -1;
}

int tr_capture_remove_headless(const char *name) {
    (void)name;
    return -1;
}

static uint32_t spa_format_to_drm(uint32_t fmt) {
    switch (fmt) {
        case SPA_VIDEO_FORMAT_BGRx:
            return TR_DRM_FORMAT_XRGB8888;
        case SPA_VIDEO_FORMAT_BGRA:
            return TR_DRM_FORMAT_ARGB8888;
        case SPA_VIDEO_FORMAT_RGBx:
            return TR_DRM_FORMAT_XBGR8888;
        case SPA_VIDEO_FORMAT_RGBA:
            return TR_DRM_FORMAT_ABGR8888;
        default:
            return 0;
    }
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (id != SPA_PARAM_Format || !param) {
        return;
    }
    struct spa_video_info_raw raw;
    memset(&raw, 0, sizeof(raw));
    if (spa_format_video_raw_parse(param, &raw) < 0) {
        fprintf(stderr, "[capture] cannot parse the negotiated video format\n");
        return;
    }
    cap->fmt = raw;
    cap->have_format = true;
    cap->drm_format = spa_format_to_drm(raw.format);
    if (cap->drm_format == 0) {
        fprintf(stderr, "[capture] unsupported pixel format %u from the portal stream\n",
                (unsigned)raw.format);
        return;
    }
    cap->stream_w = (int32_t)raw.size.width;
    cap->stream_h = (int32_t)raw.size.height;
    fprintf(stderr, "[capture] portal stream %dx%d format=%u\n",
            (int)raw.size.width, (int)raw.size.height, (unsigned)raw.format);
}

static void on_process(void *data) {
    tr_capture_t *cap = (tr_capture_t *)data;
    struct pw_buffer *pw_buf = NULL;
    if (!cap || !cap->stream) {
        return;
    }
    pw_buf = pw_stream_dequeue_buffer(cap->stream);
    if (!pw_buf) {
        return;
    }

    struct spa_buffer *buf = pw_buf->buffer;
    if (buf && buf->n_datas > 0 && cap->have_format && cap->drm_format != 0) {
        struct spa_data *d = &buf->datas[0];
        if (d->data && d->chunk) {
            uint32_t offset = d->chunk->offset;
            if (offset >= d->maxsize) {
                offset = 0;
            }
            uint32_t stride = d->chunk->stride > 0 ? (uint32_t)d->chunk->stride
                                                   : (uint32_t)cap->stream_w * 4u;
            uint32_t size = d->chunk->size > 0 ? d->chunk->size
                                               : stride * (uint32_t)cap->stream_h;

            tr_frame_t frame;
            memset(&frame, 0, sizeof(frame));
            frame.width = (uint32_t)cap->stream_w;
            frame.height = (uint32_t)cap->stream_h;
            frame.stride = stride;
            frame.drm_format = cap->drm_format;
            frame.drm_modifier = 0;
            frame.dmabuf_fd = -1;
            frame.shm_data = (const uint8_t *)d->data + offset;
            frame.shm_size = size;
            frame.pts_us = mono_us();
            frame.is_dmabuf = false;
            frame.is_settle = false;
            frame.y_invert = false;

            if (frame.width > 0 && frame.height > 0 && cap->on_frame &&
                atomic_load(&cap->active)) {
                cap->on_frame(&frame, cap->userdata);
                cap->frames++;
            }
        }
    }

    pw_stream_queue_buffer(cap->stream, pw_buf);
}

static void on_state_changed(void *data, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error) {
    (void)data; (void)old;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "[capture] PipeWire stream error: %s\n", error ? error : "unknown");
    }
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = on_param_changed,
    .process = on_process,
    .state_changed = on_state_changed,
};

/* Open the portal session and connect a consumer stream. Runs in the capture
 * thread because the portal may show a dialog that waits for the user. */
static int portal_capture_start(tr_capture_t *cap) {
    char restore_token[512];
    tr_portal_token_load(restore_token, sizeof(restore_token));

    tr_portal_stream_t stream;
    char err[256] = {0};
    if (tr_portal_open_screencast(TR_PORTAL_CURSOR_EMBEDDED, &stream, err, sizeof(err)) != 0) {
        fprintf(stderr, "[capture] screen-cast portal failed: %s\n",
                err[0] ? err : "unknown error");
        return -1;
    }
    if (stream.restore_token_valid) {
        (void)tr_portal_token_save(stream.restore_token);
    }
    cap->pw_fd = stream.fd;
    cap->node_id = stream.node_id;

    pw_init(NULL, NULL);
    cap->loop = pw_thread_loop_new("tailremote-capture", NULL);
    if (!cap->loop) {
        fprintf(stderr, "[capture] cannot create a PipeWire thread loop\n");
        close(cap->pw_fd);
        cap->pw_fd = -1;
        return -1;
    }

    cap->stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(cap->loop), "tailremote-capture",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                          PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen",
                          PW_KEY_APP_ID, "tailremote",
                          PW_KEY_APP_NAME, "TailRemote",
                          PW_KEY_NODE_NAME, "tailremote-capture",
                          NULL),
        &k_stream_events, cap);
    if (!cap->stream) {
        fprintf(stderr, "[capture] cannot create the PipeWire stream\n");
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
        close(cap->pw_fd);
        cap->pw_fd = -1;
        return -1;
    }
    uint8_t params_buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(params_buffer, sizeof(params_buffer));
    struct spa_rectangle rect_def = SPA_RECTANGLE(1280, 800);
    struct spa_rectangle rect_min = SPA_RECTANGLE(1, 1);
    struct spa_rectangle rect_max = SPA_RECTANGLE(8192, 8192);
    struct spa_fraction rate_def = SPA_FRACTION(0, 1);
    struct spa_fraction rate_min = SPA_FRACTION(0, 1);
    struct spa_fraction rate_max = SPA_FRACTION(240, 1);

    const struct spa_pod *params[2];
    params[0] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                               SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&rect_def, &rect_min, &rect_max),
        SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&rate_def, &rate_min, &rate_max));

    params[1] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));

    if (pw_thread_loop_start(cap->loop) < 0) {
        fprintf(stderr, "[capture] cannot start the PipeWire thread loop\n");
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
        close(cap->pw_fd);
        cap->pw_fd = -1;
        return -1;
    }

    int rc = pw_stream_connect(cap->stream, PW_DIRECTION_INPUT, cap->node_id,
                               PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                               params, 2);
    if (rc < 0) {
        fprintf(stderr, "[capture] cannot connect to the portal PipeWire node (%d)\n", rc);
        return -1;
    }
    return 0;
}

static void portal_capture_stop(tr_capture_t *cap) {
    if (cap->stream) {
        pw_thread_loop_lock(cap->loop);
        pw_stream_disconnect(cap->stream);
        pw_stream_destroy(cap->stream);
        pw_thread_loop_unlock(cap->loop);
        cap->stream = NULL;
    }
    if (cap->loop) {
        pw_thread_loop_stop(cap->loop);
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
        pw_deinit();
    }
    if (cap->pw_fd >= 0) {
        close(cap->pw_fd);
        cap->pw_fd = -1;
    }
}

static void *capture_thread_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;

    if (portal_capture_start(cap) != 0) {
        atomic_store(&cap->active, false);
        portal_capture_stop(cap);
        return NULL;
    }

    while (!atomic_load(&cap->stop_req)) {
        if (cap->loop) {
            pw_thread_loop_lock(cap->loop);
            if (!atomic_load(&cap->stop_req)) {
                pw_thread_loop_timed_wait(cap->loop, 1);
            }
            pw_thread_loop_unlock(cap->loop);
        } else {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000L };
            nanosleep(&ts, NULL);
        }
    }

    portal_capture_stop(cap);
    atomic_store(&cap->active, false);
    return NULL;
}

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                void *userdata) {
    if (!on_frame) {
        return NULL;
    }
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) {
        return NULL;
    }
    if (display_id && display_id[0]) {
        snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    }
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame = on_frame;
    cap->on_cursor = on_cursor;
    cap->userdata = userdata;
    cap->pw_fd = -1;
    cap->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    atomic_init(&cap->active, false);
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, true);
    atomic_init(&cap->dmabuf_disabled, false);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap || cap->started) {
        return -1;
    }
    tr_desktop_wake_display();
    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->active, true);
    if (pthread_create(&cap->thread, NULL, capture_thread_main, cap) != 0) {
        atomic_store(&cap->active, false);
        return -1;
    }
    cap->started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) {
        return;
    }
    atomic_store(&cap->stop_req, true);
    atomic_store(&cap->active, false);
    if (cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(cap->wake_fd, &one, sizeof(one));
        (void)ign;
    }
    pthread_join(cap->thread, NULL);
    cap->started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) {
        return;
    }
    /* The portal fixes the cursor mode when the session starts (embedded). */
    atomic_store(&cap->show_cursor, show);
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    /* Frames are memory buffers, so there is nothing to disable. */
    atomic_store(&cap->dmabuf_disabled, true);
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    /* The stream runs continuously; no settle frames are needed. */
    atomic_store(&cap->settle_req, true);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    tr_capture_stop(cap);
    if (cap->wake_fd >= 0) {
        close(cap->wake_fd);
        cap->wake_fd = -1;
    }
    free(cap);
}
