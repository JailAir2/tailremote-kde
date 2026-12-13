#include "tr_panel.h"

#include "MiniQr.h"
#include "tr_capture.h"
#include "tr_input.h"
#include "tr_json.h"
#include "tr_omarchy.h"
#include "tr_tailscale.h"
#include "tr_wol.h"
#include "xdg-shell-client-protocol.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#ifndef TAILREMOTE_VERSION
#define TAILREMOTE_VERSION "2.0.0"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifndef BTN_LEFT
#define BTN_LEFT 0x110
#endif

/* Linux evdev keycodes (for wl_keyboard.key) */
#define TR_KEY_ESC 1
#define TR_KEY_Q   16
#define TR_KEY_R   19
#define TR_KEY_C   46
#define TR_KEY_F5  63

/* ============================================================================
 * Minimal Runtime dlopen ABI for Cairo, PangoCairo, GObject & wayland-cursor
 * Zero compile-time or hard runtime GUI library dependencies!
 * ============================================================================ */

typedef struct _cairo cairo_t;
typedef struct _cairo_surface cairo_surface_t;
typedef struct _cairo_pattern cairo_pattern_t;
typedef struct _PangoLayout PangoLayout;
typedef struct _PangoFontDescription PangoFontDescription;

typedef struct {
    double x_bearing;
    double y_bearing;
    double width;
    double height;
    double x_advance;
    double y_advance;
} cairo_text_extents_t;

enum {
    TR_CAIRO_FORMAT_ARGB32 = 0,
    TR_CAIRO_STATUS_SUCCESS = 0,
    TR_CAIRO_LINE_CAP_ROUND = 1,
    TR_CAIRO_LINE_JOIN_MITER = 0,
    TR_CAIRO_LINE_JOIN_ROUND = 1,
    TR_CAIRO_ANTIALIAS_DEFAULT = 0,
    TR_CAIRO_ANTIALIAS_NONE = 1,
    TR_CAIRO_FONT_SLANT_NORMAL = 0,
    TR_CAIRO_FONT_WEIGHT_NORMAL = 0,
    TR_CAIRO_FONT_WEIGHT_BOLD = 1,
    TR_PANGO_SCALE = 1024,
    TR_PANGO_WEIGHT_NORMAL = 400,
    TR_PANGO_WEIGHT_MEDIUM = 500,
    TR_PANGO_WEIGHT_SEMIBOLD = 600,
    TR_PANGO_WEIGHT_BOLD = 700,
    TR_PANGO_ELLIPSIZE_NONE = 0,
    TR_PANGO_ELLIPSIZE_START = 1,
    TR_PANGO_ELLIPSIZE_MIDDLE = 2,
    TR_PANGO_ELLIPSIZE_END = 3,
    TR_PANGO_ALIGN_LEFT = 0,
    TR_PANGO_ALIGN_CENTER = 1,
    TR_PANGO_ALIGN_RIGHT = 2,
};

struct wl_cursor_theme;
struct wl_cursor_image {
    uint32_t width;
    uint32_t height;
    uint32_t hotspot_x;
    uint32_t hotspot_y;
    uint32_t delay;
};
struct wl_cursor {
    unsigned int image_count;
    struct wl_cursor_image **images;
    char *name;
};

typedef struct {
    void *h_cairo;
    void *h_pango;
    void *h_pangocairo;
    void *h_gobject;
    void *h_wlcursor;
    bool has_pango;
    bool has_wlcursor;

    /* Cairo */
    cairo_surface_t *(*image_surface_create)(int format, int width, int height);
    cairo_surface_t *(*image_surface_create_for_data)(unsigned char *data, int format,
                                                      int width, int height, int stride);
    void (*surface_destroy)(cairo_surface_t *s);
    void (*surface_flush)(cairo_surface_t *s);
    int (*surface_write_to_png)(cairo_surface_t *s, const char *filename);
    cairo_t *(*create)(cairo_surface_t *target);
    void (*destroy)(cairo_t *cr);
    void (*save)(cairo_t *cr);
    void (*restore)(cairo_t *cr);
    void (*scale)(cairo_t *cr, double sx, double sy);
    void (*translate)(cairo_t *cr, double tx, double ty);
    void (*set_source_rgba)(cairo_t *cr, double r, double g, double b, double a);
    void (*set_source_rgb)(cairo_t *cr, double r, double g, double b);
    void (*set_line_width)(cairo_t *cr, double width);
    void (*set_line_cap)(cairo_t *cr, int cap);
    void (*set_line_join)(cairo_t *cr, int join);
    void (*set_antialias)(cairo_t *cr, int antialias);
    void (*new_path)(cairo_t *cr);
    void (*new_sub_path)(cairo_t *cr);
    void (*close_path)(cairo_t *cr);
    void (*move_to)(cairo_t *cr, double x, double y);
    void (*line_to)(cairo_t *cr, double x, double y);
    void (*arc)(cairo_t *cr, double xc, double yc, double radius, double a1, double a2);
    void (*rectangle)(cairo_t *cr, double x, double y, double w, double h);
    void (*fill)(cairo_t *cr);
    void (*fill_preserve)(cairo_t *cr);
    void (*stroke)(cairo_t *cr);
    void (*clip)(cairo_t *cr);
    void (*paint)(cairo_t *cr);
    void (*select_font_face)(cairo_t *cr, const char *family, int slant, int weight);
    void (*set_font_size)(cairo_t *cr, double size);
    void (*show_text)(cairo_t *cr, const char *utf8);
    void (*text_extents)(cairo_t *cr, const char *utf8, cairo_text_extents_t *ext);

    /* Optional Pango + PangoCairo + GObject entry points */
    PangoLayout *(*pango_cairo_create_layout)(cairo_t *cr);
    void (*pango_cairo_show_layout)(cairo_t *cr, PangoLayout *layout);
    PangoFontDescription *(*pango_font_description_new)(void);
    void (*pango_font_description_free)(PangoFontDescription *desc);
    void (*pango_font_description_set_family)(PangoFontDescription *desc, const char *family);
    void (*pango_font_description_set_weight)(PangoFontDescription *desc, int weight);
    void (*pango_font_description_set_absolute_size)(PangoFontDescription *desc, double size);
    void (*pango_layout_set_font_description)(PangoLayout *layout, const PangoFontDescription *desc);
    void (*pango_layout_set_text)(PangoLayout *layout, const char *text, int length);
    void (*pango_layout_set_width)(PangoLayout *layout, int width);
    void (*pango_layout_set_ellipsize)(PangoLayout *layout, int ellipsize);
    void (*pango_layout_set_alignment)(PangoLayout *layout, int alignment);
    void (*pango_layout_set_single_paragraph_mode)(PangoLayout *layout, int setting);
    void (*pango_layout_get_pixel_size)(PangoLayout *layout, int *width, int *height);
    void (*g_object_unref)(void *obj);

    /* libwayland-cursor (optional) */
    struct wl_cursor_theme *(*wl_cursor_theme_load)(const char *name, int size, struct wl_shm *shm);
    void (*wl_cursor_theme_destroy)(struct wl_cursor_theme *theme);
    struct wl_cursor *(*wl_cursor_theme_get_cursor)(struct wl_cursor_theme *theme, const char *name);
    struct wl_buffer *(*wl_cursor_image_get_buffer)(struct wl_cursor_image *image);
} tr_gfx_t;

/* Minimal runtime dlopen ABI for libcurl (parallel peer /api/device probing) */
enum {
    TR_CURL_GLOBAL_DEFAULT          = 3,
    TR_CURLOPT_NOSIGNAL             = 99,
    TR_CURLOPT_TIMEOUT_MS           = 155,
    TR_CURLOPT_CONNECTTIMEOUT_MS    = 156,
    TR_CURLOPT_WRITEDATA            = 10001,
    TR_CURLOPT_URL                  = 10002,
    TR_CURLOPT_PROXY                = 10004,
    TR_CURLOPT_PRIVATE              = 10103,
    TR_CURLOPT_WRITEFUNCTION        = 20011,
    TR_CURLINFO_PRIVATE             = 1048597,
    TR_CURLINFO_RESPONSE_CODE       = 2097154,
    TR_CURLINFO_NAMELOOKUP_TIME     = 3145732, /* CURLINFO_DOUBLE (0x300000) + 4 */
    TR_CURLINFO_CONNECT_TIME        = 3145733, /* CURLINFO_DOUBLE (0x300000) + 5 */
    TR_CURLMOPT_MAX_TOTAL_CONNECTIONS = 13,
    TR_CURLMSG_DONE                 = 1,
};

typedef struct {
    int msg;
    void *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
} tr_curl_msg_t;

typedef struct {
    void *h_curl;
    bool loaded;
    int (*global_init)(long flags);
    void *(*easy_init)(void);
    int (*easy_setopt)(void *curl, int option, ...);
    int (*easy_getinfo)(void *curl, int info, ...);
    void (*easy_cleanup)(void *curl);
    void *(*multi_init)(void);
    int (*multi_add_handle)(void *multi, void *easy);
    int (*multi_remove_handle)(void *multi, void *easy);
    int (*multi_perform)(void *multi, int *running_handles);
    int (*multi_poll)(void *multi, void *extra_fds, unsigned int extra_nfds, int timeout_ms, int *numfds);
    tr_curl_msg_t *(*multi_info_read)(void *multi, int *msgs_in_queue);
    int (*multi_cleanup)(void *multi);
    int (*multi_setopt)(void *multi, int option, ...);
} tr_curl_t;

static bool load_sym(void *handle, void *dst_fn_ptr, const char *name) {
    void *sym = dlsym(handle, name);
    if (!sym) return false;
    memcpy(dst_fn_ptr, &sym, sizeof(sym));
    return true;
}

static bool tr_gfx_load(tr_gfx_t *g) {
    memset(g, 0, sizeof(*g));
    g->h_cairo = dlopen("libcairo.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!g->h_cairo) {
        return false;
    }

    bool ok = true;
    ok &= load_sym(g->h_cairo, &g->image_surface_create, "cairo_image_surface_create");
    ok &= load_sym(g->h_cairo, &g->image_surface_create_for_data, "cairo_image_surface_create_for_data");
    ok &= load_sym(g->h_cairo, &g->surface_destroy, "cairo_surface_destroy");
    ok &= load_sym(g->h_cairo, &g->surface_flush, "cairo_surface_flush");
    ok &= load_sym(g->h_cairo, &g->surface_write_to_png, "cairo_surface_write_to_png");
    ok &= load_sym(g->h_cairo, &g->create, "cairo_create");
    ok &= load_sym(g->h_cairo, &g->destroy, "cairo_destroy");
    ok &= load_sym(g->h_cairo, &g->save, "cairo_save");
    ok &= load_sym(g->h_cairo, &g->restore, "cairo_restore");
    ok &= load_sym(g->h_cairo, &g->scale, "cairo_scale");
    ok &= load_sym(g->h_cairo, &g->translate, "cairo_translate");
    ok &= load_sym(g->h_cairo, &g->set_source_rgba, "cairo_set_source_rgba");
    ok &= load_sym(g->h_cairo, &g->set_source_rgb, "cairo_set_source_rgb");
    ok &= load_sym(g->h_cairo, &g->set_line_width, "cairo_set_line_width");
    ok &= load_sym(g->h_cairo, &g->set_line_cap, "cairo_set_line_cap");
    ok &= load_sym(g->h_cairo, &g->set_line_join, "cairo_set_line_join");
    ok &= load_sym(g->h_cairo, &g->set_antialias, "cairo_set_antialias");
    ok &= load_sym(g->h_cairo, &g->new_path, "cairo_new_path");
    ok &= load_sym(g->h_cairo, &g->new_sub_path, "cairo_new_sub_path");
    ok &= load_sym(g->h_cairo, &g->close_path, "cairo_close_path");
    ok &= load_sym(g->h_cairo, &g->move_to, "cairo_move_to");
    ok &= load_sym(g->h_cairo, &g->line_to, "cairo_line_to");
    ok &= load_sym(g->h_cairo, &g->arc, "cairo_arc");
    ok &= load_sym(g->h_cairo, &g->rectangle, "cairo_rectangle");
    ok &= load_sym(g->h_cairo, &g->fill, "cairo_fill");
    ok &= load_sym(g->h_cairo, &g->fill_preserve, "cairo_fill_preserve");
    ok &= load_sym(g->h_cairo, &g->stroke, "cairo_stroke");
    ok &= load_sym(g->h_cairo, &g->clip, "cairo_clip");
    ok &= load_sym(g->h_cairo, &g->paint, "cairo_paint");
    ok &= load_sym(g->h_cairo, &g->select_font_face, "cairo_select_font_face");
    ok &= load_sym(g->h_cairo, &g->set_font_size, "cairo_set_font_size");
    ok &= load_sym(g->h_cairo, &g->show_text, "cairo_show_text");
    ok &= load_sym(g->h_cairo, &g->text_extents, "cairo_text_extents");
    if (!ok) {
        dlclose(g->h_cairo);
        g->h_cairo = NULL;
        return false;
    }

    /* Optional PangoCairo for high-craft typography & ellipsis */
    g->h_pangocairo = dlopen("libpangocairo-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    g->h_pango = dlopen("libpango-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    g->h_gobject = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (g->h_pangocairo && g->h_pango && g->h_gobject) {
        bool pok = true;
        pok &= load_sym(g->h_pangocairo, &g->pango_cairo_create_layout, "pango_cairo_create_layout");
        pok &= load_sym(g->h_pangocairo, &g->pango_cairo_show_layout, "pango_cairo_show_layout");
        pok &= load_sym(g->h_pango, &g->pango_font_description_new, "pango_font_description_new");
        pok &= load_sym(g->h_pango, &g->pango_font_description_free, "pango_font_description_free");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_family, "pango_font_description_set_family");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_weight, "pango_font_description_set_weight");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_absolute_size, "pango_font_description_set_absolute_size");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_font_description, "pango_layout_set_font_description");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_text, "pango_layout_set_text");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_width, "pango_layout_set_width");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_ellipsize, "pango_layout_set_ellipsize");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_alignment, "pango_layout_set_alignment");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_single_paragraph_mode, "pango_layout_set_single_paragraph_mode");
        pok &= load_sym(g->h_pango, &g->pango_layout_get_pixel_size, "pango_layout_get_pixel_size");
        pok &= load_sym(g->h_gobject, &g->g_object_unref, "g_object_unref");
        g->has_pango = pok;
    }

    /* Optional libwayland-cursor for hand/default pointer feedback */
    g->h_wlcursor = dlopen("libwayland-cursor.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (g->h_wlcursor) {
        bool cok = true;
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_load, "wl_cursor_theme_load");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_destroy, "wl_cursor_theme_destroy");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_get_cursor, "wl_cursor_theme_get_cursor");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_image_get_buffer, "wl_cursor_image_get_buffer");
        g->has_wlcursor = cok;
    }

    return true;
}

static void tr_gfx_unload(tr_gfx_t *g) {
    if (g->h_wlcursor) dlclose(g->h_wlcursor);
    if (g->h_pangocairo) dlclose(g->h_pangocairo);
    if (g->h_pango) dlclose(g->h_pango);
    if (g->h_gobject) dlclose(g->h_gobject);
    if (g->h_cairo) dlclose(g->h_cairo);
    memset(g, 0, sizeof(*g));
}

static bool tr_curl_load(tr_curl_t *c) {
    memset(c, 0, sizeof(*c));
    c->h_curl = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_LOCAL);
    if (!c->h_curl) return false;
    bool ok = true;
    ok &= load_sym(c->h_curl, &c->global_init, "curl_global_init");
    ok &= load_sym(c->h_curl, &c->easy_init, "curl_easy_init");
    ok &= load_sym(c->h_curl, &c->easy_setopt, "curl_easy_setopt");
    ok &= load_sym(c->h_curl, &c->easy_getinfo, "curl_easy_getinfo");
    ok &= load_sym(c->h_curl, &c->easy_cleanup, "curl_easy_cleanup");
    ok &= load_sym(c->h_curl, &c->multi_init, "curl_multi_init");
    ok &= load_sym(c->h_curl, &c->multi_add_handle, "curl_multi_add_handle");
    ok &= load_sym(c->h_curl, &c->multi_remove_handle, "curl_multi_remove_handle");
    ok &= load_sym(c->h_curl, &c->multi_perform, "curl_multi_perform");
    ok &= load_sym(c->h_curl, &c->multi_poll, "curl_multi_poll");
    ok &= load_sym(c->h_curl, &c->multi_info_read, "curl_multi_info_read");
    ok &= load_sym(c->h_curl, &c->multi_cleanup, "curl_multi_cleanup");
    ok &= load_sym(c->h_curl, &c->multi_setopt, "curl_multi_setopt");
    if (!ok) {
        dlclose(c->h_curl);
        memset(c, 0, sizeof(*c));
        return false;
    }
    (void)c->global_init(TR_CURL_GLOBAL_DEFAULT);
    c->loaded = true;
    return true;
}

static void tr_curl_unload(tr_curl_t *c) {
    if (c->h_curl) dlclose(c->h_curl);
    memset(c, 0, sizeof(*c));
}

/* ============================================================================
 * Color Math, Omarchy Palette Derivation & WCAG AA Contrast
 * ============================================================================ */

typedef struct {
    double r;
    double g;
    double b;
    double a;
} tr_rgba_t;

typedef struct {
    bool is_light;
    bool omarchy_detected;
    char theme_name[64];

    tr_rgba_t bg;
    tr_rgba_t fg;
    tr_rgba_t fg_secondary;
    tr_rgba_t fg_muted;
    tr_rgba_t surface;
    tr_rgba_t surface_alt;
    tr_rgba_t seg_track;
    tr_rgba_t seg_active;
    tr_rgba_t hover;
    tr_rgba_t press;
    tr_rgba_t border;
    tr_rgba_t border_strong;
    tr_rgba_t divider;
    tr_rgba_t accent;
    tr_rgba_t accent_hover;
    tr_rgba_t accent_press;
    tr_rgba_t accent_fg;
    tr_rgba_t accent_bg;
    tr_rgba_t accent_icon;
    tr_rgba_t btn_secondary;
    tr_rgba_t btn_secondary_hover;
    tr_rgba_t btn_secondary_press;
    tr_rgba_t btn_secondary_border;
    tr_rgba_t btn_secondary_fg;
    tr_rgba_t emerald;
    tr_rgba_t emerald_bg;
    tr_rgba_t emerald_border;
    tr_rgba_t emerald_fg;
    tr_rgba_t warning;
    tr_rgba_t warning_bg;
    tr_rgba_t warning_border;
    tr_rgba_t destructive;
    tr_rgba_t shadow;
} tr_palette_t;

static tr_rgba_t rgba_make(double r, double g, double b, double a) {
    tr_rgba_t c = { r, g, b, a };
    return c;
}

static tr_rgba_t rgba_with_alpha(tr_rgba_t c, double a) {
    c.a = a;
    return c;
}

static tr_rgba_t rgba_mix(tr_rgba_t a, tr_rgba_t b, double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    tr_rgba_t out = {
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
        a.a + (b.a - a.a) * t,
    };
    return out;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parse_hex_color(const char *s, tr_rgba_t *out) {
    if (!s || s[0] != '#') return false;
    size_t len = strlen(s);
    if (len == 4) {
        int r = hex_nibble(s[1]), g = hex_nibble(s[2]), b = hex_nibble(s[3]);
        if (r < 0 || g < 0 || b < 0) return false;
        *out = rgba_make((r * 17) / 255.0, (g * 17) / 255.0, (b * 17) / 255.0, 1.0);
        return true;
    }
    if (len == 7 || len == 9) {
        int v[8];
        for (size_t i = 0; i < len - 1; ++i) {
            v[i] = hex_nibble(s[1 + i]);
            if (v[i] < 0) return false;
        }
        double r = (v[0] * 16 + v[1]) / 255.0;
        double g = (v[2] * 16 + v[3]) / 255.0;
        double b = (v[4] * 16 + v[5]) / 255.0;
        double a = (len == 9) ? ((v[6] * 16 + v[7]) / 255.0) : 1.0;
        *out = rgba_make(r, g, b, a);
        return true;
    }
    return false;
}

static double srgb_linearize(double c) {
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}

static double relative_luminance(tr_rgba_t c) {
    return 0.2126 * srgb_linearize(c.r)
         + 0.7152 * srgb_linearize(c.g)
         + 0.0722 * srgb_linearize(c.b);
}

static double contrast_ratio(tr_rgba_t a, tr_rgba_t b) {
    double la = relative_luminance(a);
    double lb = relative_luminance(b);
    double hi = (la > lb) ? la : lb;
    double lo = (la > lb) ? lb : la;
    return (hi + 0.05) / (lo + 0.05);
}

static tr_rgba_t pick_wcag_button_fg(tr_rgba_t button_bg) {
    tr_rgba_t light_fg = rgba_make(1.0, 1.0, 1.0, 1.0);
    tr_rgba_t dark_fg = rgba_make(15.0 / 255.0, 17.0 / 255.0, 22.0 / 255.0, 1.0);
    return (contrast_ratio(button_bg, light_fg) >= contrast_ratio(button_bg, dark_fg))
        ? light_fg
        : dark_fg;
}

static void format_theme_display_name(const char *raw, char *out, size_t cap) {
    if (!raw || !raw[0]) {
        out[0] = '\0';
        return;
    }
    size_t j = 0;
    bool cap_next = true;
    for (size_t i = 0; raw[i] && j + 1 < cap; ++i) {
        char ch = raw[i];
        if (ch == '-' || ch == '_' || ch == ' ') {
            out[j++] = ' ';
            cap_next = true;
        } else {
            out[j++] = cap_next ? (char)toupper((unsigned char)ch) : ch;
            cap_next = false;
        }
    }
    out[j] = '\0';
}

static void build_palette(const tr_omarchy_theme_t *theme, tr_palette_t *p) {
    memset(p, 0, sizeof(*p));

    /* TailRemote refined dark fallback (#121316 bg, #1B1D22 surface, #F4F5F7 fg, #1D6CE0 accent, #22C55E emerald) */
    tr_rgba_t bg = rgba_make(0x12 / 255.0, 0x13 / 255.0, 0x16 / 255.0, 1.0);
    tr_rgba_t fg = rgba_make(0xF4 / 255.0, 0xF5 / 255.0, 0xF7 / 255.0, 1.0);
    tr_rgba_t accent = rgba_make(0x1D / 255.0, 0x6C / 255.0, 0xE0 / 255.0, 1.0);
    tr_rgba_t emerald = rgba_make(0x22 / 255.0, 0xC5 / 255.0, 0x5E / 255.0, 1.0);
    tr_rgba_t warning = rgba_make(0xF5 / 255.0, 0x9E / 255.0, 0x0B / 255.0, 1.0);
    tr_rgba_t destructive = rgba_make(0xEF / 255.0, 0x44 / 255.0, 0x44 / 255.0, 1.0);

    if (theme && theme->detected) {
        p->omarchy_detected = true;
        format_theme_display_name(theme->theme_name, p->theme_name, sizeof(p->theme_name));
        (void)parse_hex_color(theme->bg, &bg);
        (void)parse_hex_color(theme->fg, &fg);
        (void)parse_hex_color(theme->accent, &accent);
        tr_rgba_t c;
        if (theme->color2[0] && parse_hex_color(theme->color2, &c)) {
            if (contrast_ratio(c, bg) >= 2.8) emerald = c;
        }
        if (theme->color3[0] && parse_hex_color(theme->color3, &c)) {
            if (contrast_ratio(c, bg) >= 2.8) warning = c;
        }
        if (theme->color1[0] && parse_hex_color(theme->color1, &c)) {
            if (contrast_ratio(c, bg) >= 2.8) destructive = c;
        }
    }

    p->is_light = (relative_luminance(bg) > 0.42);
    p->bg = bg;
    p->fg = fg;
    /* WCAG AA secondary/muted hierarchy across dark themes including Matte Black & Rose Pine */
    p->fg_secondary = rgba_with_alpha(fg, p->is_light ? 0.68 : 0.72);
    p->fg_muted = rgba_with_alpha(fg, p->is_light ? 0.50 : 0.54);

    /* Subtle elevated surface: mix(bg, fg, 5.5%) on dark; crisp white-tinted card on light */
    if (p->is_light) {
        p->surface = rgba_mix(bg, rgba_make(1.0, 1.0, 1.0, 1.0), 0.72);
        p->surface_alt = rgba_mix(bg, fg, 0.032);
        p->seg_active = rgba_make(1.0, 1.0, 1.0, 1.0);
    } else {
        p->surface = rgba_mix(bg, fg, 0.055);
        p->surface_alt = rgba_mix(bg, fg, 0.028);
        p->seg_active = rgba_mix(bg, fg, 0.14);
    }
    p->seg_track = rgba_with_alpha(fg, p->is_light ? 0.06 : 0.07);
    p->hover = rgba_mix(bg, fg, 0.11);
    p->press = rgba_mix(bg, fg, 0.15);
    p->border = rgba_with_alpha(fg, p->is_light ? 0.12 : 0.10);
    p->border_strong = rgba_with_alpha(fg, p->is_light ? 0.22 : 0.20);
    p->divider = rgba_with_alpha(fg, p->is_light ? 0.10 : 0.08);

    p->accent = accent;
    p->accent_hover = rgba_mix(accent, p->is_light ? rgba_make(0, 0, 0, 1) : rgba_make(1, 1, 1, 1), 0.10);
    p->accent_press = rgba_mix(accent, rgba_make(0, 0, 0, 1), 0.14);
    p->accent_fg = pick_wcag_button_fg(accent);
    p->accent_bg = rgba_with_alpha(accent, p->is_light ? 0.12 : 0.16);
    p->accent_icon = (contrast_ratio(accent, p->surface) >= 3.0)
                         ? accent
                         : rgba_mix(accent, fg, 0.35);

    if (p->is_light) {
        p->btn_secondary = rgba_with_alpha(fg, 0.06);
        p->btn_secondary_hover = rgba_with_alpha(fg, 0.11);
        p->btn_secondary_press = rgba_with_alpha(fg, 0.15);
        p->btn_secondary_border = p->border;
        p->btn_secondary_fg = fg;
    } else if (!p->omarchy_detected) {
        p->btn_secondary = rgba_make(0x2B / 255.0, 0x2F / 255.0, 0x3A / 255.0, 1.0);
        p->btn_secondary_hover = rgba_make(0x36 / 255.0, 0x3B / 255.0, 0x48 / 255.0, 1.0);
        p->btn_secondary_press = rgba_make(0x23 / 255.0, 0x27 / 255.0, 0x30 / 255.0, 1.0);
        p->btn_secondary_border = rgba_make(0x43 / 255.0, 0x49 / 255.0, 0x58 / 255.0, 1.0);
        p->btn_secondary_fg = rgba_make(0xF0 / 255.0, 0xF2 / 255.0, 0xF7 / 255.0, 1.0);
    } else {
        p->btn_secondary = rgba_mix(p->surface, fg, 0.08);
        p->btn_secondary_hover = rgba_mix(p->surface, fg, 0.14);
        p->btn_secondary_press = rgba_mix(p->surface, fg, 0.05);
        p->btn_secondary_border = rgba_with_alpha(fg, 0.16);
        p->btn_secondary_fg = fg;
    }

    p->emerald = emerald;
    p->emerald_bg = rgba_with_alpha(emerald, p->is_light ? 0.13 : 0.15);
    p->emerald_border = rgba_with_alpha(emerald, p->is_light ? 0.26 : 0.28);
    p->emerald_fg = p->is_light ? rgba_mix(emerald, rgba_make(0, 0, 0, 1), 0.30) : emerald;

    p->warning = warning;
    p->warning_bg = rgba_with_alpha(warning, p->is_light ? 0.13 : 0.15);
    p->warning_border = rgba_with_alpha(warning, p->is_light ? 0.26 : 0.28);
    p->destructive = destructive;
    p->shadow = rgba_make(0.0, 0.0, 0.0, p->is_light ? 0.07 : 0.30);
}

/* ============================================================================
 * Utilities & Data Model
 * ============================================================================ */

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool is_valid_http_url(const char *url) {
    if (!url) return false;
    size_t prefix = 0;
    if (strncmp(url, "https://", 8) == 0) {
        prefix = 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        prefix = 7;
    } else {
        return false;
    }
    size_t len = strlen(url);
    if (len <= prefix || len >= 296) return false;
    for (size_t i = prefix; i < len; ++i) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20 || c >= 0x7F) return false;
        switch (c) {
        case '\'': case '"': case '`': case '$': case ';': case '|':
        case '&':  case '<': case '>': case '(': case ')': case '\\':
        case '{':  case '}':
            return false;
        default:
            break;
        }
    }
    return true;
}

static bool find_in_path(const char *exe) {
    if (!exe || !exe[0]) return false;
    if (strchr(exe, '/')) return access(exe, X_OK) == 0;
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) return false;
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0 && dlen + 1 + strlen(exe) + 1 < PATH_MAX) {
            char cand[PATH_MAX];
            memcpy(cand, p, dlen);
            cand[dlen] = '/';
            strcpy(cand + dlen + 1, exe);
            if (access(cand, X_OK) == 0) return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static void spawn_detached_env(char *const argv[], bool unset_display) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid < 0) _exit(1);
        if (gpid > 0) _exit(0);
        (void)setsid();
        if (unset_display) (void)unsetenv("DISPLAY");
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            (void)dup2(dn, STDIN_FILENO);
            (void)dup2(dn, STDOUT_FILENO);
            (void)dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 3 || max_fd > 4096) max_fd = 4096;
        for (int fd = 3; fd < (int)max_fd; ++fd) {
            (void)close(fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

static void launch_peer_url(const char *url) {
    if (!is_valid_http_url(url)) return;
    char url_buf[300];
    snprintf(url_buf, sizeof(url_buf), "%s", url);

    if (find_in_path("omarchy-launch-webapp")) {
        char *argv[] = { "omarchy-launch-webapp", url_buf, NULL };
        spawn_detached_env(argv, false);
        return;
    }

    static const char *const kBrowsers[] = {
        "google-chrome-stable",
        "google-chrome",
        "chromium",
        "brave",
    };
    char app_arg[320];
    snprintf(app_arg, sizeof(app_arg), "--app=%s", url_buf);
    for (size_t i = 0; i < sizeof(kBrowsers) / sizeof(kBrowsers[0]); ++i) {
        if (find_in_path(kBrowsers[i])) {
            char *argv[] = { (char *)kBrowsers[i], app_arg, NULL };
            spawn_detached_env(argv, false);
            return;
        }
    }

    char *argv[] = { "xdg-open", url_buf, NULL };
    spawn_detached_env(argv, getenv("WAYLAND_DISPLAY") != NULL);
}

typedef enum {
    TR_TAB_TAILSCALE = 0,
    TR_TAB_DIRECT = 1,
} tr_share_tab_t;

#define TR_PEER_MAX_WOL_LANS 4

typedef struct {
    char mac[18];
    char broadcast[16];
} tr_peer_wol_lan_t;

typedef struct {
    char id[128];
    char hostname[128];
    char dns[256];
    char ipv4[64];
    char ipv6[64];
    char url[300];
    char relay[64];
    tr_peer_wol_lan_t wol_lans[TR_PEER_MAX_WOL_LANS];
    size_t wol_lan_count;
    bool online;
    bool viewing;
    bool incoming;
    bool is_relayed;
    bool can_wake;
    bool is_desktop;
    int latency_ms; /* < 0 if unknown */
    int probe_misses;
    int64_t last_seen_epoch;

    /* Transient UI states matching macOS / Windows Hub */
    int64_t connecting_until_ms;
    int64_t waking_until_ms;
    int64_t copied_until_ms;
    char pending_wake_feedback[96];
    bool pending_wake_is_err;
    char wake_feedback[96];
    bool wake_feedback_is_err;
    int64_t wake_feedback_until_ms;
} tr_panel_peer_t;

typedef struct {
    char hostname[128];
    char url[300];
    char version[64];
    char network_error[192];
    bool host_running;
    uint16_t host_port;
    int active_sessions;
    int display_count;
    bool launch_at_login;

    /* Share tab & Direct Network (LAN / VPN) */
    tr_share_tab_t share_tab;
    bool direct_enabled;
    uint16_t direct_port;
    char direct_token[64];
    char direct_addrs[8][64];
    size_t direct_addr_count;
    size_t direct_addr_index;
    char direct_url[300];
    uint8_t direct_qr_buf[MINIQR_BUF_LEN];
    bool direct_qr_valid;
    char direct_qr_url[300];
    int64_t direct_copied_until_ms;
    char direct_error[128];

    /* Cached AI CLI detection for One-Click Fix with AI */
    bool has_ai_cli;
    char ai_cli_name[32];

    tr_panel_peer_t peers[TR_TS_MAX_PEERS];
    size_t peer_count;
    bool peers_scanning;
    char incoming_ips[16][64];
    size_t incoming_ip_count;

    uint8_t qr_buf[MINIQR_BUF_LEN];
    bool qr_valid;
    char qr_url[300];

    int64_t copied_until_ms;
    char toast_text[128];
    int64_t toast_until_ms;
} tr_panel_state_t;

static void update_qr_cache(tr_panel_state_t *st) {
    if (!st->url[0]) {
        st->qr_valid = false;
        st->qr_url[0] = '\0';
        return;
    }
    if (st->qr_valid && strcmp(st->qr_url, st->url) == 0) {
        return;
    }
    size_t len = strlen(st->url);
    st->qr_valid = miniqr_encode((const uint8_t *)st->url, len, st->qr_buf);
    if (st->qr_valid) {
        snprintf(st->qr_url, sizeof(st->qr_url), "%s", st->url);
    } else {
        st->qr_url[0] = '\0';
    }
}

static void update_direct_url_and_qr(tr_panel_state_t *st) {
    if (st->direct_port == 0) st->direct_port = 7444;

    if (!st->direct_enabled || !st->direct_token[0] || st->direct_addr_count == 0) {
        st->direct_url[0] = '\0';
        st->direct_qr_valid = false;
        st->direct_qr_url[0] = '\0';
        return;
    }
    if (st->direct_addr_index >= st->direct_addr_count) {
        st->direct_addr_index = 0;
    }
    snprintf(st->direct_url, sizeof(st->direct_url), "http://%s:%u/?token=%s",
             st->direct_addrs[st->direct_addr_index], (unsigned)st->direct_port, st->direct_token);

    if (st->direct_qr_valid && strcmp(st->direct_qr_url, st->direct_url) == 0) {
        return;
    }
    size_t len = strlen(st->direct_url);
    st->direct_qr_valid = miniqr_encode((const uint8_t *)st->direct_url, len, st->direct_qr_buf);
    if (st->direct_qr_valid) {
        snprintf(st->direct_qr_url, sizeof(st->direct_qr_url), "%s", st->direct_url);
    } else {
        st->direct_qr_url[0] = '\0';
    }
}

static bool autostart_desktop_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        int n = snprintf(out, cap, "%s/autostart/tailremote.desktop", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/autostart/tailremote.desktop", home);
    return n > 0 && (size_t)n < cap;
}

static bool autostart_is_enabled(void) {
    char path[PATH_MAX];
    if (!autostart_desktop_path(path, sizeof(path))) return false;
    struct stat sb;
    return stat(path, &sb) == 0 && S_ISREG(sb.st_mode);
}

static bool autostart_set_enabled(bool enable) {
    char path[PATH_MAX];
    if (!autostart_desktop_path(path, sizeof(path))) return false;
    if (!enable) {
        return unlink(path) == 0 || errno == ENOENT;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        (void)mkdir(dir, 0755);
    }
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    fprintf(fp,
            "[Desktop Entry]\n"
            "Type=Application\n"
            "Name=TailRemote\n"
            "Exec=tailremote up\n"
            "X-GNOME-Autostart-enabled=true\n");
    fclose(fp);
    return true;
}

static void sync_peer_incoming_flags(tr_panel_state_t *st) {
    if (!st) return;
    for (size_t i = 0; i < st->peer_count; ++i) {
        tr_panel_peer_t *peer = &st->peers[i];
        peer->incoming = false;
        for (size_t j = 0; j < st->incoming_ip_count; ++j) {
            const char *ip = st->incoming_ips[j];
            if (!ip[0]) continue;
            if ((peer->ipv4[0] && strcmp(peer->ipv4, ip) == 0) ||
                (peer->ipv6[0] && strcmp(peer->ipv6, ip) == 0)) {
                peer->incoming = true;
                break;
            }
        }
    }
}

/* Lightweight loopback HTTP GET to 127.0.0.1:<port>/api/status with short timeout */
static bool fetch_local_status_port(uint16_t port, tr_panel_state_t *st) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    if (poll(&pfd, 1, 250) <= 0) {
        close(fd);
        return false;
    }
    int so_err = 0;
    socklen_t so_len = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
        close(fd);
        return false;
    }

    char req[256];
    int rlen = snprintf(req, sizeof(req),
                        "GET /api/status HTTP/1.1\r\n"
                        "Host: 127.0.0.1:%u\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned)port);
    if (rlen <= 0 || send(fd, req, (size_t)rlen, MSG_NOSIGNAL) != rlen) {
        close(fd);
        return false;
    }

    char buf[32768];
    size_t total = 0;
    int64_t deadline = monotonic_ms() + 350;
    while (total + 1 < sizeof(buf)) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) break;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, (int)rem);
        if (pr <= 0) break;
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';

    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) return false;
    body += 4;
    size_t blen = total - (size_t)(body - buf);
    if (blen == 0) return false;

    tr_jv_t *root = tr_json_parse(body, blen);
    if (!root || !tr_jv_is_obj(root)) {
        tr_json_free(root);
        return false;
    }

    st->host_running = true;
    st->host_port = port;
    const char *name = tr_jv_str(tr_jv_get(root, "name"), NULL);
    if (name && name[0]) snprintf(st->hostname, sizeof(st->hostname), "%s", name);

    const char *url = tr_jv_str(tr_jv_get(root, "url"), NULL);
    if (url && url[0]) snprintf(st->url, sizeof(st->url), "%s", url);

    const char *nerr = tr_jv_str(tr_jv_get(root, "networkError"), NULL);
    snprintf(st->network_error, sizeof(st->network_error), "%s", nerr ? nerr : "");

    st->active_sessions = (int)tr_jv_i64(tr_jv_get(root, "connections"), 0);
    st->incoming_ip_count = 0;
    const tr_jv_t *sessions = tr_jv_get(root, "sessions");
    if (tr_jv_is_arr(sessions)) {
        size_t sn = tr_jv_len(sessions);
        for (size_t si = 0; si < sn && st->incoming_ip_count < 16; ++si) {
            const tr_jv_t *item = tr_jv_at(sessions, si);
            if (!tr_jv_is_obj(item)) continue;
            const char *cip = tr_jv_str(tr_jv_get(item, "clientIp"), NULL);
            if (!cip || !cip[0]) cip = tr_jv_str(tr_jv_get(item, "owner"), NULL);
            if (cip && cip[0]) {
                snprintf(st->incoming_ips[st->incoming_ip_count++],
                         sizeof(st->incoming_ips[0]), "%s", cip);
            }
        }
    }
    sync_peer_incoming_flags(st);

    const tr_jv_t *dn = tr_jv_get(root, "direct");
    if (tr_jv_is_obj(dn)) {
        st->direct_enabled = tr_jv_bool(tr_jv_get(dn, "enabled"), false);
        int64_t dp = tr_jv_i64(tr_jv_get(dn, "port"), 7444);
        if (dp > 0 && dp <= 65535) st->direct_port = (uint16_t)dp;
        const char *dtok = tr_jv_str(tr_jv_get(dn, "token"), NULL);
        if (dtok) snprintf(st->direct_token, sizeof(st->direct_token), "%s", dtok);
        const char *derr = tr_jv_str(tr_jv_get(dn, "error"), NULL);
        snprintf(st->direct_error, sizeof(st->direct_error), "%s", derr ? derr : "");
    }

    const tr_jv_t *upd = tr_jv_get(root, "update");
    const char *ver = tr_jv_str(tr_jv_get(upd, "current"), NULL);
    if (ver && ver[0]) snprintf(st->version, sizeof(st->version), "%s", ver);

    const tr_jv_t *disps = tr_jv_get(root, "displays");
    if (tr_jv_is_arr(disps)) {
        st->display_count = (int)tr_jv_len(disps);
    }

    tr_json_free(root);
    return true;
}

static bool is_desktop_os(const char *os) {
    if (!os || !os[0]) return true;
    if (strcasecmp(os, "ios") == 0 || strcasecmp(os, "android") == 0) {
        return false;
    }
    return strcasecmp(os, "macos") == 0 ||
           strcasecmp(os, "windows") == 0 ||
           strcasecmp(os, "linux") == 0;
}

typedef struct {
    char id[128];
    char dns[256];
    char name[128];
    tr_peer_wol_lan_t lans[TR_PEER_MAX_WOL_LANS];
    size_t lan_count;
    bool is_desktop;
} tr_wol_cache_entry_t;

static bool wol_cache_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        int n = snprintf(out, cap, "%s/tailremote/peer-wol-cache.json", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/tailremote/peer-wol-cache.json", home);
    return n > 0 && (size_t)n < cap;
}

static size_t wol_cache_load(tr_wol_cache_entry_t *out, size_t cap) {
    char path[PATH_MAX];
    if (!wol_cache_path(path, sizeof(path))) return 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    enum { WOL_CACHE_MAX_BYTES = 131072 };
    char *buf = (char *)malloc(WOL_CACHE_MAX_BYTES);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    size_t n = fread(buf, 1, WOL_CACHE_MAX_BYTES - 1, fp);
    fclose(fp);
    if (n == 0) {
        free(buf);
        return 0;
    }
    buf[n] = '\0';

    tr_jv_t *root = tr_json_parse(buf, n);
    free(buf);
    if (!tr_jv_is_arr(root)) {
        tr_json_free(root);
        return 0;
    }
    size_t count = 0;
    size_t total = tr_jv_len(root);
    for (size_t i = 0; i < total && count < cap; ++i) {
        const tr_jv_t *it = tr_jv_at(root, i);
        if (!tr_jv_is_obj(it)) continue;
        tr_wol_cache_entry_t entry;
        memset(&entry, 0, sizeof(entry));
        snprintf(entry.id, sizeof(entry.id), "%s", tr_jv_str(tr_jv_get(it, "id"), ""));
        snprintf(entry.dns, sizeof(entry.dns), "%s", tr_jv_str(tr_jv_get(it, "dns"), ""));
        snprintf(entry.name, sizeof(entry.name), "%s", tr_jv_str(tr_jv_get(it, "name"), ""));
        const char *dt = tr_jv_str(tr_jv_get(it, "deviceType"), "desktop");
        entry.is_desktop = (strcasecmp(dt, "laptop") != 0);

        const tr_jv_t *lan_arr = tr_jv_get(it, "lan");
        if (tr_jv_is_arr(lan_arr)) {
            size_t ln = tr_jv_len(lan_arr);
            for (size_t j = 0; j < ln && entry.lan_count < TR_PEER_MAX_WOL_LANS; ++j) {
                const tr_jv_t *li = tr_jv_at(lan_arr, j);
                if (!tr_jv_is_obj(li)) continue;
                const char *mac = tr_jv_str(tr_jv_get(li, "mac"), "");
                if (!mac[0]) continue;
                tr_peer_wol_lan_t *dst_l = &entry.lans[entry.lan_count++];
                snprintf(dst_l->mac, sizeof(dst_l->mac), "%s", mac);
                snprintf(dst_l->broadcast, sizeof(dst_l->broadcast), "%s",
                         tr_jv_str(tr_jv_get(li, "broadcast"), ""));
            }
        }
        if (entry.lan_count == 0) {
            const char *mac = tr_jv_str(tr_jv_get(it, "mac"), "");
            if (mac[0]) {
                snprintf(entry.lans[0].mac, sizeof(entry.lans[0].mac), "%s", mac);
                snprintf(entry.lans[0].broadcast, sizeof(entry.lans[0].broadcast), "%s",
                         tr_jv_str(tr_jv_get(it, "broadcast"), ""));
                entry.lan_count = 1;
            }
        }
        if (entry.lan_count == 0) continue;
        out[count++] = entry;
    }
    tr_json_free(root);
    return count;
}

static void wol_cache_save(const tr_wol_cache_entry_t *entries, size_t count) {
    char path[PATH_MAX];
    if (!wol_cache_path(path, sizeof(path))) return;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        (void)mkdir(dir, 0755);
    }

    tr_jb_t jb;
    tr_jb_init(&jb, 1024);
    tr_jb_arr_begin(&jb);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].lan_count == 0) continue;
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "id", entries[i].id);
        tr_jb_kv_str(&jb, "dns", entries[i].dns);
        tr_jb_kv_str(&jb, "name", entries[i].name);
        tr_jb_kv_arr_begin(&jb, "lan");
        for (size_t j = 0; j < entries[i].lan_count && j < TR_PEER_MAX_WOL_LANS; ++j) {
            if (!entries[i].lans[j].mac[0]) continue;
            tr_jb_obj_begin(&jb);
            tr_jb_kv_str(&jb, "mac", entries[i].lans[j].mac);
            tr_jb_kv_str(&jb, "broadcast", entries[i].lans[j].broadcast);
            tr_jb_obj_end(&jb);
        }
        tr_jb_arr_end(&jb);
        tr_jb_kv_str(&jb, "deviceType", entries[i].is_desktop ? "desktop" : "laptop");
        tr_jb_obj_end(&jb);
    }
    tr_jb_arr_end(&jb);

    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    if (!json) return;

    char tmp[PATH_MAX];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (tn > 0 && (size_t)tn < sizeof(tmp)) {
        FILE *fp = fopen(tmp, "wb");
        if (fp) {
            bool ok = (fwrite(json, 1, jlen, fp) == jlen);
            if (fclose(fp) == 0 && ok) {
                (void)rename(tmp, path);
            } else {
                (void)unlink(tmp);
            }
        }
    }
    free(json);
}

static const tr_wol_cache_entry_t *wol_cache_find(const tr_wol_cache_entry_t *entries, size_t count,
                                                  const char *id, const char *dns) {
    for (size_t i = 0; i < count; ++i) {
        if (id && id[0] && entries[i].id[0] && strcmp(entries[i].id, id) == 0) return &entries[i];
        if (dns && dns[0] && entries[i].dns[0] && strcmp(entries[i].dns, dns) == 0) return &entries[i];
    }
    return NULL;
}

static void wol_cache_upsert(tr_wol_cache_entry_t *entries, size_t *count, size_t cap,
                             const tr_wol_cache_entry_t *item) {
    if (item->lan_count == 0) return;
    for (size_t i = 0; i < *count; ++i) {
        bool match = (item->id[0] && entries[i].id[0] && strcmp(entries[i].id, item->id) == 0) ||
                     (item->dns[0] && entries[i].dns[0] && strcmp(entries[i].dns, item->dns) == 0);
        if (match) {
            entries[i] = *item;
            return;
        }
    }
    if (*count < cap) {
        entries[(*count)++] = *item;
    }
}

static int compare_panel_peers(const void *va, const void *vb) {
    const tr_panel_peer_t *a = (const tr_panel_peer_t *)va;
    const tr_panel_peer_t *b = (const tr_panel_peer_t *)vb;
    if (a->online != b->online) return a->online ? -1 : 1;
    if (a->online) {
        if (a->is_relayed != b->is_relayed) return a->is_relayed ? 1 : -1;
        bool a_lat = (a->latency_ms >= 0);
        bool b_lat = (b->latency_ms >= 0);
        if (a_lat != b_lat) return a_lat ? -1 : 1;
        if (a_lat && a->latency_ms != b->latency_ms) {
            return (a->latency_ms < b->latency_ms) ? -1 : 1;
        }
    }
    return strcasecmp(a->hostname, b->hostname);
}

typedef struct {
    tr_ts_peer_t ts_peer;
    char probe_url[340];
    char body[8192];
    size_t body_len;
    int64_t start_ms;
    int latency_ms;
    long http_code;
    void *easy;
    bool done;
    bool ok;
} tr_probe_job_t;

static size_t probe_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    tr_probe_job_t *job = (tr_probe_job_t *)userdata;
    size_t total = size * nmemb;
    if (!job || total == 0) return total;
    size_t avail = sizeof(job->body) - 1 - job->body_len;
    size_t copy = (total < avail) ? total : avail;
    if (copy > 0) {
        memcpy(job->body + job->body_len, ptr, copy);
        job->body_len += copy;
        job->body[job->body_len] = '\0';
    }
    return total;
}

static bool probe_start_handle(const tr_curl_t *curl, void *multi, tr_probe_job_t *job) {
    void *easy = curl->easy_init();
    if (!easy) return false;
    job->easy = easy;
    job->start_ms = monotonic_ms();
    (void)curl->easy_setopt(easy, TR_CURLOPT_URL, job->probe_url);
    (void)curl->easy_setopt(easy, TR_CURLOPT_WRITEFUNCTION, probe_write_cb);
    (void)curl->easy_setopt(easy, TR_CURLOPT_WRITEDATA, job);
    (void)curl->easy_setopt(easy, TR_CURLOPT_PRIVATE, job);
    (void)curl->easy_setopt(easy, TR_CURLOPT_NOSIGNAL, 1L);
    (void)curl->easy_setopt(easy, TR_CURLOPT_TIMEOUT_MS, 2200L);
    (void)curl->easy_setopt(easy, TR_CURLOPT_CONNECTTIMEOUT_MS, 1500L);
    (void)curl->easy_setopt(easy, TR_CURLOPT_PROXY, "");
    if (curl->multi_add_handle(multi, easy) != 0) {
        curl->easy_cleanup(easy);
        job->easy = NULL;
        return false;
    }
    return true;
}

static size_t probe_peers_discover(const tr_curl_t *curl, atomic_bool *stop_flag,
                                   tr_panel_peer_t *out_peers, size_t max_peers) {
    if (!out_peers || max_peers == 0) return 0;

    tr_ts_status_t ts;
    if (tr_tailscale_query(&ts, TR_TS_DEFAULT_HTTPS_PORT) != 0) {
        return 0;
    }

    tr_wol_cache_entry_t wol_cache[TR_TS_MAX_PEERS];
    size_t wol_count = wol_cache_load(wol_cache, TR_TS_MAX_PEERS);
    bool wol_dirty = false;

    tr_probe_job_t jobs[TR_TS_MAX_PEERS];
    size_t job_count = 0;

    for (size_t i = 0; i < ts.peer_count && job_count < TR_TS_MAX_PEERS; ++i) {
        const tr_ts_peer_t *tp = &ts.peers[i];
        if (!is_desktop_os(tp->os)) continue;
        if (!tp->online) continue;
        const char *host = tp->dns[0] ? tp->dns : tp->ipv4;
        if (!host[0]) continue;

        tr_probe_job_t *j = &jobs[job_count++];
        memset(j, 0, sizeof(*j));
        j->ts_peer = *tp;
        j->latency_ms = -1;
        snprintf(j->probe_url, sizeof(j->probe_url), "https://%s:%u/api/device",
                 host, (unsigned)TR_TS_DEFAULT_HTTPS_PORT);
    }

    if (curl && curl->loaded && job_count > 0 && (!stop_flag || !atomic_load(stop_flag))) {
        void *multi = curl->multi_init();
        if (multi) {
            enum { kMaxConcurrentProbes = 16 };
            (void)curl->multi_setopt(multi, TR_CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)kMaxConcurrentProbes);

            size_t next_job = 0;
            size_t in_flight = 0;
            while (next_job < job_count && in_flight < kMaxConcurrentProbes) {
                if (probe_start_handle(curl, multi, &jobs[next_job++])) {
                    in_flight++;
                }
            }

            while (in_flight > 0) {
                if (stop_flag && atomic_load(stop_flag)) break;
                int still_running = 0;
                (void)curl->multi_perform(multi, &still_running);

                int msgs = 0;
                tr_curl_msg_t *m = NULL;
                bool refilled = false;
                while ((m = curl->multi_info_read(multi, &msgs)) != NULL) {
                    if (m->msg == TR_CURLMSG_DONE) {
                        tr_probe_job_t *j = NULL;
                        (void)curl->easy_getinfo(m->easy_handle, TR_CURLINFO_PRIVATE, &j);
                        if (j) {
                            j->done = true;
                            j->ok = (m->data.result == 0);
                            (void)curl->easy_getinfo(m->easy_handle, TR_CURLINFO_RESPONSE_CODE, &j->http_code);
                            double ns_s = 0.0;
                            double conn_s = 0.0;
                            int64_t rtt_ms = 0;
                            if (curl->easy_getinfo(m->easy_handle, TR_CURLINFO_NAMELOOKUP_TIME, &ns_s) == 0 &&
                                curl->easy_getinfo(m->easy_handle, TR_CURLINFO_CONNECT_TIME, &conn_s) == 0 &&
                                conn_s > ns_s) {
                                rtt_ms = (int64_t)((conn_s - ns_s) * 1000.0 + 0.5);
                            } else {
                                rtt_ms = monotonic_ms() - j->start_ms;
                            }
                            if (rtt_ms < 1) rtt_ms = 1;
                            j->latency_ms = (int)rtt_ms;
                            (void)curl->multi_remove_handle(multi, j->easy);
                            curl->easy_cleanup(j->easy);
                            j->easy = NULL;
                            if (in_flight > 0) in_flight--;
                        }
                    }
                }

                while ((!stop_flag || !atomic_load(stop_flag)) &&
                       next_job < job_count && in_flight < kMaxConcurrentProbes) {
                    if (probe_start_handle(curl, multi, &jobs[next_job++])) {
                        in_flight++;
                        refilled = true;
                    }
                }
                if (refilled) continue;

                if (in_flight > 0) {
                    (void)curl->multi_poll(multi, NULL, 0, 50, NULL);
                }
            }

            for (size_t i = 0; i < job_count; ++i) {
                if (jobs[i].easy) {
                    (void)curl->multi_remove_handle(multi, jobs[i].easy);
                    curl->easy_cleanup(jobs[i].easy);
                    jobs[i].easy = NULL;
                }
            }
            (void)curl->multi_cleanup(multi);
        }
    }

    if (stop_flag && atomic_load(stop_flag)) return 0;

    size_t out_count = 0;
    bool any_online = false;

    for (size_t i = 0; i < job_count && out_count < max_peers; ++i) {
        tr_probe_job_t *j = &jobs[i];
        if (!j->ok || j->http_code != 200 || j->body_len == 0) continue;

        tr_jv_t *root = tr_json_parse(j->body, j->body_len);
        if (!tr_jv_is_obj(root)) {
            tr_json_free(root);
            continue;
        }
        const char *svc = tr_jv_str(tr_jv_get(root, "service"), "");
        if (strcmp(svc, "tailremote") != 0) {
            tr_json_free(root);
            continue;
        }

        const char *name = tr_jv_str(tr_jv_get(root, "name"), "");
        const char *dev_type = tr_jv_str(tr_jv_get(root, "deviceType"), "desktop");
        bool viewing = tr_jv_bool(tr_jv_get(root, "viewing"), false);

        tr_panel_peer_t *dst = &out_peers[out_count++];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->id, sizeof(dst->id), "%s", j->ts_peer.id);
        snprintf(dst->hostname, sizeof(dst->hostname), "%s",
                 name[0] ? name : (j->ts_peer.hostname[0] ? j->ts_peer.hostname : j->ts_peer.dns));
        snprintf(dst->dns, sizeof(dst->dns), "%s", j->ts_peer.dns);
        snprintf(dst->ipv4, sizeof(dst->ipv4), "%s", j->ts_peer.ipv4);
        snprintf(dst->ipv6, sizeof(dst->ipv6), "%s", j->ts_peer.ipv6);
        if (j->ts_peer.dns[0]) {
            snprintf(dst->url, sizeof(dst->url), "https://%s:%u",
                     j->ts_peer.dns, (unsigned)TR_TS_DEFAULT_HTTPS_PORT);
        } else if (j->ts_peer.ipv4[0]) {
            snprintf(dst->url, sizeof(dst->url), "https://%s:%u",
                     j->ts_peer.ipv4, (unsigned)TR_TS_DEFAULT_HTTPS_PORT);
        }
        snprintf(dst->relay, sizeof(dst->relay), "%s", j->ts_peer.relay);
        dst->online = true;
        dst->viewing = viewing;
        dst->is_relayed = (j->ts_peer.cur_addr[0] == '\0' && j->ts_peer.relay[0] != '\0');
        dst->is_desktop = (strcasecmp(dev_type, "laptop") != 0);
        dst->latency_ms = j->latency_ms;
        dst->last_seen_epoch = j->ts_peer.last_seen_epoch;
        any_online = true;

        const tr_jv_t *lan = tr_jv_get(root, "lan");
        if (tr_jv_is_arr(lan) && tr_jv_len(lan) > 0) {
            tr_wol_cache_entry_t entry;
            memset(&entry, 0, sizeof(entry));
            snprintf(entry.id, sizeof(entry.id), "%s", dst->id);
            snprintf(entry.dns, sizeof(entry.dns), "%s", dst->dns);
            snprintf(entry.name, sizeof(entry.name), "%s", dst->hostname);
            entry.is_desktop = dst->is_desktop;
            size_t ln = tr_jv_len(lan);
            for (size_t li = 0; li < ln && entry.lan_count < TR_PEER_MAX_WOL_LANS; ++li) {
                const tr_jv_t *item = tr_jv_at(lan, li);
                if (!tr_jv_is_obj(item)) continue;
                const char *mac = tr_jv_str(tr_jv_get(item, "mac"), "");
                if (!mac[0]) continue;
                tr_peer_wol_lan_t *wl = &entry.lans[entry.lan_count++];
                snprintf(wl->mac, sizeof(wl->mac), "%s", mac);
                snprintf(wl->broadcast, sizeof(wl->broadcast), "%s",
                         tr_jv_str(tr_jv_get(item, "broadcast"), ""));
            }
            if (entry.lan_count > 0) {
                wol_cache_upsert(wol_cache, &wol_count, TR_TS_MAX_PEERS, &entry);
                wol_dirty = true;
            }
        }
        tr_json_free(root);
    }

    if (wol_dirty) {
        wol_cache_save(wol_cache, wol_count);
    }

    /* Refresh Tailscale peer relay/address status after probing. */
    if (any_online && (!stop_flag || !atomic_load(stop_flag))) {
        tr_ts_status_t fresh;
        if (tr_tailscale_query(&fresh, TR_TS_DEFAULT_HTTPS_PORT) == 0) {
            for (size_t i = 0; i < out_count; ++i) {
                for (size_t k = 0; k < fresh.peer_count; ++k) {
                    const tr_ts_peer_t *fp = &fresh.peers[k];
                    bool match = (out_peers[i].id[0] && fp->id[0] && strcmp(out_peers[i].id, fp->id) == 0) ||
                                 (out_peers[i].dns[0] && fp->dns[0] && strcmp(out_peers[i].dns, fp->dns) == 0);
                    if (match) {
                        snprintf(out_peers[i].relay, sizeof(out_peers[i].relay), "%s", fp->relay);
                        out_peers[i].is_relayed = (fp->cur_addr[0] == '\0' && fp->relay[0] != '\0');
                        break;
                    }
                }
            }
        }
    }

    /* Include offline desktop peers only if we have saved WoL/MAC metadata */
    for (size_t i = 0; i < ts.peer_count && out_count < max_peers; ++i) {
        const tr_ts_peer_t *tp = &ts.peers[i];
        if (!is_desktop_os(tp->os) || tp->online) continue;
        const tr_wol_cache_entry_t *cached = wol_cache_find(wol_cache, wol_count, tp->id, tp->dns);
        if (!cached) continue;

        tr_panel_peer_t *dst = &out_peers[out_count++];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->id, sizeof(dst->id), "%s", tp->id);
        snprintf(dst->hostname, sizeof(dst->hostname), "%s",
                 cached->name[0] ? cached->name : (tp->hostname[0] ? tp->hostname : tp->dns));
        snprintf(dst->dns, sizeof(dst->dns), "%s", tp->dns);
        snprintf(dst->ipv4, sizeof(dst->ipv4), "%s", tp->ipv4);
        snprintf(dst->ipv6, sizeof(dst->ipv6), "%s", tp->ipv6);
        if (tp->dns[0]) {
            snprintf(dst->url, sizeof(dst->url), "https://%s:%u",
                     tp->dns, (unsigned)TR_TS_DEFAULT_HTTPS_PORT);
        } else if (tp->ipv4[0]) {
            snprintf(dst->url, sizeof(dst->url), "https://%s:%u",
                     tp->ipv4, (unsigned)TR_TS_DEFAULT_HTTPS_PORT);
        }
        dst->online = false;
        dst->wol_lan_count = (cached->lan_count <= TR_PEER_MAX_WOL_LANS) ? cached->lan_count : TR_PEER_MAX_WOL_LANS;
        for (size_t li = 0; li < dst->wol_lan_count; ++li) {
            dst->wol_lans[li] = cached->lans[li];
        }
        dst->can_wake = (dst->wol_lan_count > 0);
        dst->is_desktop = cached->is_desktop;
        dst->latency_ms = -1;
        dst->last_seen_epoch = tp->last_seen_epoch;
    }

    if (out_count > 1) {
        qsort(out_peers, out_count, sizeof(tr_panel_peer_t), compare_panel_peers);
    }
    return out_count;
}

static void merge_probed_peers(tr_panel_state_t *st, const tr_panel_peer_t *fresh, size_t fresh_count) {
    tr_panel_peer_t prev[TR_TS_MAX_PEERS];
    size_t prev_count = st->peer_count;
    if (prev_count > TR_TS_MAX_PEERS) prev_count = TR_TS_MAX_PEERS;
    if (prev_count > 0) {
        memcpy(prev, st->peers, prev_count * sizeof(tr_panel_peer_t));
    }

    if (fresh_count > TR_TS_MAX_PEERS) fresh_count = TR_TS_MAX_PEERS;
    bool matched_prev[TR_TS_MAX_PEERS];
    memset(matched_prev, 0, sizeof(matched_prev));
    st->peer_count = fresh_count;
    for (size_t i = 0; i < fresh_count; ++i) {
        st->peers[i] = fresh[i];
        tr_panel_peer_t *dst = &st->peers[i];
        dst->probe_misses = 0;
        for (size_t k = 0; k < prev_count; ++k) {
            bool match = (dst->id[0] && prev[k].id[0] && strcmp(dst->id, prev[k].id) == 0) ||
                         (dst->dns[0] && strcmp(dst->dns, prev[k].dns) == 0) ||
                         (!dst->dns[0] && strcmp(dst->hostname, prev[k].hostname) == 0);
            if (match) {
                matched_prev[k] = true;
                dst->connecting_until_ms = prev[k].connecting_until_ms;
                dst->waking_until_ms = prev[k].waking_until_ms;
                dst->copied_until_ms = prev[k].copied_until_ms;
                dst->pending_wake_is_err = prev[k].pending_wake_is_err;
                snprintf(dst->pending_wake_feedback, sizeof(dst->pending_wake_feedback), "%s",
                         prev[k].pending_wake_feedback);
                dst->wake_feedback_is_err = prev[k].wake_feedback_is_err;
                dst->wake_feedback_until_ms = prev[k].wake_feedback_until_ms;
                snprintf(dst->wake_feedback, sizeof(dst->wake_feedback), "%s", prev[k].wake_feedback);
                break;
            }
        }
    }

    bool kept_any = false;
    for (size_t k = 0; k < prev_count && st->peer_count < TR_TS_MAX_PEERS; ++k) {
        if (!matched_prev[k] && prev[k].online && prev[k].probe_misses < 1) {
            tr_panel_peer_t kept = prev[k];
            kept.probe_misses++;
            st->peers[st->peer_count++] = kept;
            kept_any = true;
        }
    }
    if (kept_any && st->peer_count > 1) {
        qsort(st->peers, st->peer_count, sizeof(tr_panel_peer_t), compare_panel_peers);
    }
    sync_peer_incoming_flags(st);
}

static void populate_mock_peers(tr_panel_state_t *st) {
    st->peer_count = 3;
    memset(st->peers, 0, 3 * sizeof(tr_panel_peer_t));

    snprintf(st->peers[0].hostname, sizeof(st->peers[0].hostname), "macbook-pro");
    snprintf(st->peers[0].dns, sizeof(st->peers[0].dns), "macbook-pro.tail9a2f.ts.net");
    snprintf(st->peers[0].url, sizeof(st->peers[0].url), "https://macbook-pro.tail9a2f.ts.net:7443");
    st->peers[0].online = true;
    st->peers[0].is_relayed = false;
    st->peers[0].latency_ms = 11;

    snprintf(st->peers[1].hostname, sizeof(st->peers[1].hostname), "studio-desktop");
    snprintf(st->peers[1].dns, sizeof(st->peers[1].dns), "studio-desktop.tail9a2f.ts.net");
    snprintf(st->peers[1].url, sizeof(st->peers[1].url), "https://studio-desktop.tail9a2f.ts.net:7443");
    snprintf(st->peers[1].relay, sizeof(st->peers[1].relay), "sjc");
    st->peers[1].online = true;
    st->peers[1].is_relayed = true;
    st->peers[1].is_desktop = true;
    st->peers[1].latency_ms = 42;

    snprintf(st->peers[2].hostname, sizeof(st->peers[2].hostname), "thinkpad-x1");
    snprintf(st->peers[2].dns, sizeof(st->peers[2].dns), "thinkpad-x1.tail9a2f.ts.net");
    snprintf(st->peers[2].url, sizeof(st->peers[2].url), "https://thinkpad-x1.tail9a2f.ts.net:7443");
    st->peers[2].online = false;
    st->peers[2].can_wake = true;
    st->peers[2].latency_ms = -1;
    st->peers[2].last_seen_epoch = (int64_t)time(NULL) - 7200;
}

static void refresh_live_state(tr_panel_state_t *st, uint16_t host_port, bool fuzz_mode) {
    if (!st->version[0]) {
        snprintf(st->version, sizeof(st->version), "%s", TAILREMOTE_VERSION);
    }
    if (st->direct_port == 0) {
        st->direct_port = 7444;
    }

    st->launch_at_login = autostart_is_enabled();

    st->host_running = false;
    uint16_t p1 = host_port ? host_port : 7442;
    if (!fetch_local_status_port(p1, st) && p1 != TR_TS_DEFAULT_HTTPS_PORT) {
        (void)fetch_local_status_port(TR_TS_DEFAULT_HTTPS_PORT, st);
    }

    /* Refresh displays directly if host HTTP wasn't reachable */
    if (!st->host_running) {
        st->network_error[0] = '\0';
        tr_display_t disps[16];
        int n = tr_capture_list_displays(disps, 16);
        st->display_count = (n > 0) ? n : 0;
    }

    /* Collect local non-loopback IPv4 interfaces for Direct Network (LAN / VPN) */
    st->direct_addr_count = tr_tailscale_local_ipv4s(st->direct_addrs, 8);
    if (st->direct_addr_index >= st->direct_addr_count) {
        st->direct_addr_index = 0;
    }

    if (fuzz_mode) {
        if (st->peer_count == 0) populate_mock_peers(st);
    } else {
        /* Query live Tailscale status for fallback URL/hostname */
        tr_ts_status_t ts;
        if (tr_tailscale_query(&ts, TR_TS_DEFAULT_HTTPS_PORT) == 0) {
            if (!st->hostname[0] && ts.hostname[0]) {
                snprintf(st->hostname, sizeof(st->hostname), "%s", ts.hostname);
            }
            if (!st->url[0] && ts.url[0]) {
                snprintf(st->url, sizeof(st->url), "%s", ts.url);
            }
        } else if (!st->network_error[0] && ts.error[0]) {
            snprintf(st->network_error, sizeof(st->network_error), "%s", ts.error);
        }
    }

    if (!st->hostname[0]) {
        char hbuf[128] = { 0 };
        if (gethostname(hbuf, sizeof(hbuf) - 1) == 0 && hbuf[0]) {
            snprintf(st->hostname, sizeof(st->hostname), "%s", hbuf);
        } else {
            snprintf(st->hostname, sizeof(st->hostname), "linux-host");
        }
    }

    update_qr_cache(st);
    update_direct_url_and_qr(st);
}

static void populate_preview_state(tr_panel_state_t *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->hostname, sizeof(st->hostname), "omarchy-workstation");
    snprintf(st->url, sizeof(st->url), "https://omarchy-workstation.tail9a2f.ts.net:7443");
    snprintf(st->version, sizeof(st->version), "%s", TAILREMOTE_VERSION);
    st->host_running = true;
    st->active_sessions = 0;
    st->display_count = 1;
    st->launch_at_login = true;

    st->share_tab = TR_TAB_TAILSCALE;
    st->direct_enabled = false;
    st->direct_port = 7444;
    snprintf(st->direct_token, sizeof(st->direct_token), "a8f3c92e1b4d7065");
    snprintf(st->direct_addrs[0], sizeof(st->direct_addrs[0]), "192.168.1.42");
    st->direct_addr_count = 1;
    st->direct_addr_index = 0;

    st->peer_count = 3;

    /* Peer 0: Online direct low-latency */
    snprintf(st->peers[0].hostname, sizeof(st->peers[0].hostname), "macbook-pro");
    snprintf(st->peers[0].dns, sizeof(st->peers[0].dns), "macbook-pro.tail9a2f.ts.net");
    snprintf(st->peers[0].url, sizeof(st->peers[0].url), "https://macbook-pro.tail9a2f.ts.net:7443");
    st->peers[0].online = true;
    st->peers[0].is_relayed = false;
    st->peers[0].latency_ms = 11;

    /* Peer 1: Online DERP relayed */
    snprintf(st->peers[1].hostname, sizeof(st->peers[1].hostname), "studio-desktop");
    snprintf(st->peers[1].dns, sizeof(st->peers[1].dns), "studio-desktop.tail9a2f.ts.net");
    snprintf(st->peers[1].url, sizeof(st->peers[1].url), "https://studio-desktop.tail9a2f.ts.net:7443");
    snprintf(st->peers[1].relay, sizeof(st->peers[1].relay), "sjc");
    st->peers[1].online = true;
    st->peers[1].is_relayed = true;
    st->peers[1].is_desktop = true;
    st->peers[1].latency_ms = 42;

    /* Peer 2: Offline wakeable */
    snprintf(st->peers[2].hostname, sizeof(st->peers[2].hostname), "thinkpad-x1");
    snprintf(st->peers[2].dns, sizeof(st->peers[2].dns), "thinkpad-x1.tail9a2f.ts.net");
    snprintf(st->peers[2].url, sizeof(st->peers[2].url), "https://thinkpad-x1.tail9a2f.ts.net:7443");
    st->peers[2].online = false;
    st->peers[2].can_wake = true;
    st->peers[2].latency_ms = -1;
    st->peers[2].last_seen_epoch = (int64_t)time(NULL) - 7200;

    update_qr_cache(st);
    update_direct_url_and_qr(st);
}

/* ============================================================================
 * Layout Geometry & Hit-Testing
 * ============================================================================ */

enum {
    TR_PANEL_DEFAULT_W = 460,
    TR_PANEL_MIN_W     = 380,
    TR_PANEL_MAX_W     = 560,
    TR_PANEL_DEFAULT_H = 532,
    TR_PANEL_MIN_H     = 448,
    TR_PANEL_MAX_H     = 680,
    TR_OUTER_MARGIN    = 18,
    TR_CARD_RADIUS     = 14,
    TR_CARD_PAD        = 16,
    TR_QR_SIZE         = 88,
    TR_HEADER_H        = 46,
    TR_FOOTER_H        = 42,
    TR_PEERS_PAD_Y     = 4,
    TR_PEER_ROW_H      = 56,
    TR_PEER_ACTION_W   = TR_QR_SIZE,
    TR_PEER_ACTION_H   = 28,
};

typedef struct {
    double x;
    double y;
    double w;
    double h;
} tr_rect_t;

typedef enum {
    TR_HIT_NONE = 0,
    TR_HIT_HEADER_DRAG,
    TR_HIT_TAB_TAILSCALE,
    TR_HIT_TAB_DIRECT,
    TR_HIT_CLOSE_BTN,
    TR_HIT_COPY_BTN,
    TR_HIT_AI_FIX,
    TR_HIT_QR_BADGE,
    TR_HIT_DIRECT_TOGGLE,
    TR_HIT_DIRECT_ADDR,
    TR_HIT_DIRECT_COPY,
    TR_HIT_DIRECT_ROTATE,
    TR_HIT_DIRECT_QR,
    TR_HIT_FOOTER_VERSION,
    TR_HIT_LAUNCH_LOGIN,
    TR_HIT_PEER_ACTION, /* peer_index >= 0 */
    TR_HIT_PEER_NAME,   /* peer_index >= 0 */
    TR_HIT_PEER_ROW,    /* peer_index >= 0 */
} tr_hit_kind_t;

typedef struct {
    tr_hit_kind_t kind;
    int peer_index;
} tr_hit_t;

typedef struct {
    int width;
    int height;
    tr_rect_t header;
    tr_rect_t seg_track;
    tr_rect_t tab_tailscale;
    tr_rect_t tab_direct;
    tr_rect_t close_btn;

    double share_title_y;
    tr_rect_t share_card;
    /* Tailscale tab controls */
    tr_rect_t qr_badge;
    tr_rect_t copy_btn;
    /* Direct Network (LAN / VPN) tab controls */
    tr_rect_t direct_toggle;
    tr_rect_t direct_addr;
    tr_rect_t direct_copy;
    tr_rect_t direct_rotate;
    tr_rect_t direct_qr;

    double peers_title_y;
    tr_rect_t peers_card;

    tr_rect_t footer;
    tr_rect_t footer_version;
    tr_rect_t launch_login_hit;
    tr_rect_t launch_login_box;
} tr_layout_t;

static bool rect_contains(tr_rect_t r, double x, double y) {
    return x >= r.x && x <= (r.x + r.w) && y >= r.y && y <= (r.y + r.h);
}

static void compute_layout(int w, int h, const tr_panel_state_t *st, tr_layout_t *l) {
    memset(l, 0, sizeof(*l));
    l->width = w;
    l->height = h;

    double m = (double)TR_OUTER_MARGIN;
    double cw = (double)w - 2.0 * m;

    /* 1. Fixed Header (46px): Left status pill | Center segmented tabs | Right close button */
    l->header = (tr_rect_t){ 0.0, 0.0, (double)w, (double)TR_HEADER_H };
    double seg_w = 184.0;
    double seg_h = 26.0;
    double seg_x = floor(((double)w - seg_w) * 0.5);
    double seg_y = 10.0;
    l->seg_track = (tr_rect_t){ seg_x, seg_y, seg_w, seg_h };
    l->tab_tailscale = (tr_rect_t){ seg_x + 2.0, seg_y + 2.0, 89.0, seg_h - 4.0 };
    l->tab_direct = (tr_rect_t){ seg_x + 93.0, seg_y + 2.0, 89.0, seg_h - 4.0 };

    l->close_btn = (tr_rect_t){ (double)w - m - 26.0, 10.0, 26.0, 26.0 };

    /* 2. Share Section */
    l->share_title_y = 54.0;
    double share_y = 80.0;
    double pad = (double)TR_CARD_PAD;
    double qr_sz = (double)TR_QR_SIZE;
    double share_h = qr_sz + 2.0 * pad; /* 120px: exact 16px top/bottom/right around 88px QR */
    if (st && st->share_tab == TR_TAB_DIRECT) {
        /* Divider at y + 66.5 (bottom 67.0); QR zone below has exact 16px top/bottom/right around 88px QR */
        share_h = st->direct_enabled ? (67.0 + pad + qr_sz + pad) : 72.0;
    }
    l->share_card = (tr_rect_t){ m, share_y, cw, share_h };

    /* Tailscale Share Card controls */
    l->qr_badge = (tr_rect_t){
        l->share_card.x + l->share_card.w - pad - qr_sz,
        l->share_card.y + pad,
        qr_sz, qr_sz
    };
    bool ts_ready = st && st->url[0] && !st->network_error[0];
    double ai_btn_w = (st && st->has_ai_cli) ? 122.0 : 158.0;
    l->copy_btn = (tr_rect_t){
        l->share_card.x + pad,
        l->share_card.y + 70.0,
        ts_ready ? 122.0 : ai_btn_w, 34.0
    };

    /* Direct Network (LAN / VPN) Share Card controls */
    l->direct_toggle = (tr_rect_t){
        l->share_card.x + l->share_card.w - pad - 38.0,
        l->share_card.y + 24.0,
        38.0, 22.0
    };
    l->direct_qr = (tr_rect_t){
        l->share_card.x + l->share_card.w - pad - qr_sz,
        l->share_card.y + 67.0 + pad,
        qr_sz, qr_sz
    };
    double addr_w = l->direct_qr.x - (l->share_card.x + pad) - 16.0;
    if (addr_w > 224.0) addr_w = 224.0;
    if (addr_w < 120.0) addr_w = 120.0;
    l->direct_addr = (tr_rect_t){
        l->share_card.x + pad,
        l->direct_qr.y + 8.0,
        addr_w, 30.0
    };
    bool dn_ready = st && st->direct_url[0] && !st->direct_error[0];
    l->direct_copy = (tr_rect_t){
        l->share_card.x + pad,
        l->direct_addr.y + l->direct_addr.h + 10.0,
        dn_ready ? 122.0 : ai_btn_w, 32.0
    };
    l->direct_rotate = (tr_rect_t){
        l->direct_copy.x + l->direct_copy.w + 8.0,
        l->direct_copy.y,
        34.0, 32.0
    };

    /* 3. Footer Bar (bottom 44px) */
    l->footer = (tr_rect_t){ 0.0, (double)h - (double)TR_FOOTER_H, (double)w, (double)TR_FOOTER_H };

    /* 4. My Devices Section */
    l->peers_title_y = l->share_card.y + l->share_card.h + 18.0;
    double peers_y = l->peers_title_y + 24.0;
    double peers_h = l->footer.y - 14.0 - peers_y;
    if (peers_h < 72.0) peers_h = 72.0;
    l->peers_card = (tr_rect_t){ m, peers_y, cw, peers_h };

    /* 5. Footer controls: Left version button | Right Launch at Login checkbox */
    l->footer_version = (tr_rect_t){
        m - 6.0,
        l->footer.y + ((double)TR_FOOTER_H - 24.0) * 0.5,
        88.0, 24.0
    };
    double login_w = 114.0;
    l->launch_login_hit = (tr_rect_t){
        (double)w - m - login_w,
        l->footer.y + ((double)TR_FOOTER_H - 24.0) * 0.5,
        login_w, 24.0
    };
    l->launch_login_box = (tr_rect_t){
        l->launch_login_hit.x,
        l->footer.y + ((double)TR_FOOTER_H - 15.0) * 0.5,
        15.0, 15.0
    };
}

static tr_rect_t peer_row_rect(const tr_layout_t *l, size_t idx, double scroll_y) {
    tr_rect_t r = {
        l->peers_card.x + 1.0,
        l->peers_card.y + (double)TR_PEERS_PAD_Y + (double)idx * (double)TR_PEER_ROW_H - scroll_y,
        l->peers_card.w - 2.0,
        (double)TR_PEER_ROW_H
    };
    return r;
}

static tr_rect_t peer_action_btn_rect(const tr_rect_t *row) {
    double bw = (double)TR_PEER_ACTION_W;
    double bh = (double)TR_PEER_ACTION_H;
    /* Right-align action button inside the peer row */
    tr_rect_t r = {
        row->x + row->w - ((double)TR_CARD_PAD - 1.0) - bw,
        row->y + (row->h - bh) * 0.5,
        bw, bh
    };
    return r;
}

static tr_rect_t peer_name_hit_rect(const tr_rect_t *row, const tr_rect_t *btn) {
    double x = row->x + 60.0;
    double w = btn->x - x - 12.0;
    if (w < 40.0) w = 40.0;
    tr_rect_t r = { x, row->y + 8.0, w, 22.0 };
    return r;
}

static double max_peers_scroll(const tr_layout_t *l, size_t peer_count) {
    double content_h = (double)peer_count * (double)TR_PEER_ROW_H + 2.0 * (double)TR_PEERS_PAD_Y;
    double avail_h = l->peers_card.h;
    return (content_h > avail_h) ? (content_h - avail_h) : 0.0;
}

static tr_hit_t hit_test(const tr_layout_t *l, const tr_panel_state_t *st,
                         double scroll_y, double x, double y) {
    tr_hit_t h = { TR_HIT_NONE, -1 };

    if (rect_contains(l->close_btn, x, y)) {
        h.kind = TR_HIT_CLOSE_BTN;
        return h;
    }
    if (rect_contains(l->tab_tailscale, x, y)) {
        h.kind = TR_HIT_TAB_TAILSCALE;
        return h;
    }
    if (rect_contains(l->tab_direct, x, y)) {
        h.kind = TR_HIT_TAB_DIRECT;
        return h;
    }
    if (rect_contains(l->header, x, y)) {
        h.kind = TR_HIT_HEADER_DRAG;
        return h;
    }

    if (st->share_tab == TR_TAB_TAILSCALE) {
        bool ts_ready = (st->url[0] != '\0' && st->network_error[0] == '\0');
        if (rect_contains(l->copy_btn, x, y)) {
            h.kind = ts_ready ? TR_HIT_COPY_BTN : TR_HIT_AI_FIX;
            return h;
        }
        if (st->qr_valid && rect_contains(l->qr_badge, x, y)) {
            h.kind = TR_HIT_QR_BADGE;
            return h;
        }
    } else {
        if (rect_contains(l->direct_toggle, x, y)) {
            h.kind = TR_HIT_DIRECT_TOGGLE;
            return h;
        }
        if (st->direct_enabled) {
            if (st->direct_addr_count > 1 && rect_contains(l->direct_addr, x, y)) {
                h.kind = TR_HIT_DIRECT_ADDR;
                return h;
            }
            if (rect_contains(l->direct_copy, x, y)) {
                bool dn_ready = (st->direct_url[0] != '\0' && st->direct_error[0] == '\0');
                h.kind = dn_ready ? TR_HIT_DIRECT_COPY : TR_HIT_AI_FIX;
                return h;
            }
            if (rect_contains(l->direct_rotate, x, y)) {
                h.kind = TR_HIT_DIRECT_ROTATE;
                return h;
            }
            if (st->direct_qr_valid && rect_contains(l->direct_qr, x, y)) {
                h.kind = TR_HIT_DIRECT_QR;
                return h;
            }
        }
    }

    if (rect_contains(l->footer_version, x, y)) {
        h.kind = TR_HIT_FOOTER_VERSION;
        return h;
    }
    if (rect_contains(l->launch_login_hit, x, y)) {
        h.kind = TR_HIT_LAUNCH_LOGIN;
        return h;
    }

    if (rect_contains(l->peers_card, x, y) &&
        y >= l->peers_card.y + (double)TR_PEERS_PAD_Y &&
        y <= l->peers_card.y + l->peers_card.h - (double)TR_PEERS_PAD_Y) {
        for (size_t i = 0; i < st->peer_count; ++i) {
            tr_rect_t row = peer_row_rect(l, i, scroll_y);
            if (rect_contains(row, x, y)) {
                bool has_action = st->peers[i].online || st->peers[i].can_wake;
                tr_rect_t btn = peer_action_btn_rect(&row);
                tr_rect_t name_r = peer_name_hit_rect(&row, &btn);
                if (!has_action) {
                    size_t nlen = strlen(st->peers[i].hostname);
                    double est_w = (double)nlen * 8.5 + 8.0;
                    if (est_w < 24.0) est_w = 24.0;
                    if (est_w < name_r.w) name_r.w = est_w;
                }
                h.peer_index = (int)i;
                if (has_action && rect_contains(btn, x, y)) {
                    h.kind = TR_HIT_PEER_ACTION;
                } else if (st->peers[i].url[0] && rect_contains(name_r, x, y)) {
                    h.kind = TR_HIT_PEER_NAME;
                } else {
                    h.kind = TR_HIT_PEER_ROW;
                }
                return h;
            }
        }
    }
    return h;
}

static bool hit_is_interactive(tr_hit_t h) {
    return h.kind != TR_HIT_NONE && h.kind != TR_HIT_HEADER_DRAG;
}

static bool hit_equal(tr_hit_t a, tr_hit_t b) {
    return a.kind == b.kind && a.peer_index == b.peer_index;
}

/* ============================================================================
 * Cairo / PangoCairo Vector Drawing Primitives
 * ============================================================================ */

static void set_color(const tr_gfx_t *g, cairo_t *cr, tr_rgba_t c) {
    g->set_source_rgba(cr, c.r, c.g, c.b, c.a);
}

static void path_rounded_rect(const tr_gfx_t *g, cairo_t *cr,
                              double x, double y, double w, double h, double r) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    if (r < 0.0) r = 0.0;
    g->new_sub_path(cr);
    g->arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
    g->arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
    g->arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    g->arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    g->close_path(cr);
}

static void fill_stroke_rounded_rect(const tr_gfx_t *g, cairo_t *cr,
                                     double x, double y, double w, double h, double r,
                                     tr_rgba_t fill, tr_rgba_t stroke, double stroke_w) {
    path_rounded_rect(g, cr, x, y, w, h, r);
    if (fill.a > 0.001) {
        set_color(g, cr, fill);
        if (stroke_w > 0.0 && stroke.a > 0.001) {
            g->fill_preserve(cr);
        } else {
            g->fill(cr);
            return;
        }
    }
    if (stroke_w > 0.0 && stroke.a > 0.001) {
        g->new_path(cr);
        double half = stroke_w * 0.5;
        path_rounded_rect(g, cr, x + half, y + half, w - stroke_w, h - stroke_w,
                          (r > half) ? (r - half) : 0.0);
        set_color(g, cr, stroke);
        g->set_line_width(cr, stroke_w);
        g->stroke(cr);
    }
}

static void draw_card_shadow(const tr_gfx_t *g, cairo_t *cr,
                             tr_rect_t r, double radius, tr_rgba_t shadow) {
    if (shadow.a <= 0.001) return;
    for (int i = 3; i >= 1; --i) {
        double spread = (double)i * 1.6;
        double oy = (double)i * 1.0;
        double a = shadow.a * (0.18 / (double)i);
        path_rounded_rect(g, cr, r.x - spread * 0.35, r.y + oy,
                          r.w + spread * 0.7, r.h + spread * 0.35, radius + spread * 0.25);
        set_color(g, cr, rgba_with_alpha(shadow, a));
        g->fill(cr);
    }
}

typedef struct {
    const char *family;
    double size_px;
    int weight;    /* TR_PANGO_WEIGHT_* */
    int align;     /* TR_PANGO_ALIGN_* */
    int ellipsize; /* TR_PANGO_ELLIPSIZE_* */
} tr_text_style_t;

static void measure_text(const tr_gfx_t *g, cairo_t *cr, const char *text,
                         const tr_text_style_t *st, double max_w,
                         double *out_w, double *out_h) {
    if (!text || !text[0]) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = st->size_px;
        return;
    }
    if (g->has_pango) {
        PangoLayout *layout = g->pango_cairo_create_layout(cr);
        PangoFontDescription *desc = g->pango_font_description_new();
        g->pango_font_description_set_family(desc, st->family);
        g->pango_font_description_set_weight(desc, st->weight);
        g->pango_font_description_set_absolute_size(desc, st->size_px * (double)TR_PANGO_SCALE);
        g->pango_layout_set_font_description(layout, desc);
        g->pango_layout_set_single_paragraph_mode(layout, 1);
        if (max_w > 0.0) {
            g->pango_layout_set_width(layout, (int)(max_w * (double)TR_PANGO_SCALE));
            g->pango_layout_set_ellipsize(layout, st->ellipsize);
        }
        g->pango_layout_set_text(layout, text, -1);
        int pw = 0, ph = 0;
        g->pango_layout_get_pixel_size(layout, &pw, &ph);
        if (out_w) *out_w = (double)pw;
        if (out_h) *out_h = (double)ph;
        g->pango_font_description_free(desc);
        g->g_object_unref(layout);
    } else {
        g->select_font_face(cr, st->family, TR_CAIRO_FONT_SLANT_NORMAL,
                            st->weight >= TR_PANGO_WEIGHT_SEMIBOLD
                                ? TR_CAIRO_FONT_WEIGHT_BOLD
                                : TR_CAIRO_FONT_WEIGHT_NORMAL);
        g->set_font_size(cr, st->size_px);
        cairo_text_extents_t ext;
        g->text_extents(cr, text, &ext);
        if (out_w) *out_w = (max_w > 0.0 && ext.x_advance > max_w) ? max_w : ext.x_advance;
        if (out_h) *out_h = st->size_px * 1.25;
    }
}

static void draw_text_box(const tr_gfx_t *g, cairo_t *cr, const char *text,
                          double x, double y, double w, double h,
                          const tr_text_style_t *st, tr_rgba_t color) {
    if (!text || !text[0] || w <= 1.0) return;

    if (g->has_pango) {
        PangoLayout *layout = g->pango_cairo_create_layout(cr);
        PangoFontDescription *desc = g->pango_font_description_new();
        g->pango_font_description_set_family(desc, st->family);
        g->pango_font_description_set_weight(desc, st->weight);
        g->pango_font_description_set_absolute_size(desc, st->size_px * (double)TR_PANGO_SCALE);
        g->pango_layout_set_font_description(layout, desc);
        g->pango_layout_set_single_paragraph_mode(layout, 1);
        g->pango_layout_set_width(layout, (int)(w * (double)TR_PANGO_SCALE));
        g->pango_layout_set_alignment(layout, st->align);
        g->pango_layout_set_ellipsize(layout, st->ellipsize);
        g->pango_layout_set_text(layout, text, -1);

        int pw = 0, ph = 0;
        g->pango_layout_get_pixel_size(layout, &pw, &ph);
        double ty = y + (h - (double)ph) * 0.5;

        g->save(cr);
        set_color(g, cr, color);
        g->move_to(cr, x, ty);
        g->pango_cairo_show_layout(cr, layout);
        g->restore(cr);

        g->pango_font_description_free(desc);
        g->g_object_unref(layout);
    } else {
        g->save(cr);
        g->rectangle(cr, x, y, w, h);
        g->clip(cr);
        g->select_font_face(cr, st->family, TR_CAIRO_FONT_SLANT_NORMAL,
                            st->weight >= TR_PANGO_WEIGHT_SEMIBOLD
                                ? TR_CAIRO_FONT_WEIGHT_BOLD
                                : TR_CAIRO_FONT_WEIGHT_NORMAL);
        g->set_font_size(cr, st->size_px);
        cairo_text_extents_t ext;
        g->text_extents(cr, text, &ext);
        double tx = x;
        if (st->align == TR_PANGO_ALIGN_CENTER) {
            tx = x + (w - ext.x_advance) * 0.5;
        } else if (st->align == TR_PANGO_ALIGN_RIGHT) {
            tx = x + w - ext.x_advance;
        }
        double ty = y + (h + st->size_px * 0.72) * 0.5;
        set_color(g, cr, color);
        g->move_to(cr, tx, ty);
        g->show_text(cr, text);
        g->restore(cr);
    }
}

/* ============================================================================
 * Signature TailRemote Vector Icons & QR Code Renderer
 * ============================================================================ */

static void draw_icon_close(const tr_gfx_t *g, cairo_t *cr,
                            double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.5);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    double d = 4.5;
    g->move_to(cr, cx - d, cy - d);
    g->line_to(cr, cx + d, cy + d);
    g->move_to(cr, cx + d, cy - d);
    g->line_to(cr, cx - d, cy + d);
    g->stroke(cr);
    g->restore(cr);
}

static void draw_icon_network(const tr_gfx_t *g, cairo_t *cr,
                              double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.45);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    double r = 7.5;
    g->new_sub_path(cr);
    g->arc(cr, cx, cy, r, 0.0, 2.0 * M_PI);
    g->stroke(cr);
    /* Equator + meridian */
    g->move_to(cr, cx - r, cy);
    g->line_to(cr, cx + r, cy);
    g->move_to(cr, cx, cy - r);
    g->line_to(cr, cx, cy + r);
    g->stroke(cr);
    /* Subtle vertical oval meridian */
    g->save(cr);
    g->translate(cr, cx, cy);
    g->scale(cr, 0.48, 1.0);
    g->new_sub_path(cr);
    g->arc(cr, 0.0, 0.0, r, 0.0, 2.0 * M_PI);
    g->stroke(cr);
    g->restore(cr);
    g->restore(cr);
}

static void draw_icon_chevron_down(const tr_gfx_t *g, cairo_t *cr,
                                   double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.4);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);
    g->move_to(cr, cx - 3.4, cy - 1.5);
    g->line_to(cr, cx, cy + 1.9);
    g->line_to(cr, cx + 3.4, cy - 1.5);
    g->stroke(cr);
    g->restore(cr);
}

static void draw_icon_question_circle(const tr_gfx_t *g, cairo_t *cr,
                                      double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, rgba_with_alpha(col, 0.85));
    g->set_line_width(cr, 1.05);
    g->new_sub_path(cr);
    g->arc(cr, cx, cy, 5.2, 0.0, 2.0 * M_PI);
    g->stroke(cr);

    set_color(g, cr, col);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->new_sub_path(cr);
    g->arc(cr, cx, cy - 1.4, 1.6, M_PI, M_PI * 0.2);
    g->line_to(cr, cx, cy + 0.6);
    g->stroke(cr);

    g->new_sub_path(cr);
    g->arc(cr, cx, cy + 2.5, 0.7, 0.0, 2.0 * M_PI);
    g->fill(cr);
    g->restore(cr);
}

static void draw_checkbox(const tr_gfx_t *g, cairo_t *cr, tr_rect_t r,
                          bool checked, bool hovered, const tr_palette_t *pal) {
    if (checked) {
        tr_rgba_t bg = hovered ? pal->accent_hover : pal->accent;
        fill_stroke_rounded_rect(g, cr, r.x, r.y, r.w, r.h, 4.0, bg, rgba_make(0, 0, 0, 0), 0.0);
        g->save(cr);
        set_color(g, cr, pal->accent_fg);
        g->set_line_width(cr, 1.7);
        g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
        g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);
        g->move_to(cr, r.x + 3.6, r.y + r.h * 0.52);
        g->line_to(cr, r.x + r.w * 0.43, r.y + r.h - 3.8);
        g->line_to(cr, r.x + r.w - 3.3, r.y + 3.8);
        g->stroke(cr);
        g->restore(cr);
    } else {
        tr_rgba_t bg = hovered ? pal->hover : rgba_with_alpha(pal->fg, 0.04);
        tr_rgba_t bd = hovered ? pal->border_strong : pal->border;
        fill_stroke_rounded_rect(g, cr, r.x, r.y, r.w, r.h, 4.0, bg, bd, 1.0);
    }
}

static void draw_icon_link(const tr_gfx_t *g, cairo_t *cr,
                           double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.55);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);

    /* Two interlocking rounded pill halves rotated cleanly */
    g->translate(cr, cx, cy);
    g->move_to(cr, -1.5, 1.5);
    g->line_to(cr, 1.5, -1.5);
    g->stroke(cr);

    /* Bottom-left loop */
    g->move_to(cr, -0.5, 3.0);
    g->line_to(cr, -2.5, 5.0);
    g->arc(cr, -4.0, 3.5, 2.1, M_PI * 0.25, M_PI * 1.25);
    g->line_to(cr, -3.5, 0.0);
    g->stroke(cr);

    /* Top-right loop */
    g->move_to(cr, 0.5, -3.0);
    g->line_to(cr, 2.5, -5.0);
    g->arc(cr, 4.0, -3.5, 2.1, -M_PI * 0.75, M_PI * 0.25);
    g->line_to(cr, 3.5, 0.0);
    g->stroke(cr);
    g->restore(cr);
}

static void draw_icon_check(const tr_gfx_t *g, cairo_t *cr,
                            double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.8);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);
    g->move_to(cr, cx - 4.2, cy + 0.2);
    g->line_to(cr, cx - 1.2, cy + 3.2);
    g->line_to(cr, cx + 4.4, cy - 3.0);
    g->stroke(cr);
    g->restore(cr);
}

static void draw_icon_refresh(const tr_gfx_t *g, cairo_t *cr,
                              double cx, double cy, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.5);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);
    double r = 5.0;
    g->arc(cr, cx, cy, r, -M_PI * 0.75, M_PI * 0.80);
    g->stroke(cr);
    /* Arrowhead at top-right */
    double ax = cx + r * cos(-M_PI * 0.75);
    double ay = cy + r * sin(-M_PI * 0.75);
    g->move_to(cr, ax - 0.5, ay + 3.2);
    g->line_to(cr, ax, ay);
    g->line_to(cr, ax + 3.2, ay + 0.5);
    g->stroke(cr);
    g->restore(cr);
}

static void draw_icon_device(const tr_gfx_t *g, cairo_t *cr,
                             double cx, double cy, bool is_desktop, tr_rgba_t col) {
    g->save(cr);
    set_color(g, cr, col);
    g->set_line_width(cr, 1.45);
    g->set_line_cap(cr, TR_CAIRO_LINE_CAP_ROUND);
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_ROUND);
    if (is_desktop) {
        /* Desktop monitor */
        path_rounded_rect(g, cr, cx - 7.5, cy - 6.0, 15.0, 9.5, 1.8);
        g->stroke(cr);
        g->move_to(cr, cx, cy + 3.5);
        g->line_to(cr, cx, cy + 6.2);
        g->move_to(cr, cx - 4.0, cy + 6.2);
        g->line_to(cr, cx + 4.0, cy + 6.2);
        g->stroke(cr);
    } else {
        /* Laptop silhouette */
        path_rounded_rect(g, cr, cx - 6.5, cy - 5.5, 13.0, 8.8, 1.6);
        g->stroke(cr);
        g->move_to(cr, cx - 8.5, cy + 5.2);
        g->line_to(cr, cx + 8.5, cy + 5.2);
        g->stroke(cr);
    }
    g->restore(cr);
}

static void draw_signal_bars(const tr_gfx_t *g, cairo_t *cr,
                             double x, double bottom_y,
                             int active_bars, tr_rgba_t active_col, tr_rgba_t inactive_col) {
    const double bw = 2.5;
    const double gap = 1.5;
    for (int i = 0; i < 3; ++i) {
        double bh = 4.0 + (double)i * 2.8;
        double bx = x + (double)i * (bw + gap);
        path_rounded_rect(g, cr, bx, bottom_y - bh, bw, bh, 1.0);
        set_color(g, cr, (i < active_bars) ? active_col : inactive_col);
        g->fill(cr);
    }
}

static void draw_toggle_switch(const tr_gfx_t *g, cairo_t *cr,
                               tr_rect_t r, bool on, bool hovered, const tr_palette_t *pal) {
    tr_rgba_t track = on ? (hovered ? pal->accent_hover : pal->accent)
                         : (hovered ? pal->hover : rgba_with_alpha(pal->fg, 0.16));
    tr_rgba_t border = on ? rgba_make(0, 0, 0, 0) : pal->border;
    fill_stroke_rounded_rect(g, cr, r.x, r.y, r.w, r.h, r.h * 0.5, track, border, on ? 0.0 : 1.0);

    double knob_d = r.h - 4.0;
    double kx = on ? (r.x + r.w - 2.0 - knob_d) : (r.x + 2.0);
    double ky = r.y + 2.0;
    tr_rgba_t knob_col = on ? pal->accent_fg : rgba_make(1.0, 1.0, 1.0, 0.92);
    path_rounded_rect(g, cr, kx, ky, knob_d, knob_d, knob_d * 0.5);
    set_color(g, cr, knob_col);
    g->fill(cr);
}

/* One-corner rounded rect path for TailRemote's architectural QR finder patterns */
static void path_one_corner_rect(const tr_gfx_t *g, cairo_t *cr,
                                 double x, double y, double w, double h,
                                 int corner, double radius) {
    double tl = (corner == 0) ? radius : 0.0;
    double tr = (corner == 1) ? radius : 0.0;
    double bl = (corner == 2) ? radius : 0.0;
    g->new_sub_path(cr);
    if (tr > 0.0) {
        g->arc(cr, x + w - tr, y + tr, tr, -M_PI * 0.5, 0.0);
    } else {
        g->move_to(cr, x + w, y);
    }
    g->line_to(cr, x + w, y + h);
    if (bl > 0.0) {
        g->arc(cr, x + bl, y + h - bl, bl, M_PI * 0.5, M_PI);
    } else {
        g->line_to(cr, x, y + h);
    }
    if (tl > 0.0) {
        g->arc(cr, x + tl, y + tl, tl, M_PI, M_PI * 1.5);
    } else {
        g->line_to(cr, x, y);
    }
    g->close_path(cr);
}

static void draw_qr_badge(const tr_gfx_t *g, cairo_t *cr, tr_rect_t badge,
                          const uint8_t qr_buf[MINIQR_BUF_LEN], bool qr_valid,
                          bool hovered, const tr_palette_t *pal) {
    tr_rgba_t badge_bg = rgba_make(1.0, 1.0, 1.0, 1.0);
    tr_rgba_t badge_border = hovered ? pal->accent
                                     : (pal->is_light ? pal->border : rgba_make(1.0, 1.0, 1.0, 0.12));
    fill_stroke_rounded_rect(g, cr, badge.x, badge.y, badge.w, badge.h, 8.0,
                             badge_bg, badge_border, hovered ? 1.5 : 1.0);

    if (!qr_valid) return;
    int n = miniqr_getSize(qr_buf);
    if (n < 21) return;

    double inset = 5.0;
    double avail = badge.w - inset * 2.0;
    double m = avail / (double)n;
    double qx = badge.x + inset;
    double qy = badge.y + inset;

    tr_rgba_t ink = rgba_make(0x14 / 255.0, 0x16 / 255.0, 0x1A / 255.0, 1.0);
    g->save(cr);
    /* Clip all four corners (including bottom-right data modules) to match finder outer radius */
    path_rounded_rect(g, cr, qx, qy, avail, avail, 2.5 * m);
    g->clip(cr);
    set_color(g, cr, ink);

    /* Non-finder data modules with 0.16px overlap */
    double ov = 0.16;
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            bool is_finder = (x < 7 && y < 7) || (x >= n - 7 && y < 7) || (x < 7 && y >= n - 7);
            if (is_finder) continue;
            if (miniqr_getModule(qr_buf, x, y)) {
                g->rectangle(cr, qx + (double)x * m - ov * 0.5,
                             qy + (double)y * m - ov * 0.5,
                             m + ov, m + ov);
            }
        }
    }
    g->fill(cr);

    /* Three 7x7 finder patterns with only the outer-facing corner rounded */
    const int finders[3][3] = {
        { 0, 0, 0 },       /* top-left */
        { n - 7, 0, 1 },   /* top-right */
        { 0, n - 7, 2 },   /* bottom-left */
    };
    g->set_line_join(cr, TR_CAIRO_LINE_JOIN_MITER);
    for (int i = 0; i < 3; ++i) {
        double bx = qx + (double)finders[i][0] * m;
        double by = qy + (double)finders[i][1] * m;
        int corner = finders[i][2];

        g->set_line_width(cr, m);
        path_one_corner_rect(g, cr, bx + 0.5 * m, by + 0.5 * m, 6.0 * m, 6.0 * m, corner, 2.0 * m);
        g->stroke(cr);

        path_one_corner_rect(g, cr, bx + 2.0 * m, by + 2.0 * m, 3.0 * m, 3.0 * m, corner, 1.0 * m);
        g->fill(cr);
    }
    g->restore(cr);
}

static const char *friendly_ts_subtitle(const tr_panel_state_t *st) {
    const char *e = st->network_error;
    if (e[0]) {
        if (strstr(e, "NeedsLogin") || strstr(e, "login")) return "Tailscale needs sign-in";
        if (strstr(e, "not found")) return "Tailscale isn't installed";
        if (strstr(e, "not running") || strstr(e, "stopped") || strstr(e, "Stopped"))
            return "Tailscale isn't running";
        return "Tailscale needs attention";
    }
    return st->url[0] ? "Scan QR or copy link to connect" : "Tailscale isn't connected";
}

static void draw_share_action_btn(const tr_gfx_t *g, cairo_t *cr, tr_rect_t r,
                                  const tr_text_style_t *f_btn, const tr_palette_t *pal,
                                  bool ready, bool copied, bool has_ai_cli,
                                  bool hot, bool prs) {
    tr_rgba_t bg = copied ? pal->emerald
                 : prs    ? pal->accent_press
                 : hot    ? pal->accent_hover
                          : pal->accent;
    tr_rgba_t fg = copied ? pick_wcag_button_fg(pal->emerald) : pal->accent_fg;
    fill_stroke_rounded_rect(g, cr, r.x, r.y, r.w, r.h, 8.0, bg, rgba_make(0, 0, 0, 0), 0.0);
    const char *label = ready ? (copied ? "Copied" : "Copy Link")
                      : (has_ai_cli ? "Fix with AI" : "Copy Prompt for AI");
    if (ready) {
        double tw = 0.0, th = 0.0;
        measure_text(g, cr, label, f_btn, r.w - 30.0, &tw, &th);
        double iw = 13.0, gap = 6.0, sx = r.x + (r.w - (iw + gap + tw)) * 0.5;
        if (copied) draw_icon_check(g, cr, sx + iw * 0.5, r.y + r.h * 0.5, fg);
        else        draw_icon_link(g, cr, sx + iw * 0.5, r.y + r.h * 0.5, fg);
        draw_text_box(g, cr, label, sx + iw + gap, r.y, tw + 4.0, r.h, f_btn, fg);
    } else {
        tr_text_style_t f_ai = *f_btn;
        f_ai.align = TR_PANGO_ALIGN_CENTER;
        draw_text_box(g, cr, label, r.x + 8.0, r.y, r.w - 16.0, r.h, &f_ai, fg);
    }
}

/* ============================================================================
 * Full Hub UI Render Pass (shared by Wayland SHM + Headless PNG Preview)
 * ============================================================================ */

static void render_panel(const tr_gfx_t *g, cairo_t *cr, int scale,
                         tr_layout_t *l, const tr_palette_t *pal,
                         const tr_panel_state_t *st, double scroll_y,
                         tr_hit_t hovered, tr_hit_t pressed, int64_t now_ms) {
    const tr_text_style_t f_tab_sel = { "Inter, Sans", 11.5, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_tab     = { "Inter, Sans", 11.5, TR_PANGO_WEIGHT_MEDIUM, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_section = { "Inter, Sans", 12.0, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_host    = { "Inter, Sans", 15.0, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_hint    = { "Inter, Sans", 12.0, TR_PANGO_WEIGHT_NORMAL, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_mono    = { "JetBrains Mono, Monospace", 11.5, TR_PANGO_WEIGHT_MEDIUM, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_MIDDLE };
    const tr_text_style_t f_port    = { "JetBrains Mono, Monospace", 10.5, TR_PANGO_WEIGHT_MEDIUM, TR_PANGO_ALIGN_CENTER, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_btn     = { "Inter, Sans", 12.5, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_pill    = { "Inter, Sans", 11.5, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_peer    = { "Inter, Sans", 13.5, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_sub     = { "Inter, Sans", 11.5, TR_PANGO_WEIGHT_NORMAL, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_pbtn    = { "Inter, Sans", 11.5, TR_PANGO_WEIGHT_SEMIBOLD, TR_PANGO_ALIGN_CENTER, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_ver     = { "JetBrains Mono, Monospace", 11.0, TR_PANGO_WEIGHT_MEDIUM, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };
    const tr_text_style_t f_footer  = { "Inter, Sans", 12.0, TR_PANGO_WEIGHT_NORMAL, TR_PANGO_ALIGN_LEFT, TR_PANGO_ELLIPSIZE_END };

    g->save(cr);
    g->scale(cr, (double)scale, (double)scale);

    /* 1. Window background */
    set_color(g, cr, pal->bg);
    g->rectangle(cr, 0, 0, (double)l->width, (double)l->height);
    g->fill(cr);

    /* 2. Header bar: Left status pill | Center [Tailscale | LAN / VPN] tabs | Right close button */
    bool ts_active = (st->url[0] != '\0' && st->network_error[0] == '\0');
    bool dn_active = st->direct_enabled;
    bool online = ts_active || dn_active;
    bool has_display = (st->host_running || st->display_count > 0);
    bool is_ready = online && has_display;

    char status_txt[48];
    if (!online) {
        snprintf(status_txt, sizeof(status_txt), "Offline");
    } else if (!has_display) {
        snprintf(status_txt, sizeof(status_txt), "No Display");
    } else if (st->active_sessions > 0) {
        snprintf(status_txt, sizeof(status_txt), "%d connected", st->active_sessions);
    } else {
        snprintf(status_txt, sizeof(status_txt), "Ready");
    }

    double st_tw = 0.0, st_th = 0.0;
    measure_text(g, cr, status_txt, &f_pill, 110.0, &st_tw, &st_th);
    double max_pill_w = l->seg_track.x - (double)TR_OUTER_MARGIN - 10.0;
    double pill_w = st_tw + 28.0;
    if (pill_w < 68.0) pill_w = 68.0;
    if (pill_w > max_pill_w) pill_w = max_pill_w;
    double pill_h = 24.0;
    double pill_x = (double)TR_OUTER_MARGIN;
    double pill_y = 11.0;

    tr_rgba_t pill_bg = is_ready ? pal->emerald_bg : pal->warning_bg;
    tr_rgba_t pill_bd = is_ready ? pal->emerald_border : pal->warning_border;
    tr_rgba_t pill_fg = is_ready ? pal->emerald_fg : pal->warning;
    tr_rgba_t dot_col = is_ready ? pal->emerald : pal->warning;

    fill_stroke_rounded_rect(g, cr, pill_x, pill_y, pill_w, pill_h, pill_h * 0.5,
                             pill_bg, pill_bd, 1.0);
    g->new_sub_path(cr);
    g->arc(cr, pill_x + 11.5, pill_y + pill_h * 0.5, 3.2, 0.0, 2.0 * M_PI);
    set_color(g, cr, dot_col);
    g->fill(cr);
    draw_text_box(g, cr, status_txt, pill_x + 19.0, pill_y, pill_w - 24.0, pill_h,
                  &f_pill, pill_fg);

    /* Centered Segmented Tab Control: Tailscale | LAN / VPN */
    fill_stroke_rounded_rect(g, cr, l->seg_track.x, l->seg_track.y,
                             l->seg_track.w, l->seg_track.h, 8.0,
                             pal->seg_track, pal->border, 1.0);
    for (int t = 0; t < 2; ++t) {
        bool is_ts = (t == 0);
        bool selected = (is_ts ? (st->share_tab == TR_TAB_TAILSCALE)
                               : (st->share_tab == TR_TAB_DIRECT));
        bool active = is_ts ? ts_active : dn_active;
        tr_rect_t tr = is_ts ? l->tab_tailscale : l->tab_direct;
        tr_hit_kind_t hk = is_ts ? TR_HIT_TAB_TAILSCALE : TR_HIT_TAB_DIRECT;
        bool hot = (hovered.kind == hk);

        if (selected) {
            fill_stroke_rounded_rect(g, cr, tr.x, tr.y, tr.w, tr.h, 6.0,
                                     pal->seg_active, pal->border, 1.0);
        } else if (hot) {
            fill_stroke_rounded_rect(g, cr, tr.x, tr.y, tr.w, tr.h, 6.0,
                                     rgba_with_alpha(pal->fg, 0.05), rgba_make(0, 0, 0, 0), 0.0);
        }

        const char *tlabel = is_ts ? "Tailscale" : "LAN / VPN";
        const tr_text_style_t *tf = selected ? &f_tab_sel : &f_tab;
        double ltw = 0.0, lth = 0.0;
        measure_text(g, cr, tlabel, tf, tr.w - 16.0, &ltw, &lth);
        double dot_d = 6.0;
        double gap = 5.0;
        double content_w = dot_d + gap + ltw;
        double sx = tr.x + (tr.w - content_w) * 0.5;
        if (sx < tr.x + 5.0) sx = tr.x + 5.0;

        g->new_sub_path(cr);
        g->arc(cr, sx + dot_d * 0.5, tr.y + tr.h * 0.5, dot_d * 0.5, 0.0, 2.0 * M_PI);
        set_color(g, cr, active ? pal->emerald : rgba_with_alpha(pal->fg, 0.28));
        g->fill(cr);

        draw_text_box(g, cr, tlabel, sx + dot_d + gap, tr.y, tr.w - (sx - tr.x) - dot_d - gap, tr.h,
                      tf, selected ? pal->fg : pal->fg_secondary);
    }

    /* Header right: Close button */
    {
        bool close_hot = (hovered.kind == TR_HIT_CLOSE_BTN);
        bool close_prs = (pressed.kind == TR_HIT_CLOSE_BTN);
        if (close_hot || close_prs) {
            fill_stroke_rounded_rect(g, cr, l->close_btn.x, l->close_btn.y,
                                     l->close_btn.w, l->close_btn.h, 13.0,
                                     close_prs ? pal->press : pal->hover,
                                     rgba_make(0, 0, 0, 0), 0.0);
        }
        draw_icon_close(g, cr, l->close_btn.x + l->close_btn.w * 0.5,
                        l->close_btn.y + l->close_btn.h * 0.5,
                        (close_hot || close_prs) ? pal->fg : pal->fg_muted);
    }

    /* 3. Share section header (clean — no theme pill badge) */
    draw_text_box(g, cr, "Share This Device", (double)TR_OUTER_MARGIN + 2.0, l->share_title_y,
                  220.0, 20.0, &f_section, pal->fg_secondary);

    /* 4. Share Card */
    draw_card_shadow(g, cr, l->share_card, (double)TR_CARD_RADIUS, pal->shadow);
    fill_stroke_rounded_rect(g, cr, l->share_card.x, l->share_card.y,
                             l->share_card.w, l->share_card.h, (double)TR_CARD_RADIUS,
                             pal->surface, pal->border, 1.0);

    if (st->share_tab == TR_TAB_TAILSCALE) {
        /* 40x40 accent-tinted device icon badge */
        double badge_x = l->share_card.x + (double)TR_CARD_PAD;
        double badge_y = l->share_card.y + (double)TR_CARD_PAD;
        fill_stroke_rounded_rect(g, cr, badge_x, badge_y, 40.0, 40.0, 10.0,
                                 pal->accent_bg, rgba_make(0, 0, 0, 0), 0.0);
        draw_icon_device(g, cr, badge_x + 20.0, badge_y + 20.0, true, pal->accent_icon);

        double text_x = badge_x + 52.0;
        double text_w = l->qr_badge.x - text_x - 14.0;
        draw_text_box(g, cr, st->hostname, text_x, l->share_card.y + 15.0,
                      text_w, 22.0, &f_host, pal->fg);

        bool ts_ready = (st->url[0] != '\0' && st->network_error[0] == '\0');
        const char *hint_txt = friendly_ts_subtitle(st);
        tr_rgba_t hint_col = ts_ready ? pal->fg_secondary : pal->warning;
        draw_text_box(g, cr, hint_txt, text_x, l->share_card.y + 37.0,
                      text_w, 18.0, &f_hint, hint_col);

        /* Primary Copy Link button (or One-Click Fix with AI when Tailscale isn't ready) */
        tr_hit_kind_t btn_hit = ts_ready ? TR_HIT_COPY_BTN : TR_HIT_AI_FIX;
        draw_share_action_btn(g, cr, l->copy_btn, &f_btn, pal, ts_ready,
                              ts_ready && (now_ms < st->copied_until_ms),
                              st->has_ai_cli, hovered.kind == btn_hit, pressed.kind == btn_hit);

        /* QR Code Badge */
        if (st->qr_valid) {
            draw_qr_badge(g, cr, l->qr_badge, st->qr_buf, st->qr_valid,
                          hovered.kind == TR_HIT_QR_BADGE, pal);
        }
    } else {
        /* Direct Network (LAN / VPN) Share Card */
        double badge_x = l->share_card.x + (double)TR_CARD_PAD;
        double badge_y = l->share_card.y + (double)TR_CARD_PAD;
        fill_stroke_rounded_rect(g, cr, badge_x, badge_y, 40.0, 40.0, 10.0,
                                 st->direct_enabled ? pal->accent_bg : rgba_with_alpha(pal->fg, 0.06),
                                 rgba_make(0, 0, 0, 0), 0.0);
        draw_icon_network(g, cr, badge_x + 20.0, badge_y + 20.0,
                          st->direct_enabled ? pal->accent_icon : pal->fg_muted);

        double text_x = badge_x + 52.0;
        double title_tw = 0.0, title_th = 0.0;
        measure_text(g, cr, "Direct Network", &f_host, 180.0, &title_tw, &title_th);
        draw_text_box(g, cr, "Direct Network", text_x, l->share_card.y + 15.0,
                      title_tw + 4.0, 22.0, &f_host, pal->fg);

        if (st->direct_enabled) {
            char port_txt[16];
            snprintf(port_txt, sizeof(port_txt), ":%u", (unsigned)(st->direct_port ? st->direct_port : 7444));
            double ptw = 0.0, pth = 0.0;
            measure_text(g, cr, port_txt, &f_port, 64.0, &ptw, &pth);
            double pw = ptw + 14.0;
            double px = text_x + title_tw + 8.0;
            double py = l->share_card.y + 16.0;
            fill_stroke_rounded_rect(g, cr, px, py, pw, 20.0, 10.0,
                                     pal->seg_track, pal->border, 1.0);
            draw_text_box(g, cr, port_txt, px, py, pw, 20.0, &f_port, pal->fg_secondary);
        }

        const char *dsub = st->direct_error[0] ? "Direct Network needs attention"
            : st->direct_enabled
            ? "Accessible on your local network or VPN"
            : "Share over LAN or VPN without Tailscale";
        double sub_w = l->direct_toggle.x - text_x - 12.0;
        draw_text_box(g, cr, dsub, text_x, l->share_card.y + 37.0,
                      sub_w, 18.0, &f_hint, st->direct_error[0] ? pal->warning : pal->fg_secondary);

        draw_toggle_switch(g, cr, l->direct_toggle, st->direct_enabled,
                           hovered.kind == TR_HIT_DIRECT_TOGGLE, pal);

        if (st->direct_enabled) {
            /* Crisp 1px hairline divider */
            set_color(g, cr, pal->divider);
            g->set_line_width(cr, 1.0);
            g->move_to(cr, l->share_card.x + (double)TR_CARD_PAD, l->share_card.y + 66.5);
            g->line_to(cr, l->share_card.x + l->share_card.w - (double)TR_CARD_PAD, l->share_card.y + 66.5);
            g->stroke(cr);

            /* Interface selector pill */
            if (st->direct_addr_count > 0) {
                bool addr_hot = (st->direct_addr_count > 1 && hovered.kind == TR_HIT_DIRECT_ADDR);
                fill_stroke_rounded_rect(g, cr, l->direct_addr.x, l->direct_addr.y,
                                         l->direct_addr.w, l->direct_addr.h, 8.0,
                                         addr_hot ? pal->hover : rgba_with_alpha(pal->fg, 0.05),
                                         addr_hot ? pal->border_strong : pal->border, 1.0);
                const char *ip = st->direct_addrs[st->direct_addr_index];
                draw_text_box(g, cr, ip, l->direct_addr.x + 10.0, l->direct_addr.y,
                              l->direct_addr.w - 28.0, l->direct_addr.h, &f_mono, pal->fg);
                if (st->direct_addr_count > 1) {
                    draw_icon_chevron_down(g, cr, l->direct_addr.x + l->direct_addr.w - 13.0,
                                           l->direct_addr.y + l->direct_addr.h * 0.5, pal->fg_secondary);
                }
            } else {
                draw_text_box(g, cr, "No local network interface found",
                              l->direct_addr.x, l->direct_addr.y,
                              l->direct_addr.w, l->direct_addr.h, &f_hint, pal->fg_muted);
            }

            /* Direct Copy Link button (or Fix with AI when Direct Network has an error / no URL) */
            bool has_durl = (st->direct_url[0] != '\0' && st->direct_error[0] == '\0');
            tr_hit_kind_t dhit = has_durl ? TR_HIT_DIRECT_COPY : TR_HIT_AI_FIX;
            draw_share_action_btn(g, cr, l->direct_copy, &f_btn, pal, has_durl,
                                  has_durl && (now_ms < st->direct_copied_until_ms),
                                  st->has_ai_cli, hovered.kind == dhit, pressed.kind == dhit);

            /* Rotate Token icon button */
            bool rot_hot = (hovered.kind == TR_HIT_DIRECT_ROTATE);
            bool rot_prs = (pressed.kind == TR_HIT_DIRECT_ROTATE);
            fill_stroke_rounded_rect(g, cr, l->direct_rotate.x, l->direct_rotate.y,
                                     l->direct_rotate.w, l->direct_rotate.h, 8.0,
                                     rot_prs ? pal->press : rot_hot ? pal->hover : rgba_with_alpha(pal->fg, 0.05),
                                     rot_hot ? pal->border_strong : pal->border, 1.0);
            draw_icon_refresh(g, cr, l->direct_rotate.x + l->direct_rotate.w * 0.5,
                              l->direct_rotate.y + l->direct_rotate.h * 0.5,
                              rot_hot ? pal->fg : pal->fg_secondary);

            /* Direct QR Code Badge */
            if (st->direct_qr_valid) {
                draw_qr_badge(g, cr, l->direct_qr, st->direct_qr_buf, st->direct_qr_valid,
                              hovered.kind == TR_HIT_DIRECT_QR, pal);
            }
        }
    }

    /* 5. My Devices Section Header (clean — matches macOS & Windows) */
    draw_text_box(g, cr, "My Devices", (double)TR_OUTER_MARGIN + 2.0, l->peers_title_y,
                  180.0, 20.0, &f_section, pal->fg_secondary);

    /* 6. Peers Card */
    draw_card_shadow(g, cr, l->peers_card, (double)TR_CARD_RADIUS, pal->shadow);
    fill_stroke_rounded_rect(g, cr, l->peers_card.x, l->peers_card.y,
                             l->peers_card.w, l->peers_card.h, (double)TR_CARD_RADIUS,
                             pal->surface, pal->border, 1.0);

    g->save(cr);
    path_rounded_rect(g, cr, l->peers_card.x + 1.0, l->peers_card.y + (double)TR_PEERS_PAD_Y,
                      l->peers_card.w - 2.0, l->peers_card.h - 2.0 * (double)TR_PEERS_PAD_Y,
                      (double)TR_CARD_RADIUS - 3.0);
    g->clip(cr);

    if (st->peer_count == 0) {
        tr_text_style_t f_empty = f_hint;
        f_empty.align = TR_PANGO_ALIGN_CENTER;
        draw_text_box(g, cr,
                      st->peers_scanning ? "Scanning devices..." : "No TailRemote devices found",
                      l->peers_card.x + 16.0, l->peers_card.y + l->peers_card.h * 0.5 - 12.0,
                      l->peers_card.w - 32.0, 24.0, &f_empty, pal->fg_muted);
    } else {
        for (size_t i = 0; i < st->peer_count; ++i) {
            const tr_panel_peer_t *peer = &st->peers[i];
            tr_rect_t row = peer_row_rect(l, i, scroll_y);
            if (row.y + row.h < l->peers_card.y || row.y > l->peers_card.y + l->peers_card.h) {
                continue;
            }

            bool row_hot = ((hovered.kind == TR_HIT_PEER_ROW ||
                             hovered.kind == TR_HIT_PEER_NAME ||
                             hovered.kind == TR_HIT_PEER_ACTION) &&
                            hovered.peer_index == (int)i);
            if (row_hot) {
                set_color(g, cr, pal->hover);
                g->rectangle(cr, row.x, row.y, row.w, row.h);
                g->fill(cr);
            }

            if (i > 0) {
                set_color(g, cr, pal->divider);
                g->set_line_width(cr, 1.0);
                g->move_to(cr, row.x + 60.0, row.y + 0.5);
                g->line_to(cr, row.x + row.w - ((double)TR_CARD_PAD - 1.0), row.y + 0.5);
                g->stroke(cr);
            }

            /* 34x34 accent-tinted device icon tile (matches macOS & Windows) */
            double tile_x = row.x + ((double)TR_CARD_PAD - 1.0);
            double tile_y = row.y + (row.h - 34.0) * 0.5;
            fill_stroke_rounded_rect(g, cr, tile_x, tile_y, 34.0, 34.0, 9.0,
                                     peer->online ? pal->accent_bg : rgba_with_alpha(pal->fg, 0.05),
                                     rgba_make(0, 0, 0, 0), 0.0);
            draw_icon_device(g, cr, tile_x + 17.0, tile_y + 17.0, peer->is_desktop,
                             peer->online ? pal->accent_icon : pal->fg_muted);

            bool has_action = peer->online || peer->can_wake;
            tr_rect_t btn = peer_action_btn_rect(&row);
            bool btn_hot = (has_action && hovered.kind == TR_HIT_PEER_ACTION && hovered.peer_index == (int)i);
            bool btn_prs = (has_action && pressed.kind == TR_HIT_PEER_ACTION && pressed.peer_index == (int)i);

            double text_x = row.x + 60.0;
            double text_w = has_action
                ? (btn.x - text_x - 12.0)
                : ((row.x + row.w - ((double)TR_CARD_PAD - 1.0)) - text_x);
            draw_text_box(g, cr, peer->hostname, text_x, row.y + 9.0, text_w, 21.0,
                          &f_peer, peer->online ? pal->fg : pal->fg_secondary);

            bool peer_copied = (now_ms < peer->copied_until_ms);
            bool has_wake_fb = (!peer->online && peer->wake_feedback[0] && now_ms < peer->wake_feedback_until_ms);

            if (peer_copied) {
                g->new_sub_path(cr);
                g->arc(cr, text_x + 3.0, row.y + 38.0, 2.8, 0.0, 2.0 * M_PI);
                set_color(g, cr, pal->emerald);
                g->fill(cr);
                draw_text_box(g, cr, "Copied", text_x + 11.0, row.y + 29.0,
                              text_w - 11.0, 18.0, &f_sub, pal->emerald_fg);
            } else if (has_wake_fb) {
                tr_rgba_t fb_col = peer->wake_feedback_is_err ? pal->warning : pal->emerald_fg;
                g->new_sub_path(cr);
                g->arc(cr, text_x + 3.0, row.y + 38.0, 2.8, 0.0, 2.0 * M_PI);
                set_color(g, cr, fb_col);
                g->fill(cr);
                draw_text_box(g, cr, peer->wake_feedback, text_x + 11.0, row.y + 29.0,
                              text_w - 11.0, 18.0, &f_sub, fb_col);
            } else if (peer->incoming) {
                g->new_sub_path(cr);
                g->arc(cr, text_x + 3.0, row.y + 38.0, 2.8, 0.0, 2.0 * M_PI);
                set_color(g, cr, pal->accent);
                g->fill(cr);
                draw_text_box(g, cr, "Controlling this PC", text_x + 11.0, row.y + 29.0,
                              text_w - 11.0, 18.0, &f_sub, pal->accent_icon);
            } else if (peer->online) {
                int bars = 3;
                if (peer->latency_ms >= 0) {
                    bars = (peer->latency_ms < 60) ? 3 : (peer->latency_ms < 150 ? 2 : 1);
                } else if (peer->is_relayed) {
                    bars = 2;
                }
                tr_rgba_t bar_col = peer->is_relayed ? pal->warning : pal->emerald;
                draw_signal_bars(g, cr, text_x, row.y + 42.5, bars,
                                 bar_col, rgba_with_alpha(pal->fg, 0.18));

                char sub[96];
                if (peer->latency_ms >= 0 && peer->is_relayed && peer->relay[0]) {
                    snprintf(sub, sizeof(sub), "%d ms · DERP (%s)", peer->latency_ms, peer->relay);
                } else if (peer->latency_ms >= 0) {
                    snprintf(sub, sizeof(sub), "%d ms", peer->latency_ms);
                } else if (peer->is_relayed && peer->relay[0]) {
                    snprintf(sub, sizeof(sub), "DERP (%s)", peer->relay);
                } else {
                    snprintf(sub, sizeof(sub), "Online");
                }
                double sub_x = text_x + 15.0;
                double sub_avail = text_w - 15.0;
                if (peer->is_relayed) {
                    double stw = 0.0, sth = 0.0;
                    double max_sw = sub_avail - 16.0;
                    if (max_sw < 30.0) max_sw = 30.0;
                    measure_text(g, cr, sub, &f_sub, max_sw, &stw, &sth);
                    draw_text_box(g, cr, sub, sub_x, row.y + 29.0, max_sw, 18.0, &f_sub, pal->warning);
                    draw_icon_question_circle(g, cr, sub_x + stw + 9.0, row.y + 38.0, pal->warning);
                } else {
                    draw_text_box(g, cr, sub, sub_x, row.y + 29.0, sub_avail, 18.0,
                                  &f_sub, pal->fg_secondary);
                }
            } else {
                char off_sub[64];
                if (peer->last_seen_epoch > 0) {
                    int64_t now_sec = (int64_t)time(NULL);
                    int64_t elapsed = now_sec > peer->last_seen_epoch ? (now_sec - peer->last_seen_epoch) : 0;
                    if (elapsed < 60) {
                        snprintf(off_sub, sizeof(off_sub), "Offline · just now");
                    } else if (elapsed < 3600) {
                        snprintf(off_sub, sizeof(off_sub), "Offline · %lldm ago", (long long)(elapsed / 60));
                    } else if (elapsed < 86400) {
                        snprintf(off_sub, sizeof(off_sub), "Offline · %lldh ago", (long long)(elapsed / 3600));
                    } else {
                        snprintf(off_sub, sizeof(off_sub), "Offline · %lldd ago", (long long)(elapsed / 86400));
                    }
                } else {
                    snprintf(off_sub, sizeof(off_sub), "Offline");
                }
                g->new_sub_path(cr);
                g->arc(cr, text_x + 3.0, row.y + 38.0, 2.8, 0.0, 2.0 * M_PI);
                set_color(g, cr, pal->fg_muted);
                g->fill(cr);
                draw_text_box(g, cr, off_sub, text_x + 11.0, row.y + 29.0,
                              text_w - 11.0, 18.0, &f_sub, pal->fg_muted);
            }

            if (peer->online) {
                bool connecting = (now_ms < peer->connecting_until_ms);
                tr_rgba_t pbg = connecting ? pal->surface_alt
                              : btn_prs    ? pal->btn_secondary_press
                              : btn_hot    ? pal->btn_secondary_hover
                                           : pal->btn_secondary;
                tr_rgba_t pbd = (btn_hot && !connecting) ? pal->border_strong : pal->btn_secondary_border;
                tr_rgba_t pfg = connecting ? pal->fg_secondary : pal->btn_secondary_fg;
                const char *plabel = connecting ? "Connecting..." : (peer->viewing ? "Show" : "Connect");
                fill_stroke_rounded_rect(g, cr, btn.x, btn.y, btn.w, btn.h, 8.0, pbg, pbd, 1.0);
                draw_text_box(g, cr, plabel, btn.x, btn.y, btn.w, btn.h, &f_pbtn, pfg);
            } else if (peer->can_wake) {
                bool waking = (now_ms < peer->waking_until_ms);
                tr_rgba_t wbg = waking  ? pal->surface_alt
                              : btn_prs ? pal->btn_secondary_press
                              : btn_hot ? pal->btn_secondary_hover
                                        : pal->btn_secondary;
                tr_rgba_t wbd = (btn_hot && !waking) ? pal->border_strong : pal->btn_secondary_border;
                fill_stroke_rounded_rect(g, cr, btn.x, btn.y, btn.w, btn.h, 8.0, wbg, wbd, 1.0);
                draw_text_box(g, cr, waking ? "Waking..." : "Wake", btn.x, btn.y, btn.w, btn.h,
                              &f_pbtn, waking ? pal->fg_secondary : pal->btn_secondary_fg);
            }
        }

        /* Subtle overlay scroll indicator if list overflows */
        double max_sc = max_peers_scroll(l, st->peer_count);
        if (max_sc > 0.5) {
            double total_h = (double)st->peer_count * (double)TR_PEER_ROW_H;
            double thumb_h = (l->peers_card.h / total_h) * (l->peers_card.h - 12.0);
            if (thumb_h < 24.0) thumb_h = 24.0;
            double frac = scroll_y / max_sc;
            double thumb_y = l->peers_card.y + 6.0 + frac * (l->peers_card.h - 12.0 - thumb_h);
            path_rounded_rect(g, cr, l->peers_card.x + l->peers_card.w - 5.5, thumb_y, 3.5, thumb_h, 1.75);
            set_color(g, cr, rgba_with_alpha(pal->fg, 0.24));
            g->fill(cr);
        }
    }
    g->restore(cr);

    /* 7. Refined Subtle Footer Bar: Left muted version | Right Launch at Login */
    set_color(g, cr, rgba_with_alpha(pal->fg, pal->is_light ? 0.08 : 0.06));
    g->set_line_width(cr, 1.0);
    g->move_to(cr, (double)TR_OUTER_MARGIN, l->footer.y + 0.5);
    g->line_to(cr, (double)l->width - (double)TR_OUTER_MARGIN, l->footer.y + 0.5);
    g->stroke(cr);

    {
        bool ver_hot = (hovered.kind == TR_HIT_FOOTER_VERSION);
        bool ver_prs = (pressed.kind == TR_HIT_FOOTER_VERSION);
        if (ver_hot || ver_prs) {
            fill_stroke_rounded_rect(g, cr, l->footer_version.x, l->footer_version.y,
                                     l->footer_version.w, l->footer_version.h, 6.0,
                                     ver_prs ? pal->press : pal->hover,
                                     rgba_make(0, 0, 0, 0), 0.0);
        }
        char ver_str[72];
        snprintf(ver_str, sizeof(ver_str), "v%s", st->version[0] ? st->version : TAILREMOTE_VERSION);
        draw_text_box(g, cr, ver_str, (double)TR_OUTER_MARGIN, l->footer_version.y,
                      l->footer_version.w, l->footer_version.h,
                      &f_ver, ver_hot ? pal->fg_secondary : pal->fg_muted);

        bool login_hot = (hovered.kind == TR_HIT_LAUNCH_LOGIN);
        double login_tw = 0.0, login_th = 0.0;
        measure_text(g, cr, "Launch at Login", &f_footer, 200.0, &login_tw, &login_th);
        double right_edge = (double)l->width - (double)TR_OUTER_MARGIN;
        double label_x = right_edge - login_tw;
        l->launch_login_box.x = floor(label_x - 8.0 - l->launch_login_box.w);
        l->launch_login_hit.x = l->launch_login_box.x;
        l->launch_login_hit.w = right_edge - l->launch_login_hit.x;
        draw_checkbox(g, cr, l->launch_login_box, st->launch_at_login, login_hot, pal);
        draw_text_box(g, cr, "Launch at Login",
                      label_x, l->footer.y,
                      login_tw + 2.0, l->footer.h,
                      &f_footer, login_hot ? pal->fg : pal->fg_secondary);
    }

    /* 8. Subtle toast overlay if active */
    if (st->toast_text[0] && now_ms < st->toast_until_ms) {
        double tw = 0.0, th = 0.0;
        measure_text(g, cr, st->toast_text, &f_pill, 280.0, &tw, &th);
        double box_w = tw + 24.0;
        double box_h = 28.0;
        double box_x = ((double)l->width - box_w) * 0.5;
        double box_y = l->footer.y - box_h - 10.0;
        fill_stroke_rounded_rect(g, cr, box_x, box_y, box_w, box_h, 14.0,
                                 pal->fg, rgba_make(0, 0, 0, 0), 0.0);
        tr_text_style_t f_toast = f_pill;
        f_toast.align = TR_PANGO_ALIGN_CENTER;
        draw_text_box(g, cr, st->toast_text, box_x, box_y, box_w, box_h, &f_toast, pal->bg);
    }

    /* Crisp 1px outer frame hairline */
    set_color(g, cr, rgba_with_alpha(pal->fg, pal->is_light ? 0.14 : 0.12));
    g->set_line_width(cr, 1.0);
    g->rectangle(cr, 0.5, 0.5, (double)l->width - 1.0, (double)l->height - 1.0);
    g->stroke(cr);

    g->restore(cr);
}

/* ============================================================================
 * Headless 2x HiDPI Preview Renderer (--render-preview)
 * ============================================================================ */

int tr_panel_render_preview(const tr_panel_config_t *cfg) {
    if (!cfg || !cfg->render_preview_path || !cfg->render_preview_path[0]) {
        fprintf(stderr, "Missing output path for --render-preview\n");
        return 1;
    }

    tr_gfx_t gfx;
    if (!tr_gfx_load(&gfx)) {
        fprintf(stderr, "Cannot render preview: libcairo.so.2 is not installed.\n");
        return 1;
    }

    int scale = (cfg->preview_scale >= 1 && cfg->preview_scale <= 4) ? cfg->preview_scale : 2;
    int w = TR_PANEL_DEFAULT_W;
    int h = TR_PANEL_DEFAULT_H;

    tr_omarchy_theme_t theme;
    memset(&theme, 0, sizeof(theme));
    if (cfg->theme_path && cfg->theme_path[0]) {
        if (!tr_omarchy_read_theme_file(cfg->theme_path, NULL, &theme)) {
            fprintf(stderr, "Warning: failed to parse theme file '%s', using default dark palette.\n",
                    cfg->theme_path);
        }
    } else {
        (void)tr_omarchy_read_theme(&theme);
    }

    tr_palette_t pal;
    build_palette(&theme, &pal);

    tr_panel_state_t st;
    populate_preview_state(&st);

    tr_layout_t layout;
    compute_layout(w, h, &st, &layout);

    cairo_surface_t *surf = gfx.image_surface_create(TR_CAIRO_FORMAT_ARGB32, w * scale, h * scale);
    if (!surf) {
        tr_gfx_unload(&gfx);
        fprintf(stderr, "Failed to allocate Cairo image surface.\n");
        return 1;
    }
    cairo_t *cr = gfx.create(surf);
    if (!cr) {
        gfx.surface_destroy(surf);
        tr_gfx_unload(&gfx);
        return 1;
    }

    tr_hit_t none = { TR_HIT_NONE, -1 };
    render_panel(&gfx, cr, scale, &layout, &pal, &st, 0.0, none, none, monotonic_ms());
    gfx.surface_flush(surf);

    int status = gfx.surface_write_to_png(surf, cfg->render_preview_path);
    gfx.destroy(cr);
    gfx.surface_destroy(surf);
    tr_gfx_unload(&gfx);

    if (status != TR_CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "Failed to write preview PNG to %s (cairo status=%d)\n",
                cfg->render_preview_path, status);
        return 1;
    }
    printf("Rendered %dx%d (%dx HiDPI) preview -> %s (theme: %s)\n",
           w * scale, h * scale, scale, cfg->render_preview_path,
           pal.omarchy_detected ? pal.theme_name : "TailRemote Dark");
    return 0;
}

/* ============================================================================
 * Native Wayland Client + Double-Buffered HiDPI SHM + inotify Theme Sync
 * ============================================================================ */

typedef struct {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int phys_w;
    int phys_h;
    bool busy;
} tr_shm_buf_t;

typedef struct {
    struct wl_output *output;
    uint32_t name;
    int scale;
} tr_output_info_t;

typedef struct {
    tr_gfx_t gfx;
    tr_panel_config_t cfg;

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;

    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *xdg_toplevel;

    struct wl_cursor_theme *cursor_theme;
    struct wl_surface *cursor_surface;
    uint32_t pointer_enter_serial;
    bool cursor_is_pointer;

    tr_output_info_t outputs[8];
    size_t output_count;
    int scale;

    tr_shm_buf_t bufs[2];
    int width;
    int height;
    bool configured;
    bool running;
    bool dirty;

    /* Input state */
    double ptr_x;
    double ptr_y;
    bool ptr_inside;
    double scroll_y;
    tr_hit_t hovered;
    tr_hit_t pressed;
    uint32_t kbd_mods;

    /* Live Omarchy theme inotify */
    int inotify_fd;
    int wd_current;
    int wd_theme;
    char config_base[PATH_MAX];

    /* UI state */
    tr_omarchy_theme_t theme;
    tr_palette_t pal;
    tr_panel_state_t state;
    tr_layout_t layout;
    int64_t last_refresh_ms;

    /* Async peer discovery (/api/device probing via dlopen libcurl) */
    tr_curl_t curl;
    pthread_t probe_thread;
    pthread_mutex_t probe_mu;
    bool probe_mu_init;
    atomic_bool probe_stop;
    bool probe_thread_active;
    bool probe_done;
    bool probe_has_result;
    tr_panel_peer_t probe_result[TR_TS_MAX_PEERS];
    size_t probe_result_count;
    int64_t next_probe_ms;

    /* Non-blocking wl-copy / AI helper child watchers */
    struct {
        pid_t pid;
        int kind;
        uint32_t gen;
        char peer_id[128];
        int64_t deadline_ms;
    } pending_clips[4];

    struct {
        bool active;
        uint32_t gen;
        bool copy_done;
        bool copy_ok;
        bool term_done;
        bool term_ok;
        char cli[32];
    } pending_ai_fix;
} tr_wl_panel_t;

enum {
    TR_CLIP_OP_NONE = 0,
    TR_CLIP_OP_SHARE_URL = 1,
    TR_CLIP_OP_DIRECT_URL = 2,
    TR_CLIP_OP_PEER_URL = 3,
    TR_CLIP_OP_AI_COPY = 4,
    TR_CLIP_OP_AI_TERM = 5,
    TR_CLIP_TIMEOUT_MS = 2000,
};

static void *peer_probe_worker(void *arg) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)arg;
    tr_panel_peer_t found[TR_TS_MAX_PEERS];
    size_t count = probe_peers_discover(&p->curl, &p->probe_stop, found, TR_TS_MAX_PEERS);

    pthread_mutex_lock(&p->probe_mu);
    if (!atomic_load(&p->probe_stop)) {
        if (count > TR_TS_MAX_PEERS) count = TR_TS_MAX_PEERS;
        if (count > 0) {
            memcpy(p->probe_result, found, count * sizeof(tr_panel_peer_t));
        }
        p->probe_result_count = count;
        p->probe_has_result = true;
    }
    p->probe_done = true;
    pthread_mutex_unlock(&p->probe_mu);
    return NULL;
}

static void start_peer_probe_async(tr_wl_panel_t *p) {
    if (p->cfg.fuzz_steps > 0 || !p->probe_mu_init) return;
    if (p->probe_thread_active) {
        pthread_mutex_lock(&p->probe_mu);
        bool finished = p->probe_done;
        pthread_mutex_unlock(&p->probe_mu);
        if (!finished) return;
        pthread_join(p->probe_thread, NULL);
        p->probe_thread_active = false;
    }
    pthread_mutex_lock(&p->probe_mu);
    p->probe_done = false;
    p->probe_has_result = false;
    pthread_mutex_unlock(&p->probe_mu);
    atomic_store(&p->probe_stop, false);
    if (pthread_create(&p->probe_thread, NULL, peer_probe_worker, p) == 0) {
        p->probe_thread_active = true;
        if (p->state.peer_count == 0) {
            p->state.peers_scanning = true;
            p->dirty = true;
        }
    }
}

static void poll_peer_probe_result(tr_wl_panel_t *p) {
    if (!p->probe_thread_active || !p->probe_mu_init) return;
    bool done = false;
    bool has_res = false;
    tr_panel_peer_t fresh[TR_TS_MAX_PEERS];
    size_t fresh_count = 0;

    pthread_mutex_lock(&p->probe_mu);
    done = p->probe_done;
    has_res = p->probe_has_result;
    if (has_res) {
        fresh_count = p->probe_result_count;
        if (fresh_count > TR_TS_MAX_PEERS) fresh_count = TR_TS_MAX_PEERS;
        if (fresh_count > 0) {
            memcpy(fresh, p->probe_result, fresh_count * sizeof(tr_panel_peer_t));
        }
        p->probe_has_result = false;
    }
    pthread_mutex_unlock(&p->probe_mu);

    if (done) {
        pthread_join(p->probe_thread, NULL);
        p->probe_thread_active = false;
        p->state.peers_scanning = false;
        if (has_res) {
            merge_probed_peers(&p->state, fresh, fresh_count);
            if (p->pressed.kind == TR_HIT_PEER_ACTION ||
                p->pressed.kind == TR_HIT_PEER_NAME ||
                p->pressed.kind == TR_HIT_PEER_ROW) {
                p->pressed.kind = TR_HIT_NONE;
                p->pressed.peer_index = -1;
            }
            if (p->hovered.kind == TR_HIT_PEER_ACTION ||
                p->hovered.kind == TR_HIT_PEER_NAME ||
                p->hovered.kind == TR_HIT_PEER_ROW) {
                p->hovered.kind = TR_HIT_NONE;
                p->hovered.peer_index = -1;
            }
            double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
            if (p->scroll_y > max_sc) p->scroll_y = max_sc;
        }
        p->next_probe_ms = monotonic_ms() + 8000;
        p->dirty = true;
    }
}

static volatile sig_atomic_t g_panel_stop = 0;

static void on_panel_signal(int sig) {
    (void)sig;
    g_panel_stop = 1;
}

static void shm_buf_destroy(tr_shm_buf_t *b) {
    if (b->buffer) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
    if (b->data && b->size > 0) {
        munmap(b->data, b->size);
        b->data = NULL;
        b->size = 0;
    }
    b->phys_w = 0;
    b->phys_h = 0;
    b->busy = false;
}

static void on_buffer_release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    tr_shm_buf_t *b = (tr_shm_buf_t *)data;
    b->busy = false;
}

static const struct wl_buffer_listener g_buffer_listener = {
    .release = on_buffer_release,
};

static int create_shm_fd(size_t size) {
    int fd = -1;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "tailremote-panel", 1U /* MFD_CLOEXEC */);
#endif
    if (fd < 0) {
        char name[64];
        snprintf(name, sizeof(name), "/tailremote-panel-%d-%ld", (int)getpid(), (long)monotonic_ms());
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            shm_unlink(name);
            int flags = fcntl(fd, F_GETFD, 0);
            if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool shm_buf_ensure(tr_wl_panel_t *p, tr_shm_buf_t *b, int phys_w, int phys_h) {
    if (b->buffer && b->phys_w == phys_w && b->phys_h == phys_h) {
        return true;
    }
    shm_buf_destroy(b);

    int stride = phys_w * 4;
    size_t size = (size_t)stride * (size_t)phys_h;
    int fd = create_shm_fd(size);
    if (fd < 0) return false;

    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return false;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(p->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(mem, size);
        return false;
    }

    b->buffer = wl_shm_pool_create_buffer(pool, 0, phys_w, phys_h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!b->buffer) {
        munmap(mem, size);
        return false;
    }

    wl_buffer_add_listener(b->buffer, &g_buffer_listener, b);
    b->data = (uint8_t *)mem;
    b->size = size;
    b->phys_w = phys_w;
    b->phys_h = phys_h;
    b->busy = false;
    return true;
}

static void update_cursor_shape(tr_wl_panel_t *p, bool pointer_hand) {
    if (!p->pointer || !p->gfx.has_wlcursor || !p->cursor_theme || !p->cursor_surface) {
        return;
    }
    if (p->cursor_is_pointer == pointer_hand) {
        return;
    }
    p->cursor_is_pointer = pointer_hand;
    const char *name = pointer_hand ? "pointer" : "default";
    struct wl_cursor *cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, name);
    if (!cur && pointer_hand) {
        cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, "hand2");
    }
    if (!cur && !pointer_hand) {
        cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, "left_ptr");
    }
    if (!cur || cur->image_count == 0) return;

    struct wl_cursor_image *img = cur->images[0];
    struct wl_buffer *buf = p->gfx.wl_cursor_image_get_buffer(img);
    if (!buf) return;

    wl_pointer_set_cursor(p->pointer, p->pointer_enter_serial, p->cursor_surface,
                          (int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
    wl_surface_attach(p->cursor_surface, buf, 0, 0);
    wl_surface_damage(p->cursor_surface, 0, 0, (int32_t)img->width, (int32_t)img->height);
    wl_surface_commit(p->cursor_surface);
}

static void show_toast(tr_wl_panel_t *p, const char *msg, int64_t duration_ms) {
    snprintf(p->state.toast_text, sizeof(p->state.toast_text), "%s", msg);
    p->state.toast_until_ms = monotonic_ms() + duration_ms;
    p->dirty = true;
}

static void panel_finalize_ai_fix(tr_wl_panel_t *p) {
    if (!p->pending_ai_fix.active ||
        !p->pending_ai_fix.copy_done ||
        !p->pending_ai_fix.term_done) {
        return;
    }
    p->pending_ai_fix.active = false;
    if (p->pending_ai_fix.term_ok) {
        char toast[96];
        snprintf(toast, sizeof(toast), "Opened %s to troubleshoot",
                 p->pending_ai_fix.cli[0] ? p->pending_ai_fix.cli : "AI CLI");
        show_toast(p, toast, 2400);
    } else if (p->pending_ai_fix.copy_ok) {
        show_toast(p, "Copied prompt for AI", 2400);
    } else {
        show_toast(p, "Clipboard copy failed", 2400);
    }
}

static void panel_track_clip_copy(tr_wl_panel_t *p, pid_t pid, int kind,
                                  uint32_t gen, const char *peer_id) {
    if (!p || pid <= 0) return;
    int slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (p->pending_clips[i].pid <= 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < 4; ++i) {
            if (gen != 0 && p->pending_clips[i].gen == gen) continue;
            if (slot < 0 || p->pending_clips[i].deadline_ms < p->pending_clips[slot].deadline_ms) {
                slot = i;
            }
        }
        if (slot < 0) slot = 0;
        int evicted_kind = p->pending_clips[slot].kind;
        uint32_t evicted_gen = p->pending_clips[slot].gen;
        int st = 0;
        (void)kill(p->pending_clips[slot].pid, SIGKILL);
        while (waitpid(p->pending_clips[slot].pid, &st, 0) < 0 && errno == EINTR) {}
        p->pending_clips[slot].pid = 0;
        if (p->pending_ai_fix.active && evicted_gen == p->pending_ai_fix.gen) {
            if (evicted_kind == TR_CLIP_OP_AI_COPY) {
                p->pending_ai_fix.copy_done = true;
                p->pending_ai_fix.copy_ok = false;
                panel_finalize_ai_fix(p);
            } else if (evicted_kind == TR_CLIP_OP_AI_TERM) {
                p->pending_ai_fix.term_done = true;
                p->pending_ai_fix.term_ok = false;
                panel_finalize_ai_fix(p);
            }
        }
    }
    p->pending_clips[slot].pid = pid;
    p->pending_clips[slot].kind = kind;
    p->pending_clips[slot].gen = gen;
    if (peer_id && peer_id[0]) {
        snprintf(p->pending_clips[slot].peer_id, sizeof(p->pending_clips[slot].peer_id), "%s", peer_id);
    } else {
        p->pending_clips[slot].peer_id[0] = '\0';
    }
    p->pending_clips[slot].deadline_ms = monotonic_ms() + TR_CLIP_TIMEOUT_MS;
}

static void panel_apply_clip_result(tr_wl_panel_t *p, int kind, uint32_t gen,
                                    const char *peer_id, bool ok, int64_t now) {
    if (kind == TR_CLIP_OP_AI_COPY || kind == TR_CLIP_OP_AI_TERM) {
        if (!p->pending_ai_fix.active || p->pending_ai_fix.gen != gen) return;
        if (kind == TR_CLIP_OP_AI_COPY) {
            p->pending_ai_fix.copy_done = true;
            p->pending_ai_fix.copy_ok = ok;
        } else {
            p->pending_ai_fix.term_done = true;
            p->pending_ai_fix.term_ok = ok;
        }
        panel_finalize_ai_fix(p);
        return;
    }
    if (!ok) {
        show_toast(p, "Clipboard copy failed", 2200);
        return;
    }
    if (kind == TR_CLIP_OP_SHARE_URL) {
        p->state.copied_until_ms = now + 1600;
        p->dirty = true;
    } else if (kind == TR_CLIP_OP_DIRECT_URL) {
        p->state.direct_copied_until_ms = now + 1600;
        p->dirty = true;
    } else if (kind == TR_CLIP_OP_PEER_URL) {
        if (peer_id && peer_id[0]) {
            for (size_t i = 0; i < p->state.peer_count; ++i) {
                if (strcmp(p->state.peers[i].id, peer_id) == 0) {
                    p->state.peers[i].copied_until_ms = now + 1600;
                    p->dirty = true;
                    break;
                }
            }
        }
    }
}

static void poll_pending_clips(tr_wl_panel_t *p, int64_t now, bool *any_pending) {
    for (int i = 0; i < 4; ++i) {
        pid_t pid = p->pending_clips[i].pid;
        if (pid <= 0) continue;

        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == 0) {
            if (now >= p->pending_clips[i].deadline_ms) {
                (void)kill(pid, SIGKILL);
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                int kind = p->pending_clips[i].kind;
                uint32_t gen = p->pending_clips[i].gen;
                char peer_id[128];
                snprintf(peer_id, sizeof(peer_id), "%s", p->pending_clips[i].peer_id);
                p->pending_clips[i].pid = -1;
                p->pending_clips[i].kind = TR_CLIP_OP_NONE;
                p->pending_clips[i].peer_id[0] = '\0';
                panel_apply_clip_result(p, kind, gen, peer_id, false, now);
            } else if (any_pending) {
                *any_pending = true;
            }
            continue;
        }
        if (r < 0 && errno == EINTR) {
            if (any_pending) *any_pending = true;
            continue;
        }

        bool ok = (r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        int kind = p->pending_clips[i].kind;
        uint32_t gen = p->pending_clips[i].gen;
        char peer_id[128];
        snprintf(peer_id, sizeof(peer_id), "%s", p->pending_clips[i].peer_id);
        p->pending_clips[i].pid = -1;
        p->pending_clips[i].kind = TR_CLIP_OP_NONE;
        p->pending_clips[i].peer_id[0] = '\0';
        panel_apply_clip_result(p, kind, gen, peer_id, ok, now);
    }
}

static void cleanup_pending_clips(tr_wl_panel_t *p) {
    for (int i = 0; i < 4; ++i) {
        pid_t pid = p->pending_clips[i].pid;
        if (pid <= 0) continue;
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == 0) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        p->pending_clips[i].pid = -1;
        p->pending_clips[i].kind = TR_CLIP_OP_NONE;
    }
}

static void action_ai_fix(tr_wl_panel_t *p) {
    const char *ts_status = p->state.network_error[0] ? p->state.network_error
                          : p->state.url[0]           ? p->state.url
                                                      : "not connected";
    char prompt[1024];
    snprintf(prompt, sizeof(prompt),
             "Help me troubleshoot TailRemote on KDE Plasma (SteamOS) (host: %s). "
             "Status: Tailscale=%s; tailremote host=%s%s%s. "
             "Please help get Tailscale (tailscale up / serve), hardware video encoding "
             "(NVENC / VA-API), and the portal ScreenCast capture working cleanly.",
             p->state.hostname[0] ? p->state.hostname : "linux-host",
             ts_status,
             p->state.host_running ? "reachable" : "not reachable",
             p->state.direct_error[0] ? "; directError=" : "",
             p->state.direct_error[0] ? p->state.direct_error : "");

    char cli[32] = { 0 };
    pid_t copy_pid = -1;
    pid_t helper_pid = -1;
    (void)tr_omarchy_launch_ai_fix_async(prompt, cli, sizeof(cli), &copy_pid, &helper_pid);
    if (copy_pid <= 0 && helper_pid <= 0) {
        show_toast(p, "Install wl-clipboard to copy", 2400);
        return;
    }

    uint32_t gen = p->pending_ai_fix.gen + 1;
    p->pending_ai_fix.active = true;
    p->pending_ai_fix.gen = gen;
    p->pending_ai_fix.copy_done = (copy_pid <= 0);
    p->pending_ai_fix.copy_ok = false;
    p->pending_ai_fix.term_done = (helper_pid <= 0);
    p->pending_ai_fix.term_ok = false;
    snprintf(p->pending_ai_fix.cli, sizeof(p->pending_ai_fix.cli), "%s", cli);

    if (copy_pid > 0) {
        panel_track_clip_copy(p, copy_pid, TR_CLIP_OP_AI_COPY, gen, NULL);
    }
    if (helper_pid > 0) {
        panel_track_clip_copy(p, helper_pid, TR_CLIP_OP_AI_TERM, gen, NULL);
    }
}

static void action_copy_url(tr_wl_panel_t *p) {
    if (!p->state.url[0]) {
        show_toast(p, "No Share URL available", 1800);
        return;
    }
    pid_t pid = tr_omarchy_copy_text_spawn(p->state.url);
    if (pid > 0) {
        panel_track_clip_copy(p, pid, TR_CLIP_OP_SHARE_URL, 0, NULL);
    } else {
        show_toast(p, "Install wl-clipboard to copy", 2200);
    }
}

static void action_copy_direct_url(tr_wl_panel_t *p) {
    if (!p->state.direct_url[0]) {
        show_toast(p, "No Direct Network URL available", 1800);
        return;
    }
    pid_t pid = tr_omarchy_copy_text_spawn(p->state.direct_url);
    if (pid > 0) {
        panel_track_clip_copy(p, pid, TR_CLIP_OP_DIRECT_URL, 0, NULL);
    } else {
        show_toast(p, "Install wl-clipboard to copy", 2200);
    }
}

static bool post_local_direct(uint16_t port, const char *json_body, tr_panel_state_t *st) {
    if (port == 0) return false;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    if (poll(&pfd, 1, 300) <= 0) {
        close(fd);
        return false;
    }
    int so_err = 0;
    socklen_t so_len = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
        close(fd);
        return false;
    }

    size_t blen = strlen(json_body);
    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "POST /api/direct HTTP/1.1\r\n"
                        "Host: 127.0.0.1:%u\r\n"
                        "Origin: http://127.0.0.1:%u\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n%s",
                        (unsigned)port, (unsigned)port, blen, json_body);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) ||
        send(fd, req, (size_t)rlen, MSG_NOSIGNAL) != rlen) {
        close(fd);
        return false;
    }

    char buf[4096];
    size_t total = 0;
    int64_t deadline = monotonic_ms() + 500;
    while (total + 1 < sizeof(buf)) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) break;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, (int)rem) <= 0) break;
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';

    if (strncmp(buf, "HTTP/1.1 200", 12) != 0 && strncmp(buf, "HTTP/1.0 200", 12) != 0) {
        return false;
    }
    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) return false;
    body += 4;
    tr_jv_t *root = tr_json_parse(body, total - (size_t)(body - buf));
    if (!root || !tr_jv_is_obj(root)) {
        tr_json_free(root);
        return false;
    }
    st->direct_enabled = tr_jv_bool(tr_jv_get(root, "enabled"), false);
    int64_t dp = tr_jv_i64(tr_jv_get(root, "port"), 7444);
    if (dp > 0 && dp <= 65535) st->direct_port = (uint16_t)dp;
    const char *dtok = tr_jv_str(tr_jv_get(root, "token"), NULL);
    if (dtok) snprintf(st->direct_token, sizeof(st->direct_token), "%s", dtok);
    tr_json_free(root);
    return true;
}

static void action_toggle_direct(tr_wl_panel_t *p) {
    if (!p->state.host_running || p->state.host_port == 0) {
        show_toast(p, "Start TailRemote host to enable Direct Network", 2200);
        return;
    }
    bool next = !p->state.direct_enabled;
    const char *payload = next ? "{\"enabled\":true}" : "{\"enabled\":false}";
    if (!post_local_direct(p->state.host_port, payload, &p->state)) {
        show_toast(p, "Failed to update Direct Network listener", 2200);
        return;
    }
    if (p->state.direct_enabled && p->state.direct_addr_count == 0) {
        p->state.direct_addr_count = tr_tailscale_local_ipv4s(p->state.direct_addrs, 8);
    }
    update_direct_url_and_qr(&p->state);
    compute_layout(p->width, p->height, &p->state, &p->layout);
    double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
    if (p->scroll_y > max_sc) p->scroll_y = max_sc;
    p->dirty = true;
}

static void action_cycle_direct_addr(tr_wl_panel_t *p) {
    if (p->state.direct_addr_count <= 1) return;
    p->state.direct_addr_index = (p->state.direct_addr_index + 1) % p->state.direct_addr_count;
    update_direct_url_and_qr(&p->state);
    p->dirty = true;
}

static void action_rotate_direct_token(tr_wl_panel_t *p) {
    if (!p->state.host_running || p->state.host_port == 0) {
        show_toast(p, "TailRemote host is not running", 2000);
        return;
    }
    if (!post_local_direct(p->state.host_port, "{\"rotate\":true}", &p->state)) {
        show_toast(p, "Failed to rotate Direct Network token", 2000);
        return;
    }
    update_direct_url_and_qr(&p->state);
    show_toast(p, "Direct Network token rotated", 1600);
}

static void action_toggle_launch_at_login(tr_wl_panel_t *p) {
    bool next = !p->state.launch_at_login;
    if (autostart_set_enabled(next)) {
        p->state.launch_at_login = next;
        p->dirty = true;
    } else {
        show_toast(p, "Could not update autostart entry", 2000);
    }
}

static void action_peer_copy_url(tr_wl_panel_t *p, int idx) {
    if (idx < 0 || (size_t)idx >= p->state.peer_count) return;
    tr_panel_peer_t *peer = &p->state.peers[idx];
    if (!peer->url[0]) return;
    pid_t pid = tr_omarchy_copy_text_spawn(peer->url);
    if (pid > 0) {
        panel_track_clip_copy(p, pid, TR_CLIP_OP_PEER_URL, 0, peer->id);
    } else {
        show_toast(p, "Install wl-clipboard to copy", 2200);
    }
}

static void action_peer_click(tr_wl_panel_t *p, int idx) {
    if (idx < 0 || (size_t)idx >= p->state.peer_count) return;
    tr_panel_peer_t *peer = &p->state.peers[idx];
    int64_t now = monotonic_ms();
    if (peer->online && peer->url[0]) {
        if (now < peer->connecting_until_ms) return;
        peer->connecting_until_ms = now + 2200;
        launch_peer_url(peer->url);
        p->dirty = true;
    } else if (!peer->online && peer->can_wake) {
        if (now < peer->waking_until_ms) return;
        peer->wake_feedback[0] = '\0';
        peer->wake_feedback_until_ms = 0;
        if (p->cfg.fuzz_steps > 0) {
            snprintf(peer->pending_wake_feedback, sizeof(peer->pending_wake_feedback), "Wake signal sent");
            peer->pending_wake_is_err = false;
            peer->waking_until_ms = now + 1100;
        } else {
            tr_lan_iface_t lans[16];
            size_t lan_n = tr_wol_active_lan_interfaces(lans, 16);
            char last_err[128] = { 0 };
            size_t sent_ok = 0;
            for (size_t li = 0; li < peer->wol_lan_count && li < TR_PEER_MAX_WOL_LANS; ++li) {
                if (!peer->wol_lans[li].mac[0]) continue;
                const char *bcast = peer->wol_lans[li].broadcast[0]
                    ? peer->wol_lans[li].broadcast
                    : "255.255.255.255";
                char err[128] = { 0 };
                int http_st = 0;
                if (tr_wol_send_magic_packet(peer->wol_lans[li].mac, bcast, lans, lan_n,
                                             err, sizeof(err), &http_st) == 0) {
                    sent_ok++;
                } else if (err[0]) {
                    snprintf(last_err, sizeof(last_err), "%s", err);
                }
            }
            if (sent_ok > 0) {
                snprintf(peer->pending_wake_feedback, sizeof(peer->pending_wake_feedback), "Wake signal sent");
                peer->pending_wake_is_err = false;
            } else {
                snprintf(peer->pending_wake_feedback, sizeof(peer->pending_wake_feedback), "%s",
                         last_err[0] ? last_err : "Wake failed");
                peer->pending_wake_is_err = true;
            }
            peer->waking_until_ms = now + 600;
        }
        p->dirty = true;
    }
}

static void handle_click(tr_wl_panel_t *p, tr_hit_t hit) {
    switch (hit.kind) {
    case TR_HIT_CLOSE_BTN:
        p->running = false;
        break;
    case TR_HIT_TAB_TAILSCALE:
        if (p->state.share_tab != TR_TAB_TAILSCALE) {
            p->state.share_tab = TR_TAB_TAILSCALE;
            compute_layout(p->width, p->height, &p->state, &p->layout);
            double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
            if (p->scroll_y > max_sc) p->scroll_y = max_sc;
            p->dirty = true;
        }
        break;
    case TR_HIT_TAB_DIRECT:
        if (p->state.share_tab != TR_TAB_DIRECT) {
            p->state.share_tab = TR_TAB_DIRECT;
            compute_layout(p->width, p->height, &p->state, &p->layout);
            double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
            if (p->scroll_y > max_sc) p->scroll_y = max_sc;
            p->dirty = true;
        }
        break;
    case TR_HIT_COPY_BTN:
    case TR_HIT_QR_BADGE:
        action_copy_url(p);
        break;
    case TR_HIT_AI_FIX:
        action_ai_fix(p);
        break;
    case TR_HIT_DIRECT_TOGGLE:
        action_toggle_direct(p);
        break;
    case TR_HIT_DIRECT_ADDR:
        action_cycle_direct_addr(p);
        break;
    case TR_HIT_DIRECT_COPY:
    case TR_HIT_DIRECT_QR:
        action_copy_direct_url(p);
        break;
    case TR_HIT_DIRECT_ROTATE:
        action_rotate_direct_token(p);
        break;
    case TR_HIT_FOOTER_VERSION: {
        char msg[96];
        snprintf(msg, sizeof(msg), "TailRemote v%s — Up to date",
                 p->state.version[0] ? p->state.version : TAILREMOTE_VERSION);
        show_toast(p, msg, 1800);
        break;
    }
    case TR_HIT_LAUNCH_LOGIN:
        action_toggle_launch_at_login(p);
        break;
    case TR_HIT_PEER_NAME:
        action_peer_copy_url(p, hit.peer_index);
        break;
    case TR_HIT_PEER_ACTION:
    case TR_HIT_PEER_ROW:
        action_peer_click(p, hit.peer_index);
        break;
    default:
        break;
    }
}

/* ============================================================================
 * Wayland Listeners
 * ============================================================================ */

static void on_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener g_wm_base_listener = {
    .ping = on_xdg_wm_base_ping,
};

static void on_xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    xdg_surface_ack_configure(surface, serial);
    p->configured = true;
    p->dirty = true;
}

static const struct xdg_surface_listener g_xdg_surface_listener = {
    .configure = on_xdg_surface_configure,
};

static void on_xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height, struct wl_array *states) {
    (void)toplevel;
    (void)states;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (width > 0 && height > 0) {
        int nw = (width < TR_PANEL_MIN_W) ? TR_PANEL_MIN_W : (width > TR_PANEL_MAX_W ? TR_PANEL_MAX_W : width);
        int nh = (height < TR_PANEL_MIN_H) ? TR_PANEL_MIN_H : height;
        if (nw != p->width || nh != p->height) {
            p->width = nw;
            p->height = nh;
            compute_layout(p->width, p->height, &p->state, &p->layout);
            double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
            if (p->scroll_y > max_sc) p->scroll_y = max_sc;
            p->dirty = true;
        }
    }
}

static void on_xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel) {
    (void)toplevel;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->running = false;
}

static const struct xdg_toplevel_listener g_xdg_toplevel_listener = {
    .configure = on_xdg_toplevel_configure,
    .close = on_xdg_toplevel_close,
};

static void on_output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                               int32_t pw, int32_t ph, int32_t subpixel,
                               const char *make, const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void on_output_mode(void *data, struct wl_output *output, uint32_t flags,
                           int32_t w, int32_t h, int32_t refresh) {
    (void)data; (void)output; (void)flags; (void)w; (void)h; (void)refresh;
}

static void on_output_done(void *data, struct wl_output *output) {
    (void)data; (void)output;
}

static void on_output_scale(void *data, struct wl_output *output, int32_t factor) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (factor < 1) factor = 1;
    if (factor > 4) factor = 4;
    for (size_t i = 0; i < p->output_count; ++i) {
        if (p->outputs[i].output == output) {
            p->outputs[i].scale = factor;
            break;
        }
    }
    if (factor > p->scale) {
        p->scale = factor;
        p->dirty = true;
    }
}

static const struct wl_output_listener g_output_listener = {
    .geometry = on_output_geometry,
    .mode = on_output_mode,
    .done = on_output_done,
    .scale = on_output_scale,
};

static void on_surface_enter(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    for (size_t i = 0; i < p->output_count; ++i) {
        if (p->outputs[i].output == output && p->outputs[i].scale >= 1) {
            if (p->scale != p->outputs[i].scale) {
                p->scale = p->outputs[i].scale;
                p->dirty = true;
            }
            break;
        }
    }
}

static void on_surface_leave(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)data; (void)surface; (void)output;
}

static const struct wl_surface_listener g_surface_listener = {
    .enter = on_surface_enter,
    .leave = on_surface_leave,
};

static void on_pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                             struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)pointer; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->pointer_enter_serial = serial;
    p->ptr_inside = true;
    p->ptr_x = wl_fixed_to_double(sx);
    p->ptr_y = wl_fixed_to_double(sy);
    p->hovered = hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    p->cursor_is_pointer = !hit_is_interactive(p->hovered); /* force update */
    update_cursor_shape(p, hit_is_interactive(p->hovered));
    p->dirty = true;
}

static void on_pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                             struct wl_surface *surface) {
    (void)pointer; (void)serial; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->ptr_inside = false;
    p->hovered = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->dirty = true;
}

static void on_pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                              wl_fixed_t sx, wl_fixed_t sy) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->ptr_x = wl_fixed_to_double(sx);
    p->ptr_y = wl_fixed_to_double(sy);
    tr_hit_t nh = hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    if (!hit_equal(nh, p->hovered)) {
        p->hovered = nh;
        update_cursor_shape(p, hit_is_interactive(nh));
        p->dirty = true;
    }
}

static void on_pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                              uint32_t time, uint32_t button, uint32_t state) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (button != BTN_LEFT) return;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        tr_hit_t h = hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        if (h.kind == TR_HIT_HEADER_DRAG && p->xdg_toplevel && p->seat) {
            xdg_toplevel_move(p->xdg_toplevel, p->seat, serial);
            return;
        }
        p->pressed = h;
        p->dirty = true;
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        tr_hit_t h = hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        tr_hit_t was = p->pressed;
        p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
        if (hit_equal(h, was) && h.kind != TR_HIT_NONE) {
            handle_click(p, h);
        }
        p->dirty = true;
    }
}

static void on_pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                            uint32_t axis, wl_fixed_t value) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    double delta = wl_fixed_to_double(value) * 2.2;
    double max_sc = max_peers_scroll(&p->layout, p->state.peer_count);
    double ns = p->scroll_y + delta;
    if (ns < 0.0) ns = 0.0;
    if (ns > max_sc) ns = max_sc;
    if (fabs(ns - p->scroll_y) > 0.25) {
        p->scroll_y = ns;
        p->hovered = hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        p->dirty = true;
    }
}

static void on_pointer_frame(void *data, struct wl_pointer *pointer) {
    (void)data; (void)pointer;
}

static void on_pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t src) {
    (void)data; (void)pointer; (void)src;
}

static void on_pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis) {
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void on_pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t disc) {
    (void)data; (void)pointer; (void)axis; (void)disc;
}

static const struct wl_pointer_listener g_pointer_listener = {
    .enter = on_pointer_enter,
    .leave = on_pointer_leave,
    .motion = on_pointer_motion,
    .button = on_pointer_button,
    .axis = on_pointer_axis,
    .frame = on_pointer_frame,
    .axis_source = on_pointer_axis_source,
    .axis_stop = on_pointer_axis_stop,
    .axis_discrete = on_pointer_axis_discrete,
};

static void on_keyboard_keymap(void *data, struct wl_keyboard *kbd, uint32_t format,
                               int32_t fd, uint32_t size) {
    (void)data; (void)kbd; (void)format; (void)size;
    if (fd >= 0) close(fd);
}

static void on_keyboard_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
                              struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kbd; (void)serial; (void)surface; (void)keys;
}

static void on_keyboard_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
                              struct wl_surface *surface) {
    (void)kbd; (void)serial; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->kbd_mods = 0;
}

static void on_keyboard_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                  uint32_t depressed, uint32_t latched, uint32_t locked,
                                  uint32_t group) {
    (void)kbd; (void)serial; (void)latched; (void)locked; (void)group;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->kbd_mods = depressed;
}

static void on_keyboard_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
                            uint32_t time, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

    /* Standard XKB modifier masks: Ctrl = bit 2 (0x4), Super/Meta = bit 6 (0x40) */
    bool ctrl_or_super = (p->kbd_mods & (0x04U | 0x40U)) != 0;

    if (key == TR_KEY_ESC) {
        p->running = false;
    } else if (key == TR_KEY_C && ctrl_or_super) {
        if (p->state.share_tab == TR_TAB_DIRECT) {
            action_copy_direct_url(p);
        } else {
            action_copy_url(p);
        }
    } else if (key == TR_KEY_Q && ctrl_or_super) {
        p->running = false;
    } else if (key == TR_KEY_F5 || (key == TR_KEY_R && ctrl_or_super)) {
        refresh_live_state(&p->state, p->cfg.host_port, p->cfg.fuzz_steps > 0);
        start_peer_probe_async(p);
        compute_layout(p->width, p->height, &p->state, &p->layout);
        p->last_refresh_ms = monotonic_ms();
        show_toast(p, "Devices refreshed", 1400);
    }
}

static void on_keyboard_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener g_keyboard_listener = {
    .keymap = on_keyboard_keymap,
    .enter = on_keyboard_enter,
    .leave = on_keyboard_leave,
    .key = on_keyboard_key,
    .modifiers = on_keyboard_modifiers,
    .repeat_info = on_keyboard_repeat_info,
};

static void on_seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p->pointer) {
        p->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(p->pointer, &g_pointer_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && p->pointer) {
        wl_pointer_destroy(p->pointer);
        p->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !p->keyboard) {
        p->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(p->keyboard, &g_keyboard_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && p->keyboard) {
        wl_keyboard_destroy(p->keyboard);
        p->keyboard = NULL;
    }
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = on_seat_capabilities,
    .name = on_seat_name,
};

static void on_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = (version < 4) ? version : 4;
        p->compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        p->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        p->wm_base = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(p->wm_base, &g_wm_base_listener, p);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !p->seat) {
        uint32_t v = (version < 5) ? version : 5;
        p->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(p->seat, &g_seat_listener, p);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && p->output_count < 8) {
        uint32_t v = (version < 2) ? version : 2;
        struct wl_output *out = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, v);
        p->outputs[p->output_count].output = out;
        p->outputs[p->output_count].name = name;
        p->outputs[p->output_count].scale = 1;
        p->output_count++;
        wl_output_add_listener(out, &g_output_listener, p);
    }
}

static void on_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener g_registry_listener = {
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

/* ============================================================================
 * inotify Live Omarchy Theme Sync
 * ============================================================================ */

static void rearm_theme_watch(tr_wl_panel_t *p) {
    if (p->inotify_fd < 0 || !p->config_base[0]) return;
    if (p->wd_theme >= 0) {
        inotify_rm_watch(p->inotify_fd, p->wd_theme);
        p->wd_theme = -1;
    }
    char theme_dir[PATH_MAX];
    snprintf(theme_dir, sizeof(theme_dir), "%s/omarchy/current/theme", p->config_base);
    p->wd_theme = inotify_add_watch(
        p->inotify_fd, theme_dir,
        IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE_SELF | IN_MOVE_SELF);
}

static void init_omarchy_watch(tr_wl_panel_t *p) {
    p->inotify_fd = -1;
    p->wd_current = -1;
    p->wd_theme = -1;

    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        snprintf(p->config_base, sizeof(p->config_base), "%s", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0]) return;
        snprintf(p->config_base, sizeof(p->config_base), "%s/.config", home);
    }

    p->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (p->inotify_fd < 0) return;

    char current_dir[PATH_MAX];
    snprintf(current_dir, sizeof(current_dir), "%s/omarchy/current", p->config_base);
    p->wd_current = inotify_add_watch(
        p->inotify_fd, current_dir,
        IN_CREATE | IN_MOVED_TO | IN_MODIFY | IN_ATTRIB | IN_DELETE);
    rearm_theme_watch(p);
}

static void handle_omarchy_inotify(tr_wl_panel_t *p) {
    if (p->inotify_fd < 0) return;
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool changed = false;
    for (;;) {
        ssize_t n = read(p->inotify_fd, buf, sizeof(buf));
        if (n <= 0) break;
        changed = true;
    }
    if (!changed) return;

    rearm_theme_watch(p);
    tr_omarchy_theme_t next;
    memset(&next, 0, sizeof(next));
    if (p->cfg.theme_path && p->cfg.theme_path[0]) {
        (void)tr_omarchy_read_theme_file(p->cfg.theme_path, NULL, &next);
    } else {
        (void)tr_omarchy_read_theme(&next);
    }
    p->theme = next;
    build_palette(&p->theme, &p->pal);
    p->dirty = true;
}

static uint64_t fuzz_next(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    return (*s = x) * 0x2545F4914F6CDD1DULL;
}

static void fuzz_click_rect(tr_wl_panel_t *p, tr_rect_t r) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    on_pointer_motion(p, p->pointer, 0, wl_fixed_from_double(r.x + r.w * 0.5),
                      wl_fixed_from_double(r.y + r.h * 0.5));
    on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
}

static void fuzz_step(tr_wl_panel_t *p, uint64_t *rng) {
    uint64_t r = fuzz_next(rng);
    switch (r % 10U) {
    case 0:
        on_pointer_motion(p, p->pointer, 0,
                          wl_fixed_from_double((double)(fuzz_next(rng) % (uint64_t)(p->width > 0 ? p->width : 1))),
                          wl_fixed_from_double((double)(fuzz_next(rng) % (uint64_t)(p->height > 0 ? p->height : 1))));
        break;
    case 1:
        on_pointer_motion(p, p->pointer, 0,
                          wl_fixed_from_double(p->layout.close_btn.x + p->layout.close_btn.w * 0.5),
                          wl_fixed_from_double(p->layout.close_btn.y + p->layout.close_btn.h * 0.5));
        on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        on_pointer_motion(p, p->pointer, 0, 0, 0);
        on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        break;
    case 2: fuzz_click_rect(p, (r & 16U) ? p->layout.tab_direct : p->layout.tab_tailscale); break;
    case 3:
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        fuzz_click_rect(p, p->layout.direct_toggle);
        break;
    case 4: {
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        if (!p->state.direct_enabled) fuzz_click_rect(p, p->layout.direct_toggle);
        if (p->state.direct_enabled) {
            tr_rect_t t[4] = { p->layout.direct_copy, p->layout.direct_qr,
                               p->layout.direct_rotate, p->layout.direct_addr };
            fuzz_click_rect(p, t[fuzz_next(rng) % 4U]);
        }
        break;
    }
    case 5:
        if (p->state.share_tab != TR_TAB_TAILSCALE) fuzz_click_rect(p, p->layout.tab_tailscale);
        fuzz_click_rect(p, (r & 16U) ? p->layout.copy_btn : p->layout.qr_badge);
        break;
    case 6:
        on_pointer_axis(p, p->pointer, 0, WL_POINTER_AXIS_VERTICAL_SCROLL,
                        wl_fixed_from_double(((r & 16U) ? 1.0 : -1.0) * (double)(12 + (fuzz_next(rng) % 48U))));
        break;
    case 7:
        if (p->state.peer_count > 0) {
            tr_rect_t row = peer_row_rect(&p->layout, (size_t)(fuzz_next(rng) % p->state.peer_count), p->scroll_y);
            if (row.y >= p->layout.peers_card.y && row.y + row.h <= p->layout.peers_card.y + p->layout.peers_card.h) {
                tr_rect_t btn = peer_action_btn_rect(&row);
                fuzz_click_rect(p, (r & 16U) ? peer_name_hit_rect(&row, &btn) : btn);
            }
        }
        break;
    case 8:
        fuzz_click_rect(p, (r & 16U) ? p->layout.footer_version : p->layout.launch_login_hit);
        break;
    default: {
        uint64_t sub = fuzz_next(rng) % 3U;
        if (sub == 0) {
            on_xdg_toplevel_configure(p, p->xdg_toplevel,
                TR_PANEL_MIN_W + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_W - TR_PANEL_MIN_W + 1)),
                TR_PANEL_MIN_H + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_H - TR_PANEL_MIN_H + 1)), NULL);
        } else if (sub == 1) {
            p->kbd_mods = 0x04U;
            on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_C, WL_KEYBOARD_KEY_STATE_PRESSED);
            p->kbd_mods = 0;
        } else {
            on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_F5, WL_KEYBOARD_KEY_STATE_PRESSED);
        }
        break;
    }
    }
}

/* ============================================================================
 * Frame Commit & Main Wayland Loop
 * ============================================================================ */

static void draw_and_commit(tr_wl_panel_t *p) {
    if (!p->configured || !p->surface || !p->shm) return;

    int phys_w = p->width * p->scale;
    int phys_h = p->height * p->scale;
    tr_shm_buf_t *slot = !p->bufs[0].busy ? &p->bufs[0]
                       : !p->bufs[1].busy ? &p->bufs[1]
                                          : NULL;
    if (!slot) {
        /* Both buffers are busy; keep dirty=true until wl_buffer.release. */
        return;
    }
    if (!shm_buf_ensure(p, slot, phys_w, phys_h)) {
        return;
    }

    cairo_surface_t *surf = p->gfx.image_surface_create_for_data(
        slot->data, TR_CAIRO_FORMAT_ARGB32, phys_w, phys_h, phys_w * 4);
    if (!surf) return;

    cairo_t *cr = p->gfx.create(surf);
    if (!cr) {
        p->gfx.surface_destroy(surf);
        return;
    }

    render_panel(&p->gfx, cr, p->scale, &p->layout, &p->pal, &p->state,
                 p->scroll_y, p->hovered, p->pressed, monotonic_ms());
    p->gfx.surface_flush(surf);
    p->gfx.destroy(cr);
    p->gfx.surface_destroy(surf);

    slot->busy = true;
    wl_surface_set_buffer_scale(p->surface, p->scale);
    wl_surface_attach(p->surface, slot->buffer, 0, 0);
    wl_surface_damage(p->surface, 0, 0, p->width, p->height);
    wl_surface_commit(p->surface);
    p->dirty = false;
}

int tr_panel_run(const tr_panel_config_t *cfg) {
    tr_wl_panel_t p;
    memset(&p, 0, sizeof(p));
    if (cfg) p.cfg = *cfg;
    p.width = TR_PANEL_DEFAULT_W;
    p.height = TR_PANEL_DEFAULT_H;
    p.scale = 1;
    p.running = true;
    p.inotify_fd = -1;
    p.wd_current = -1;
    p.wd_theme = -1;

    if (!tr_gfx_load(&p.gfx)) {
        fprintf(stderr, "TailRemote Hub UI requires libcairo.so.2 (install cairo + pango).\n");
        return 1;
    }

    p.display = wl_display_connect(NULL);
    if (!p.display) {
        fprintf(stderr, "Could not connect to Wayland display (is WAYLAND_DISPLAY set?).\n");
        tr_gfx_unload(&p.gfx);
        return 1;
    }

    p.registry = wl_display_get_registry(p.display);
    wl_registry_add_listener(p.registry, &g_registry_listener, &p);
    wl_display_roundtrip(p.display);
    wl_display_roundtrip(p.display); /* receive wl_output scale + wl_seat caps */

    if (!p.compositor || !p.shm || !p.wm_base) {
        fprintf(stderr, "Wayland compositor missing required globals (compositor/shm/xdg_wm_base).\n");
        goto cleanup;
    }

    /* Load initial theme + state */
    if (p.cfg.theme_path && p.cfg.theme_path[0]) {
        (void)tr_omarchy_read_theme_file(p.cfg.theme_path, NULL, &p.theme);
    } else {
        (void)tr_omarchy_read_theme(&p.theme);
    }
    build_palette(&p.theme, &p.pal);
    p.state.has_ai_cli = tr_omarchy_detect_ai_cli(p.state.ai_cli_name, sizeof(p.state.ai_cli_name));
    const char *no_probe_env = getenv("TAILREMOTE_PANEL_NO_PEER_PROBE");
    bool enable_peer_probe = (p.cfg.fuzz_steps == 0) && (!no_probe_env || no_probe_env[0] == '\0');
    if (enable_peer_probe) {
        (void)tr_curl_load(&p.curl);
        if (pthread_mutex_init(&p.probe_mu, NULL) == 0) {
            p.probe_mu_init = true;
        }
        atomic_init(&p.probe_stop, false);
        p.state.peers_scanning = true;
        p.next_probe_ms = monotonic_ms();
    }
    refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
    compute_layout(p.width, p.height, &p.state, &p.layout);
    p.last_refresh_ms = monotonic_ms();
    init_omarchy_watch(&p);

    if (p.gfx.has_wlcursor) {
        p.cursor_theme = p.gfx.wl_cursor_theme_load(NULL, 24, p.shm);
        p.cursor_surface = wl_compositor_create_surface(p.compositor);
    }

    p.surface = wl_compositor_create_surface(p.compositor);
    wl_surface_add_listener(p.surface, &g_surface_listener, &p);

    p.xdg_surface = xdg_wm_base_get_xdg_surface(p.wm_base, p.surface);
    xdg_surface_add_listener(p.xdg_surface, &g_xdg_surface_listener, &p);

    p.xdg_toplevel = xdg_surface_get_toplevel(p.xdg_surface);
    xdg_toplevel_add_listener(p.xdg_toplevel, &g_xdg_toplevel_listener, &p);
    xdg_toplevel_set_title(p.xdg_toplevel, "TailRemote");
    xdg_toplevel_set_app_id(p.xdg_toplevel, "tailremote");
    xdg_toplevel_set_min_size(p.xdg_toplevel, TR_PANEL_MIN_W, TR_PANEL_MIN_H);
    xdg_toplevel_set_max_size(p.xdg_toplevel, TR_PANEL_MAX_W, TR_PANEL_MAX_H);

    wl_surface_commit(p.surface);
    wl_display_flush(p.display);

    g_panel_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_panel_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int wl_fd = wl_display_get_fd(p.display);
    uint64_t fuzz_rng = p.cfg.fuzz_seed ? p.cfg.fuzz_seed : 0x5441494C52454D31ULL;
    int fuzz_done = 0;
    int fuzz_frames = 0;
    const char *trace_env = getenv("TAILREMOTE_PANEL_TRACE_MAPPED");
    bool trace_mapped = (trace_env && trace_env[0] != '\0');

    while (p.running && !g_panel_stop) {
        if (p.cfg.fuzz_steps > 0 && p.configured && !p.dirty) {
            if (fuzz_done >= p.cfg.fuzz_steps) {
                if (wl_display_roundtrip(p.display) < 0 || wl_display_get_error(p.display) != 0) {
                    p.running = false;
                    break;
                }
                printf("[panel-fuzz] PASS seed=%llu steps=%d frames=%d\n",
                       (unsigned long long)p.cfg.fuzz_seed, fuzz_done, fuzz_frames);
                fflush(stdout);
                p.running = false;
                break;
            }
            fuzz_step(&p, &fuzz_rng);
            fuzz_done++;
        }

        int64_t now = monotonic_ms();

        /* Expire copied / toast / peer transient feedback cleanly */
        bool any_active_timer = false;
        if (p.state.copied_until_ms > 0) {
            if (now >= p.state.copied_until_ms) {
                p.state.copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.direct_copied_until_ms > 0) {
            if (now >= p.state.direct_copied_until_ms) {
                p.state.direct_copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.toast_until_ms > 0) {
            if (now >= p.state.toast_until_ms) {
                p.state.toast_until_ms = 0;
                p.state.toast_text[0] = '\0';
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        for (size_t i = 0; i < p.state.peer_count; ++i) {
            tr_panel_peer_t *peer = &p.state.peers[i];
            if (peer->connecting_until_ms > 0) {
                if (now >= peer->connecting_until_ms) {
                    peer->connecting_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->waking_until_ms > 0) {
                if (now >= peer->waking_until_ms) {
                    peer->waking_until_ms = 0;
                    snprintf(peer->wake_feedback, sizeof(peer->wake_feedback), "%s",
                             peer->pending_wake_feedback[0] ? peer->pending_wake_feedback : "Wake signal sent");
                    peer->wake_feedback_is_err = peer->pending_wake_is_err;
                    peer->wake_feedback_until_ms = now + 4000;
                    p.dirty = true;
                    any_active_timer = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->copied_until_ms > 0) {
                if (now >= peer->copied_until_ms) {
                    peer->copied_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->wake_feedback_until_ms > 0) {
                if (now >= peer->wake_feedback_until_ms) {
                    peer->wake_feedback_until_ms = 0;
                    peer->wake_feedback[0] = '\0';
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
        }

        /* Harvest async clipboard copy results (non-blocking) */
        bool any_clip_pending = false;
        poll_pending_clips(&p, now, &any_clip_pending);

        /* Harvest async peer probe results & kick periodic discovery */
        poll_peer_probe_result(&p);
        if (p.cfg.fuzz_steps == 0 && p.configured && !p.probe_thread_active &&
            p.next_probe_ms > 0 && now >= p.next_probe_ms) {
            start_peer_probe_async(&p);
        }

        /* Periodic live status refresh every 4s */
        if (now - p.last_refresh_ms >= 4000) {
            refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
            compute_layout(p.width, p.height, &p.state, &p.layout);
            p.last_refresh_ms = now;
            p.dirty = true;
        }

        if (p.dirty && p.configured) {
            draw_and_commit(&p);
            if (!p.dirty) {
                fuzz_frames++;
                if (trace_mapped) {
                    if (wl_display_roundtrip(p.display) < 0 || wl_display_get_error(p.display) != 0) {
                        p.running = false;
                        break;
                    }
                    printf("[panel] mapped\n");
                    fflush(stdout);
                    trace_mapped = false;
                }
            }
        }

        while (wl_display_prepare_read(p.display) != 0) {
            if (wl_display_dispatch_pending(p.display) < 0) {
                p.running = false;
                break;
            }
        }
        if (!p.running) break;

        if (wl_display_flush(p.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(p.display);
            break;
        }

        int timeout_ms = (p.cfg.fuzz_steps > 0 && p.configured) ? 5
                       : (any_clip_pending ? 20
                       : (any_active_timer || p.probe_thread_active ? 80 : 500));

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = wl_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (p.inotify_fd >= 0) {
            pfds[1].fd = p.inotify_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            wl_display_cancel_read(p.display);
            if (errno == EINTR) continue;
            break;
        }

        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_read_events(p.display) < 0) {
                break;
            }
            if (wl_display_dispatch_pending(p.display) < 0) {
                break;
            }
        } else {
            wl_display_cancel_read(p.display);
        }

        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            handle_omarchy_inotify(&p);
        }
    }

cleanup:
    cleanup_pending_clips(&p);
    if (p.probe_thread_active) {
        atomic_store(&p.probe_stop, true);
        pthread_join(p.probe_thread, NULL);
        p.probe_thread_active = false;
    }
    if (p.probe_mu_init) {
        pthread_mutex_destroy(&p.probe_mu);
        p.probe_mu_init = false;
    }
    tr_curl_unload(&p.curl);
    if (p.inotify_fd >= 0) close(p.inotify_fd);
    shm_buf_destroy(&p.bufs[0]);
    shm_buf_destroy(&p.bufs[1]);
    if (p.xdg_toplevel) xdg_toplevel_destroy(p.xdg_toplevel);
    if (p.xdg_surface) xdg_surface_destroy(p.xdg_surface);
    if (p.surface) wl_surface_destroy(p.surface);
    if (p.cursor_surface) wl_surface_destroy(p.cursor_surface);
    if (p.cursor_theme && p.gfx.has_wlcursor) p.gfx.wl_cursor_theme_destroy(p.cursor_theme);
    if (p.pointer) wl_pointer_destroy(p.pointer);
    if (p.keyboard) wl_keyboard_destroy(p.keyboard);
    if (p.seat) wl_seat_destroy(p.seat);
    for (size_t i = 0; i < p.output_count; ++i) {
        if (p.outputs[i].output) wl_output_destroy(p.outputs[i].output);
    }
    if (p.wm_base) xdg_wm_base_destroy(p.wm_base);
    if (p.shm) wl_shm_destroy(p.shm);
    if (p.compositor) wl_compositor_destroy(p.compositor);
    if (p.registry) wl_registry_destroy(p.registry);
    if (p.display) wl_display_disconnect(p.display);
    tr_gfx_unload(&p.gfx);
    return 0;
}
