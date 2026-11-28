/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#ifndef UTIL_H
#define UTIL_H
#include <stddef.h>
#include <stdint.h>
uint32_t crc32_update(uint32_t crc, const void *data, size_t n);   /* zlib CRC-32; start with 0 */
void     str_copy(char *dst, const char *src, size_t dst_size);    /* always terminates */
void     fmt_freq(char *out, uint32_t hz);                         /* "155.4750" */
#endif
