/*
 * Fixed offline host transforms from EgisTouchFP0575.dll 3.7.2.1.
 * SHA-256: 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
 *
 * Read-only D anchors, image base 0x180000000:
 * - 16ED4 -> B078 -> A928; state 20 uses A55C, state 21 uses A30C.
 *   Their 9394 -> 8D4C -> 8F9C supplied-frame pixels are 7D04 at 9046,
 *   followed by byte SUB at 905A. A55C/A30C then use ACF4(flag 0),
 *   optional 7A34(flag 0), and AD80. A928 AAF1/AB03/AB2F copies the chosen
 *   image, applies contrast 140, then B848(rounds 2); 16EE4..16F58 flips.
 * - 166FB -> B014 -> A204. A234 scans ALL pixels for the minimum,
 *   A255 subtracts it, A266 calls ACF4(flag 0), A27F calls 7A34(flag 0),
 *   and A299 calls AD80. Signed quality >=60 at A2A0 enables A2BE contrast
 *   140 and A2EA B848(rounds 2); otherwise A204 returns 14. B014 maps that
 *   nonzero status to 995. 16703..1677A flips before testing that status.
 * - Source-global 33920 !=0 skips 7A34 at A26B/A35B/A60F (also 9F71).
 *   7A34 itself uses a separate 160x80 coherence image and has no such gate.
 *
 * CAPTURE_SELECTED accepts a selected RAW frame before 7D04/minimum shift,
 * not an already shifted 9394 result. Acquisition, dynamic-intensity hardware
 * state, best-frame loops, TLS and AD80's 144x80 quality math are not run here.
 * The caller MUST supply AD80's result for the post-minimum/NOT/corner image;
 * this explicit stage boundary is neither quality computation nor a live gate.
 * Only BOOT gates contrast/repair. CAPTURE_SELECTED's quality is diagnostic.
 *
 * B848's uninitialized scratch is not reproduced. The existing calibrated
 * repair wrapper owns an explicit padded mask, runs its pair prepass and two
 * rounds, and preserves the caller's N-byte calibration mask. The private
 * profile pixels and result are erased on every path after allocation.
 * This is not full WinBio, the Windows acquisition wrapper, or runtime policy.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"

#include <stdlib.h>
#include <string.h>

#define PROFILE_CONTRAST_TARGET 140

static int
profile_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
profile_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a, bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static int
profile_arguments_valid (const Egis0575EImage *image,
                         const Egis0575PProfileInputs *inputs,
                         const Egis0575PQualityResult *quality_out,
                         const Egis0575PProfileResult *result,
                         int compute_quality)
{
  const void *storage[6];
  const size_t sizes[6] = {
    sizeof *image, sizeof *inputs, sizeof *result,
    EGIS0575_P_PIXELS, EGIS0575_P_PIXELS, sizeof *quality_out,
  };
  size_t count = quality_out ? 6 : 5;

  if (!profile_span_valid (image, sizeof *image) ||
      !profile_span_valid (inputs, sizeof *inputs) ||
      !profile_span_valid (result, sizeof *result) ||
      profile_overlap (image, sizeof *image, inputs, sizeof *inputs) ||
      profile_overlap (image, sizeof *image, result, sizeof *result) ||
      profile_overlap (inputs, sizeof *inputs, result, sizeof *result))
    return 0;
  if (quality_out &&
      (!profile_span_valid (quality_out, sizeof *quality_out) ||
       profile_overlap (quality_out, sizeof *quality_out, image, sizeof *image) ||
       profile_overlap (quality_out, sizeof *quality_out, inputs, sizeof *inputs) ||
       profile_overlap (quality_out, sizeof *quality_out, result, sizeof *result)))
    return 0;
  if (image->width != EGIS0575_P_WIDTH || image->height != EGIS0575_P_HEIGHT ||
      (inputs->profile != EGIS0575_P_PROFILE_CAPTURE_SELECTED &&
       inputs->profile != EGIS0575_P_PROFILE_BOOT) ||
      inputs->cal_length != EGIS0575_P_PIXELS ||
      (compute_quality ? inputs->quality != 0 :
       (inputs->quality < 0 || inputs->quality > EGIS0575_P_PROFILE_QUALITY_MAX)) ||
      !profile_span_valid (image->data, EGIS0575_P_PIXELS) ||
      !profile_span_valid (inputs->cal_mask, EGIS0575_P_PIXELS))
    return 0;

  /* Fixed spans and pairwise guards precede every write/allocation. Read-only
   * input aliases are rejected too: descriptors are not pixel/mask storage.
   * A complete buffer at each otherwise valid address is the caller contract. */
  storage[0] = image;
  storage[1] = inputs;
  storage[2] = result;
  storage[3] = image->data;
  storage[4] = inputs->cal_mask;
  storage[5] = quality_out;
  for (size_t i = 0; i < count; i++)
    for (size_t j = i + 1; j < count; j++)
      if (profile_overlap (storage[i], sizes[i], storage[j], sizes[j]))
        return 0;
  return 1;
}

static void
profile_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

/* A204 A234..A25F: full-image minimum, then byte subtraction. This stage
 * deliberately does NOT reuse normal 7D04's mask exclusion or mean fill. */
static uint8_t
profile_boot_minimum (Egis0575EImage *image)
{
  uint8_t minimum = 255;

  for (int i = EGIS0575_P_PIXELS - 1; i >= 0; i--)
    if (image->data[i] < minimum)
      minimum = image->data[i];
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    image->data[i] = (uint8_t) (image->data[i] - minimum);
  return minimum;
}

/* 4C74 is 4C40(gain from Otsu) then 5B4C. The separate threshold observation
 * supplies diagnostics without substituting a new gain/contrast formula. */
static int
profile_contrast (Egis0575EImage *image, Egis0575PProfileResult *result)
{
  uint8_t threshold;
  int status = egis0575_p_otsu (image, &threshold);

  if (status != EGIS0575_P_OK)
    return status;
  status = egis0575_p_gain (image, PROFILE_CONTRAST_TARGET, &result->gain16);
  if (status != EGIS0575_P_OK)
    return status;
  status = egis0575_p_contrast_gain (image, result->gain16);
  if (status == EGIS0575_P_OK)
    result->otsu = threshold;
  return status;
}

static int
profile_apply_internal (Egis0575EImage *image,
                        const Egis0575PProfileInputs *inputs,
                        Egis0575PQualityResult *quality_out,
                        Egis0575PProfileResult *result,
                        int compute_quality)
{
  Egis0575EImage working = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, NULL };
  Egis0575PQualityResult measured_quality;
  Egis0575PProfileResult computed;
  int status;

  if (!profile_arguments_valid (image, inputs, quality_out, result, compute_quality))
    return EGIS0575_P_ERROR_ARGUMENT;
  working.data = malloc (EGIS0575_P_PIXELS);
  if (!working.data)
    return EGIS0575_P_ERROR_ALLOCATION;
  memcpy (working.data, image->data, EGIS0575_P_PIXELS);
  memset (&computed, 0, sizeof computed);
  memset (&measured_quality, 0, sizeof measured_quality);

  if (inputs->profile == EGIS0575_P_PROFILE_CAPTURE_SELECTED)
    {
      status = egis0575_p_subtract_minimum (&working, inputs->cal_mask,
                                          inputs->cal_length, inputs->fill_mean,
                                          &computed.statistics);
      if (status != EGIS0575_P_OK)
        goto out;
      computed.minimum = computed.statistics.minimum;
      computed.completed_stages |= EGIS0575_P_STAGE_MASK_STATISTICS;
    }
  else
    computed.minimum = profile_boot_minimum (&working);
  computed.completed_stages |= EGIS0575_P_STAGE_MINIMUM;

  status = egis0575_p_invert (&working, 0);
  if (status != EGIS0575_P_OK)
    goto out;
  computed.completed_stages |= EGIS0575_P_STAGE_INVERT;
  if (inputs->background_control == 0)
    {
      status = egis0575_p_normalize_corners (&working, 0, &computed.corner_offset);
      if (status != EGIS0575_P_OK)
        goto out;
      computed.completed_stages |= EGIS0575_P_STAGE_CORNERS;
    }

  if (compute_quality)
    {
      status = egis0575_p_quality (&working, &measured_quality);
      if (status != EGIS0575_P_OK)
        goto out;
      computed.quality = measured_quality.quality;
    }
  else
    computed.quality = inputs->quality;
  computed.quality_gate_passed = computed.quality >= EGIS0575_P_PROFILE_QUALITY_THRESHOLD;
  computed.completed_stages |= EGIS0575_P_STAGE_QUALITY_INPUT;
  if (inputs->profile == EGIS0575_P_PROFILE_BOOT && !computed.quality_gate_passed)
    computed.native_status = EGIS0575_P_BOOT_LOW_QUALITY;
  else
    {
      status = profile_contrast (&working, &computed);
      if (status != EGIS0575_P_OK)
        goto out;
      computed.completed_stages |= EGIS0575_P_STAGE_CONTRAST;
      status = egis0575_p_repair_calibrated (&working, inputs->cal_mask,
                                           inputs->cal_length, inputs->repair_padding,
                                           &computed.repair_remaining);
      if (status != EGIS0575_P_OK)
        goto out;
      computed.completed_stages |= EGIS0575_P_STAGE_REPAIR;
    }

  status = egis0575_e_image_flip_vertical (&working);
  if (status != EGIS0575_P_OK)
    goto out;
  computed.completed_stages |= EGIS0575_P_STAGE_FLIP;

  /* Validation made these independent spans. No fallible stage follows commit.
   * BOOT's native_status14 is a successful host calculation, not an API error. */
  memcpy (image->data, working.data, EGIS0575_P_PIXELS);
  if (quality_out)
    memcpy (quality_out, &measured_quality, sizeof measured_quality);
  memcpy (result, &computed, sizeof computed);

out:
  profile_erase (working.data, EGIS0575_P_PIXELS);
  free (working.data);
  profile_erase (&measured_quality, sizeof measured_quality);
  profile_erase (&computed, sizeof computed);
  profile_erase (&working, sizeof working);
  return status;
}

int
egis0575_p_profile_apply (Egis0575EImage *image,
                          const Egis0575PProfileInputs *inputs,
                          Egis0575PProfileResult *result)
{
  return profile_apply_internal (image, inputs, NULL, result, 0);
}

int
egis0575_p_profile_apply_measured (Egis0575EImage *image,
                                   const Egis0575PProfileInputs *inputs,
                                   Egis0575PQualityResult *quality_out,
                                   Egis0575PProfileResult *result)
{
  return profile_apply_internal (image, inputs, quality_out, result, 1);
}
