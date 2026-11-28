/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "app.h"
#include "board.h"

#include "memwatch.h"

int main(void)
{
    memwatch_init();
    board_init();
    app_init();
    for (;;) app_run_once();
}
