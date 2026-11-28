/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Line-based serial console: debugging, remote keys, codeplug transfer. See docs/console.md. */
#ifndef CONSOLE_H
#define CONSOLE_H
void console_poll(void);
void console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
