/* Linux EH575 v7 profile 1: three idle 64 reads, AD80 and bounded selection.
 * SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include "egis0575-preprocess.h"

typedef struct
{
  Egis0575PSelectState select;
  uint8_t winner[EGIS0575_P_PIXELS]; /* same sensor exposure for NBIS */
} Egis0575ProfilePress;

typedef struct
{
  /* Never serialized. A complete mask can survive a re-upload of the same
   * VDM generation within this action. Partial samples cannot cross claims. */
  uint64_t generation;
  uint8_t fill_mean;
  unsigned collected;
  uint32_t bad_count;
  uint8_t mask[EGIS0575_P_PIXELS];
  uint8_t samples[EGIS0575_P_CAL_FRAMES][EGIS0575_P_PIXELS];
  Egis0575ProfilePress press;
} Egis0575Profile;

/* The driver first checks the transfer length, uniformity, idle spread and
 * VDM provenance. Commit only after the third qualifying frame. */
int egis0575_profile_sample (Egis0575Profile *profile, const uint8_t *idle,
                             uint64_t generation, uint8_t fill_mean);
void egis0575_profile_reset_press (Egis0575Profile *profile);
int egis0575_profile_step (Egis0575Profile *profile, const uint8_t *raw,
                           Egis0575PSelectOutcome *outcome);
/* After COMPLETE, or an independently confirmed idle lift in BEST. */
int egis0575_profile_finish (const Egis0575Profile *profile, uint8_t *output);
