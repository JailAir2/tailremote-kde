#pragma once

#include "tr_capture.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Enumerate Wayland outputs (KWin exposes them via wl_output). */
int tr_outputs_list(tr_display_t *out, int max_out);

/* Find one output by id or name. Falls back to the first output when id is empty. */
bool tr_outputs_find(const char *id, tr_display_t *out);

/* Bounding box of all outputs in the compositor layout (logical pixels). */
void tr_outputs_bounds(int32_t *x0, int32_t *y0, int32_t *x1, int32_t *y1);

#ifdef __cplusplus
}
#endif
