#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Wayland output enumeration for KDE Plasma (KWin).
 *
 * KWin does not implement zwlr_screencopy or any compositor-specific command
 * line tool, so displays are discovered through the standard wl_output
 * interface. Logical geometry (x, y, width, height, scale) is what the
 * pointer mapping and the UI both need.
 */

#include "tr_outputs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#define TR_OUTPUTS_MAX 16

typedef struct {
    struct wl_output *proxy;
    tr_display_t      display;
    int32_t           mode_w;
    int32_t           mode_h;
    int32_t           refresh_mhz;
    int32_t           scale;
    bool              have_mode;
    bool              have_geometry;
    char              name[64];
    char              description[128];
} output_entry_t;

typedef struct {
    struct wl_display    *dpy;
    struct wl_registry   *reg;
    output_entry_t        entries[TR_OUTPUTS_MAX];
    int                   count;
} output_list_t;

static void on_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                        int32_t pw, int32_t ph, int32_t subpixel,
                        const char *make, const char *model, int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)transform;
    output_entry_t *e = (output_entry_t *)data;
    e->display.x = x;
    e->display.y = y;
    e->have_geometry = true;
    if (!e->description[0]) {
        if (make && model && make[0] && model[0]) {
            snprintf(e->description, sizeof(e->description), "%s %s", make, model);
        } else if (make && make[0]) {
            snprintf(e->description, sizeof(e->description), "%s", make);
        } else if (model && model[0]) {
            snprintf(e->description, sizeof(e->description), "%s", model);
        }
    }
}

static void on_mode(void *data, struct wl_output *o, uint32_t flags,
                    int32_t w, int32_t h, int32_t refresh) {
    (void)o;
    output_entry_t *e = (output_entry_t *)data;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) {
        return;
    }
    e->mode_w = w;
    e->mode_h = h;
    e->refresh_mhz = refresh;
    e->have_mode = true;
}

static void on_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void on_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    output_entry_t *e = (output_entry_t *)data;
    e->scale = factor > 0 ? factor : 1;
}

static void on_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    output_entry_t *e = (output_entry_t *)data;
    if (name) {
        snprintf(e->name, sizeof(e->name), "%s", name);
    }
}

static void on_description(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    output_entry_t *e = (output_entry_t *)data;
    if (desc && desc[0]) {
        snprintf(e->description, sizeof(e->description), "%s", desc);
    }
}

static const struct wl_output_listener k_output_listener = {
    .geometry = on_geometry,
    .mode = on_mode,
    .done = on_done,
    .scale = on_scale,
    .name = on_name,
    .description = on_description,
};

static void on_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    output_list_t *list = (output_list_t *)data;
    if (strcmp(iface, wl_output_interface.name) != 0) {
        return;
    }
    if (list->count >= TR_OUTPUTS_MAX) {
        return;
    }
    uint32_t bind_version = version < 4u ? version : 4u;
    output_entry_t *e = &list->entries[list->count];
    memset(e, 0, sizeof(*e));
    e->scale = 1;
    e->proxy = (struct wl_output *)wl_registry_bind(
        reg, name, &wl_output_interface, bind_version);
    if (!e->proxy) {
        return;
    }
    wl_output_add_listener(e->proxy, &k_output_listener, e);
    list->count++;
}

static void on_registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_registry_listener = {
    .global = on_registry_global,
    .global_remove = on_registry_global_remove,
};

int tr_outputs_list(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    output_list_t list;
    memset(&list, 0, sizeof(list));

    list.dpy = wl_display_connect(NULL);
    if (!list.dpy) {
        return -1;
    }
    list.reg = wl_display_get_registry(list.dpy);
    if (!list.reg) {
        wl_display_disconnect(list.dpy);
        return -1;
    }
    wl_registry_add_listener(list.reg, &k_registry_listener, &list);
    if (wl_display_roundtrip(list.dpy) < 0) {
        wl_registry_destroy(list.reg);
        wl_display_disconnect(list.dpy);
        return -1;
    }
    /* Second roundtrip: wl_output geometry / mode / scale / name events. */
    if (wl_display_roundtrip(list.dpy) < 0) {
        for (int i = 0; i < list.count; ++i) {
            wl_output_destroy(list.entries[i].proxy);
        }
        wl_registry_destroy(list.reg);
        wl_display_disconnect(list.dpy);
        return -1;
    }

    int count = 0;
    for (int i = 0; i < list.count && count < max_out; ++i) {
        output_entry_t *e = &list.entries[i];
        if (!e->have_mode || e->mode_w <= 0 || e->mode_h <= 0) {
            continue;
        }
        tr_display_t d;
        memset(&d, 0, sizeof(d));
        if (e->name[0]) {
            snprintf(d.id, sizeof(d.id), "%s", e->name);
        } else {
            snprintf(d.id, sizeof(d.id), "output-%d", i);
        }
        snprintf(d.name, sizeof(d.name), "%s", e->description[0] ? e->description : d.id);
        d.x = e->display.x;
        d.y = e->display.y;
        d.width = (int32_t)lround((double)e->mode_w / (double)(e->scale > 0 ? e->scale : 1));
        d.height = (int32_t)lround((double)e->mode_h / (double)(e->scale > 0 ? e->scale : 1));
        if (d.width <= 0) d.width = e->mode_w;
        if (d.height <= 0) d.height = e->mode_h;
        d.refresh_hz = e->refresh_mhz > 0 ? (int32_t)lround((double)e->refresh_mhz / 1000.0) : 0;
        d.scale = (float)(e->scale > 0 ? e->scale : 1);
        d.primary = (count == 0);
        d.headless = false;
        out[count++] = d;
    }

    for (int i = 0; i < list.count; ++i) {
        if (list.entries[i].proxy) {
            wl_output_destroy(list.entries[i].proxy);
        }
    }
    wl_registry_destroy(list.reg);
    wl_display_disconnect(list.dpy);

    return count > 0 ? count : -1;
}

bool tr_outputs_find(const char *id, tr_display_t *out) {
    if (!out) {
        return false;
    }
    tr_display_t list[TR_OUTPUTS_MAX];
    int n = tr_outputs_list(list, TR_OUTPUTS_MAX);
    if (n <= 0) {
        return false;
    }
    if (id && id[0]) {
        for (int i = 0; i < n; ++i) {
            if (strcmp(list[i].id, id) == 0 || strcmp(list[i].name, id) == 0) {
                *out = list[i];
                return true;
            }
        }
        /* Unknown id: treat as the primary output so a stale name from a
         * previous session still gives the viewer a picture. */
    }
    *out = list[0];
    return true;
}

void tr_outputs_bounds(int32_t *x0, int32_t *y0, int32_t *x1, int32_t *y1) {
    if (x0) *x0 = 0;
    if (y0) *y0 = 0;
    if (x1) *x1 = 0;
    if (y1) *y1 = 0;

    tr_display_t list[TR_OUTPUTS_MAX];
    int n = tr_outputs_list(list, TR_OUTPUTS_MAX);
    if (n <= 0) {
        return;
    }
    int32_t minx = 0, miny = 0, maxx = 0, maxy = 0;
    bool first = true;
    for (int i = 0; i < n; ++i) {
        int32_t l = list[i].x;
        int32_t t = list[i].y;
        int32_t r = l + list[i].width;
        int32_t b = t + list[i].height;
        if (first) {
            minx = l; miny = t; maxx = r; maxy = b;
            first = false;
            continue;
        }
        if (l < minx) minx = l;
        if (t < miny) miny = t;
        if (r > maxx) maxx = r;
        if (b > maxy) maxy = b;
    }
    if (x0) *x0 = minx;
    if (y0) *y0 = miny;
    if (x1) *x1 = maxx;
    if (y1) *y1 = maxy;
}
