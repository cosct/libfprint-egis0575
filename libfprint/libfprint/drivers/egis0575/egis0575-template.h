/*
 * EH575 biometric memory wiping, calibration-block check, v3/v5/v6 template
 * packing/unpacking, and legacy gallery match selection.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <glib.h>

#include "egis0575.h"
#include "egis0575-engine.h"
#include "egis0575-matcher.h"

#define EGIS0575_TEMPLATE_VERSION 3
#define EGIS0575_ENGINE_TEMPLATE_VERSION_LEGACY 5
#define EGIS0575_ENGINE_TEMPLATE_VERSION 6
#define EGIS0575_ENGINE_STORED_MIN_FEATURES 5

typedef enum
{
  EGIS0575_ENGINE_INPUT_RAW,
  EGIS0575_ENGINE_INPUT_CENTERED,
} Egis0575EngineInput;

void egis0575_secure_wipe (void *p, gsize len);
gboolean egis0575_calibration_block_is_broken (const guint8 *calibration);
void egis0575_calibration_block_clear (guint8 **block);

gboolean egis0575_feature_frames_equal (const Egis0575MFeatureSet *a,
                                        const Egis0575MFeatureSet *b);
GVariant *egis0575_pack_feature_frames (const Egis0575MFeatureSet *sets,
                                        guint                      n_sets,
                                        const guint8              *calibration);
gboolean egis0575_unpack_feature_frames (GVariant             *data,
                                         Egis0575MFeatureSet **out_sets,
                                         guint                *out_n,
                                         guint8              **out_cal);

void egis0575_engine_set_clear (Egis0575EFeatureSet *set);
gboolean egis0575_engine_set_parse (const guint8        *payload,
                                    gsize                len,
                                    Egis0575EFeatureSet *set);
GBytes *egis0575_engine_set_pack (const Egis0575EFeatureSet *set);
GVariant *egis0575_pack_engine_frames (GBytes             **payloads,
                                       guint                n,
                                       Egis0575EngineInput  input);
gboolean egis0575_unpack_engine_frames (GVariant            *data,
                                        Egis0575EFeatureSet **out_sets,
                                        guint               *out_n,
                                        Egis0575EngineInput *out_input);

gboolean egis0575_probe_matches_gallery (const Egis0575MFeatureSet *probe,
                                         const Egis0575MFeatureSet *gallery,
                                         guint                      gallery_n,
                                         gboolean                   allow_second_chance,
                                         int                       *best_out);
const Egis0575MFeatureSet *egis0575_select_matching_probe (const GPtrArray           *probes,
                                                           const Egis0575MFeatureSet *gallery,
                                                           guint                      gallery_n,
                                                           gboolean                   allow_second_chance,
                                                           int                       *best_out);
