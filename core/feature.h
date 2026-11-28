/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Features: background behaviour that is not a screen (dual watch, activity log, GPS, alerts...).
 * A feature is one file that fills in a feature_t; core/features.c lists them. */
#ifndef FEATURE_H
#define FEATURE_H
#include <stdbool.h>

typedef struct {
    const char *name;
    void (*init)(void);                 /* optional: once at start-up, after the codeplug and settings load */
    void (*tick)(void);                 /* optional: every main-loop pass (about 1 ms); must not block */
    bool (*console)(char *line);        /* optional: handle a console command; true if it was this feature's */
} feature_t;

extern const feature_t *const features[];
extern const int n_features;

extern const feature_t feat_watch, feat_recent, feat_tonescan, feat_wxalert, feat_gps, feat_mdc, feat_p25, feat_trunk, feat_imbe, feat_p25spk, feat_roam, feat_tx, feat_power;
#endif
