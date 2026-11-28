/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Drawing primitives. There is no frame buffer (the radio has 48 KB of RAM): every call paints
 * its own rectangle, background included, so redrawing a widget never flickers. */
#ifndef GFX_H
#define GFX_H
#include "hal.h"

typedef struct { uint16_t off; uint8_t w, h; int8_t xo, yo; uint8_t adv; } glyph_t;
typedef struct { uint8_t height, ascent; const glyph_t *glyphs; const uint8_t *data; } font_t;
extern const font_t font_s, font_m, font_l;

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

void gfx_fill(int x, int y, int w, int h, uint16_t color);
int  gfx_text_width(const font_t *f, const char *s);
/* Fill the box with bg and draw s inside it, vertically centred, clipped to the box. */
void gfx_text_box(int x, int y, int w, int h, const font_t *f, const char *s, int align, uint16_t fg, uint16_t bg);
uint16_t gfx_mix(uint16_t bg, uint16_t fg, int alpha16);   /* alpha 0..15 */
#endif
