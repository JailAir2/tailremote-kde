#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Portal cursor modes (org.freedesktop.portal.ScreenCast). */
enum {
    TR_PORTAL_CURSOR_HIDDEN    = 0,
    TR_PORTAL_CURSOR_EMBEDDED  = 1,
    TR_PORTAL_CURSOR_METADATA  = 2,
};

typedef struct {
    int      fd;              /* PipeWire remote fd, caller closes. -1 on error */
    uint32_t node_id;         /* PipeWire node to consume */
    int32_t  width;
    int32_t  height;
    int32_t  x;
    int32_t  y;
    bool     restore_token_valid;
    char     restore_token[512];
} tr_portal_stream_t;

/* Ask the desktop portal for a monitor screen-cast stream.
 *
 * This may block while the user answers the portal dialog. `cursor_mode` is one
 * of the TR_PORTAL_CURSOR_* values. On failure the function returns -1 and
 * writes a short reason to `err`.
 */
int tr_portal_open_screencast(int cursor_mode, tr_portal_stream_t *out,
                              char *err, size_t err_cap);

/* Persist and load the portal restore token (~/.config/tailremote/portal-token). */
int tr_portal_token_save(const char *token);
void tr_portal_token_load(char *out, size_t cap);

/* Wake the display through the KDE screen saver service (DPMS on). */
void tr_desktop_wake_display(void);

#ifdef __cplusplus
}
#endif
