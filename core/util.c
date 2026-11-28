/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "util.h"

uint32_t crc32_update(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void str_copy(char *dst, const char *src, size_t dst_size)
{
    size_t i = 0;
    if (!dst_size) return;
    for (; i + 1 < dst_size && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

void fmt_freq(char *out, uint32_t hz)
{
    uint32_t mhz = hz / 1000000u, frac = (hz % 1000000u) / 100u;   /* 4 decimals */
    char tmp[12];
    int n = 0;
    do { tmp[n++] = (char)('0' + mhz % 10); mhz /= 10; } while (mhz);
    while (n) *out++ = tmp[--n];
    *out++ = '.';
    for (uint32_t d = 1000; d; d /= 10) *out++ = (char)('0' + frac / d % 10);
    *out = 0;
}
