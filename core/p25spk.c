/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Console: the port's experiments with playing a P25 call while sampling it ("p25 echo", "p25 taps",
 * "p25 dump", "p25 voicecfg"; on the radio: port/rt880/voice_cmd.c).
 *
 * They are the port's commands, but their names begin with "p25", which the monitor (p25mon.c) takes for
 * its own and answers with its usage line before the port is ever asked. This feature stands in front of
 * the monitor in core/features.c and hands those four to the port first. A port that does not know them
 * (the simulator) says so by returning false, and the line goes on to the monitor as before. */
#include <string.h>
#include "feature.h"
#include "hal.h"

static bool console(char *line)
{
    static const char *const mine[] = { "p25 echo", "p25 taps", "p25 dump", "p25 voicecfg" };
    for (unsigned i = 0; i < sizeof mine / sizeof mine[0]; i++) {
        size_t n = strlen(mine[i]);
        if (!strncmp(line, mine[i], n) && (!line[n] || line[n] == ' ')) return hal_console_ext(line);
    }
    return false;
}

const feature_t feat_p25spk = { "p25spk", 0, 0, console };
