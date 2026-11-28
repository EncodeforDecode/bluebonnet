/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "gfx.h"

#define STRIP_ROWS 8
static uint16_t strip[LCD_W * STRIP_ROWS];

uint16_t gfx_mix(uint16_t bg, uint16_t fg, int a)
{
    if (a <= 0) return bg;
    if (a >= 15) return fg;
    int r = ((bg >> 11) * (15 - a) + (fg >> 11) * a) / 15;
    int g = (((bg >> 5) & 63) * (15 - a) + ((fg >> 5) & 63) * a) / 15;
    int b = ((bg & 31) * (15 - a) + (fg & 31) * a) / 15;
    return (uint16_t)(r << 11 | g << 5 | b);
}

void gfx_fill(int x, int y, int w, int h, uint16_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;
    if (w > 0 && h > 0) hal_lcd_fill(x, y, w, h, color);
}

static const glyph_t *glyph_of(const font_t *f, char c)
{
    if (c < 32 || c > 126) c = '?';
    return &f->glyphs[c - 32];
}

int gfx_text_width(const font_t *f, const char *s)
{
    int w = 0;
    while (*s) w += glyph_of(f, *s++)->adv;
    return w;
}

void gfx_text_box(int x, int y, int w, int h, const font_t *f, const char *s, int align, uint16_t fg, uint16_t bg)
{
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > LCD_W || y + h > LCD_H) return;
    int tw = gfx_text_width(f, s);
    int tx = align == ALIGN_CENTER ? (w - tw) / 2 : align == ALIGN_RIGHT ? w - tw : 0;   /* box-relative */
    int ty = (h - f->height) / 2;                                                        /* top of the line */

    for (int sy = 0; sy < h; sy += STRIP_ROWS) {
        int rows = h - sy < STRIP_ROWS ? h - sy : STRIP_ROWS;
        for (int i = 0; i < w * rows; i++) strip[i] = bg;
        int pen = tx;
        for (const char *p = s; *p; p++) {
            const glyph_t *g = glyph_of(f, *p);
            int gx = pen + g->xo, gy = ty + g->yo;
            pen += g->adv;
            if (gy >= sy + rows || gy + g->h <= sy) continue;
            int stride = (g->w + 1) / 2;
            for (int r = 0; r < g->h; r++) {
                int yy = gy + r - sy;
                if (yy < 0 || yy >= rows) continue;
                const uint8_t *row = f->data + g->off + r * stride;
                for (int c = 0; c < g->w; c++) {
                    int xx = gx + c;
                    if (xx < 0 || xx >= w) continue;
                    int a = c & 1 ? row[c >> 1] & 15 : row[c >> 1] >> 4;
                    if (a) strip[yy * w + xx] = gfx_mix(bg, fg, a);
                }
            }
        }
        hal_lcd_blit(x, y + sy, w, rows, strip);
    }
}
