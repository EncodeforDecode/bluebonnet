/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#ifndef MEMWATCH_H
#define MEMWATCH_H
#include <stdbool.h>
void memwatch_init(void);           /* first thing in main(): paints the free RAM under the stack */
bool memwatch_console(char *line);  /* "mem" */
#endif
