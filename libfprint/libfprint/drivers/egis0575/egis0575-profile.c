/* EH575 v7 host profile 1. No persistent biometric storage or USB writes.
 * SPDX-License-Identifier: LGPL-2.1-or-later */
#include "egis0575-profile.h"
#include "egis0575-preprocess-internal.h"

void
egis0575_profile_reset_press (Egis0575Profile *profile)
{
  if (profile)
    {
      egis0575_p_erase (&profile->press, sizeof profile->press);
      egis0575_p_select_init (&profile->press.select);
    }
}

int
egis0575_profile_sample (Egis0575Profile *profile, const uint8_t *idle,
                         uint64_t generation, uint8_t fill_mean)
{
  Egis0575EImage frames[EGIS0575_P_CAL_FRAMES];
  int status;

  if (!profile || !idle || !generation || profile->collected >= EGIS0575_P_CAL_FRAMES)
    return EGIS0575_P_ERROR_ARGUMENT;
  if (profile->collected && (generation != profile->generation || fill_mean != profile->fill_mean))
    {
      egis0575_p_erase (profile, sizeof *profile);
      return EGIS0575_P_ERROR_ARGUMENT;
    }
  profile->generation = generation;
  profile->fill_mean = fill_mean;
  memcpy (profile->samples[profile->collected++], idle, EGIS0575_P_PIXELS);
  if (profile->collected < EGIS0575_P_CAL_FRAMES)
    return EGIS0575_P_OK;

  for (unsigned i = 0; i < EGIS0575_P_CAL_FRAMES; i++)
    frames[i] = (Egis0575EImage) { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, profile->samples[i] };
  status = egis0575_p_build_bad_mask (frames, profile->mask, sizeof profile->mask,
                                      &profile->bad_count);
  egis0575_p_erase (profile->samples, sizeof profile->samples);
  if (status != EGIS0575_P_OK)
    egis0575_p_erase (profile, sizeof *profile);
  else
    egis0575_profile_reset_press (profile);
  return status;
}

int
egis0575_profile_step (Egis0575Profile *profile, const uint8_t *raw,
                       Egis0575PSelectOutcome *outcome)
{
  uint8_t shifted[EGIS0575_P_PIXELS];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, shifted };
  Egis0575PStatistics stats;
  Egis0575PSelectState *select;
  int status;

  if (!profile || !raw || !outcome || !profile->generation ||
      profile->collected != EGIS0575_P_CAL_FRAMES)
    return EGIS0575_P_ERROR_ARGUMENT;
  select = &profile->press.select;
  memcpy (shifted, raw, sizeof shifted);
  status = egis0575_p_subtract_minimum (&image, profile->mask, sizeof profile->mask,
                                       profile->fill_mean, &stats);
  if (status == EGIS0575_P_OK)
    status = egis0575_p_select_step (select, &image, 0, outcome);
  if (status == EGIS0575_P_OK && select->has_best &&
      select->best_index == select->down_frames + select->best_frames)
    memcpy (profile->press.winner, raw, sizeof shifted);
  egis0575_p_erase (shifted, sizeof shifted);
  return status;
}

int
egis0575_profile_finish (const Egis0575Profile *profile, uint8_t *output)
{
  uint8_t work[EGIS0575_P_PIXELS];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, work };
  uint32_t remaining;
  int status;

  if (!profile || !output || !profile->generation ||
      profile->collected != EGIS0575_P_CAL_FRAMES || !profile->press.select.has_best ||
      profile->press.select.best_quality <= 120)
    return EGIS0575_P_ERROR_ARGUMENT;

  /* best_image has already undergone min-shift, NOT and corner normalization.
   * Padding zero is the v7 host rule, never a read past the calibration mask. */
  memcpy (work, profile->press.select.best_image, sizeof work);
  status = egis0575_p_contrast (&image, 140);
  if (status == EGIS0575_P_OK)
    status = egis0575_p_repair_calibrated (&image, profile->mask, sizeof profile->mask,
                                          0, &remaining);
  if (status == EGIS0575_P_OK && remaining)
    status = EGIS0575_P_REJECT_MASK;
  if (status == EGIS0575_P_OK)
    status = egis0575_e_image_flip_vertical (&image);
  if (status == EGIS0575_P_OK)
    memcpy (output, work, sizeof work);
  egis0575_p_erase (work, sizeof work);
  return status;
}
