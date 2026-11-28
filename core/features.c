/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "feature.h"
#include "bcast.h"

const feature_t *const features[] = { &feat_tx, &feat_power, &feat_watch, &feat_recent, &feat_tonescan, &feat_wxalert, &feat_gps, &feat_mdc, &feat_bcast, &feat_trunk, &feat_roam, &feat_p25spk, &feat_p25, &feat_imbe };
const int n_features = (int)(sizeof features / sizeof features[0]);
