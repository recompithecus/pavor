/* SPDX-License-Identifier: Apache-2.0
   Copyright 2026 Simon W. Jackson

   The companion overlay between companion.c (the hold and chk_overlay_set) and dread_ui/ov.cpp (the drawing). Runtime
   internal: not part of the module ABI (companion.h). */
#ifndef COMPANION_OVERLAY_H
#define COMPANION_OVERLAY_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the overlay pass draws at a present (the GPU thread asks at each one) */
enum companion_overlay {
  COMPANION_OVERLAY_NONE = 0,    /* nothing (no module, or nothing to show) */
  COMPANION_OVERLAY_HOLD = 1,    /* the hold's overlay: the dim, PAUSE and any note under it */
  COMPANION_OVERLAY_NOTE = 2,    /* only the note, in its corner box, over the running game (a pairing code) */
};
enum companion_overlay companion_overlay_on(void);

/* The look now: dim, text, the image (pixels valid for the process once set), its height, a revision that changes
   with every chk_overlay_set, and the note copied into note (cap bytes) */
void companion_overlay_look(uint32_t* dim, uint32_t* text, uint32_t* w, uint32_t* h, const uint8_t** px, float* height,
                            uint32_t* rev, char* note, uint32_t cap);

#ifdef __cplusplus
}
#endif
#endif
