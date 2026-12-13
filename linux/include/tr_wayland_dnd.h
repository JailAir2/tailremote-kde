#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TR_WL_DND_OK          = 0,  /* Target accepted and completed the drop */
    TR_WL_DND_REJECTED    = 1,  /* Target rejected or cancelled the drop */
    TR_WL_DND_PENDING     = 2,  /* Target accepted drop and received URIs, still finishing */
    TR_WL_DND_UNAVAILABLE = -1, /* Wayland DnD protocols unavailable or timed out */
} tr_wl_dnd_result_t;

/*
 * Perform a native Wayland drag-and-drop at normalized coordinates
 * (norm_x, norm_y) in [0, 1] on the given display (or the primary display
 * when NULL/empty). KDE plasma cannot drive this without layer-shell and
 * virtual-pointer protocols, so the implementation returns UNAVAILABLE and
 * the host falls back to the clipboard.
 */
tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y,
                                       const char *display_id,
                                       const char *uri_list, size_t uri_len);

#ifdef __cplusplus
}
#endif
