#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* KDE Plasma has no wlr-layer-shell or virtual-pointer protocol, so the
 * compositor-assisted drag-and-drop path is not available. These stubs make
 * the host fall back to writing the URI list to the clipboard and sending
 * Ctrl+V, which KWin and every toolkit understand.
 */

#include "tr_input.h"
#include "tr_wayland_dnd.h"

#include <string.h>

int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id,
                         tr_drop_target_t *out) {
    (void)norm_x; (void)norm_y; (void)display_id;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    return -1;
}

int tr_drop_target_resolve_tracked_window(const char *window_id,
                                          int rel_x, int rel_y,
                                          int orig_w, int orig_h,
                                          double *out_nx, double *out_ny,
                                          char *out_display, size_t out_display_cap) {
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny; (void)out_display; (void)out_display_cap;
    return -1;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y,
                                       const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id;
    (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}
