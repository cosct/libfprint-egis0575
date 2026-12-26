/*
 * Offline UMDF 3.7.2.1 AD80 quality stage: 103x52 -> 144x80 -> 14E88 mode 0.
 * Reference EgisTouchFP0575.dll SHA-256:
 * 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
 *
 * Pure read-only x86-64 disassembly port of:
 *   AD80 -> 5910(103,52,144,80) -> 14E88(mode 0) -> 5124(mean)
 *   14E88 -> 5CCC/5BD0, 55AC/55CC(a6=0), 13858, 14A6C, 14C04, 1466C,
 *            13DAC(9x5, min_energy=50), 13C28(threshold=80).
 *
 * This is NOT the six-class Engine DLL classifier in egis0575-quality.c.
 * Argument/alias guards and workspace wiping are offline host contracts.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"
#include "egis0575-preprocess-internal.h"

#include <stdlib.h>
#include <string.h>

#define Q_W 144
#define Q_H 80
#define Q_N (Q_W * Q_H)
#define Q_BW (Q_W / 16)
#define Q_BH (Q_H / 16)
#define Q_BN (Q_BW * Q_BH)
#define Q_IW (Q_W + 1)

typedef struct
{
  uint8_t  resampled[Q_N];
  uint8_t  plane[3][Q_N];
  uint32_t integral[Q_IW * (Q_H + 1)];
} QualityWorkspace;

static int
q_arguments_valid (const Egis0575EImage *image, const Egis0575PQualityResult *result)
{
  if (!egis0575_p_span_valid (image, sizeof *image) ||
      !egis0575_p_span_valid (result, sizeof *result) ||
      egis0575_p_overlap (image, sizeof *image, result, sizeof *result))
    return 0;
  return image->width == EGIS0575_P_WIDTH && image->height == EGIS0575_P_HEIGHT &&
         egis0575_p_span_valid (image->data, EGIS0575_P_PIXELS) &&
         !egis0575_p_overlap (image, sizeof *image, image->data, EGIS0575_P_PIXELS) &&
         !egis0575_p_overlap (result, sizeof *result, image->data, EGIS0575_P_PIXELS);
}

/* RVA 5CCC -> 5BD0: saturate the top N/8 brightest pixels to 255. */
static void
q_saturate_highlights (uint8_t *pixels)
{
  uint32_t histogram[256] = { 0 };
  int32_t quota = Q_N / 8;
  int32_t cutoff = 255;
  int32_t shift;

  for (int i = 0; i < Q_N; i++)
    histogram[pixels[i]]++;
  for (int j = 255; j >= 0; j--)
    {
      quota -= (int32_t) histogram[j];
      if (quota <= 0)
        break;
      cutoff--;
    }
  shift = 255 - cutoff;
  for (int i = 0; i < Q_N; i++)
    if (pixels[i] >= 255 - shift)
      pixels[i] = egis0575_p_sat_u8 ((int32_t) pixels[i] + shift);
  egis0575_p_erase (histogram, sizeof histogram);
}

/* RVA 13858: mean of a 16x16 block starting at (x0, y0). */
static int32_t
q_block_mean16 (const uint8_t *pixels, int x0, int y0)
{
  int32_t sum = 0;

  for (int y = 0; y < 16; y++)
    for (int x = 0; x < 16; x++)
      sum += pixels[(y0 + y) * Q_W + x0 + x];
  return sum / 256;
}

/* RVA 13C28 (threshold = 80): count tiles whose clipped 3x3 neighborhood lacks
 * a strict majority (> total/2) of coherence > 80 tiles. */
static int32_t
q_filter_invalid_blocks (const uint8_t coherence[Q_BN])
{
  int32_t invalid = 0;

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      {
        int total = 0, strong = 0;

        for (int y = egis0575_p_max_i (0, by - 1); y <= egis0575_p_min_i (Q_BH - 1, by + 1); y++)
          for (int x = egis0575_p_max_i (0, bx - 1); x <= egis0575_p_min_i (Q_BW - 1, bx + 1); x++)
            {
              total++;
              if (coherence[y * Q_BW + x] > 80)
                strong++;
            }
        if (strong <= total / 2)
          invalid++;
      }
  return invalid;
}

int
egis0575_p_quality (const Egis0575EImage *image, Egis0575PQualityResult *result)
{
  static const int corner_x[8] = { 0, Q_W - 17, Q_W - 17, 0, 31, 95, 95, 31 };
  static const int corner_y[8] = { 0, 0, Q_H - 17, Q_H - 17, 0, 0, Q_H - 17, Q_H - 17 };
  static const int corner_tile[8] = {
    0, Q_BW - 1, (Q_BH - 1) * Q_BW + (Q_BW - 1), (Q_BH - 1) * Q_BW,
    2, Q_BW - 3, (Q_BH - 1) * Q_BW + (Q_BW - 3), (Q_BH - 1) * Q_BW + 2,
  };
  QualityWorkspace *work;
  Egis0575PQualityResult computed;
  uint8_t direction[Q_BN], coherence[Q_BN];
  int32_t block_means[8];
  uint32_t sum = 0, mean;
  uint8_t high_mean = 0, otsu_threshold;
  int32_t dark_threshold, invalid_dir = 0, invalid_blocks;

  if (!q_arguments_valid (image, result))
    return EGIS0575_P_ERROR_ARGUMENT;
  work = malloc (sizeof *work);
  if (!work)
    return EGIS0575_P_ERROR_ALLOCATION;
  memset (&computed, 0, sizeof computed);
  memcpy (work->resampled, image->data, EGIS0575_P_PIXELS);

  if (egis0575_e_area_resample (work->resampled, EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT,
                                Q_W, Q_H) < 0)
    {
      egis0575_p_erase (work, sizeof *work);
      free (work);
      return EGIS0575_P_ERROR_ALLOCATION;
    }

  for (int i = 0; i < Q_N; i++)
    sum += work->resampled[i];
  mean = sum / Q_N;
  computed.mean = mean;

  if (mean >= 245)
    goto commit;

  memcpy (work->plane[0], work->resampled, Q_N);
  q_saturate_highlights (work->plane[0]);
  otsu_threshold = egis0575_p_otsu_core (work->plane[0], Q_N, 0, &high_mean, NULL);
  dark_threshold = (int32_t) high_mean - ((int32_t) high_mean - (int32_t) otsu_threshold) / 8;
  if (dark_threshold < 245)
    dark_threshold = 245;

  for (int k = 0; k < 8; k++)
    {
      block_means[k] = q_block_mean16 (work->plane[0], corner_x[k], corner_y[k]);
      if (block_means[k] < dark_threshold)
        {
          if (k < 4)
            computed.corner4++;
          computed.corner8++;
        }
    }

  egis0575_p_box (work->integral, work->resampled, work->plane[1], Q_W, Q_H, 1);
  egis0575_p_box (work->integral, work->plane[1], work->plane[2], Q_W, Q_H, 4);
  egis0575_p_local_normalize (work->integral, work->plane[1], work->plane[2],
                              work->plane[0], Q_W, Q_H);
  egis0575_p_box (work->integral, work->plane[2], work->plane[0], Q_W, Q_H, 1);
  egis0575_p_tile_coherence (work->plane[0], Q_W, Q_H, direction, coherence);

  for (int i = 0; i < Q_BN; i++)
    if ((uint8_t) (direction[i] - 4u) > 0x70u)
      invalid_dir++;
  invalid_blocks = q_filter_invalid_blocks (coherence);

  for (int k = 0; k < 8; k++)
    if (block_means[k] < dark_threshold && block_means[k] >= (int32_t) mean &&
        coherence[corner_tile[k]] < 80)
      {
        if (k < 4)
          computed.corner4--;
        computed.corner8--;
      }

  computed.quality = invalid_dir >= 2 * Q_BN / 3 ? 0 : 256 - (invalid_blocks << 8) / Q_BN;
  egis0575_p_erase (direction, sizeof direction);
  egis0575_p_erase (coherence, sizeof coherence);
  egis0575_p_erase (block_means, sizeof block_means);

commit:
  egis0575_p_erase (work, sizeof *work);
  free (work);
  memcpy (result, &computed, sizeof computed);
  egis0575_p_erase (&computed, sizeof computed);
  return EGIS0575_P_OK;
}

/* RVA 78B4 (vdm_finger_check_get): AD80 directly on the 103x52 VDM frame;
 * quality > 185 indicates a finger resting on the sensor (DLL status 29). */
int
egis0575_p_vdm_finger_check (const Egis0575EImage *vdm,
                             Egis0575PQualityResult *quality_out,
                             int *finger_present)
{
  Egis0575PQualityResult measured;
  int status;

  if (!egis0575_p_span_valid (vdm, sizeof *vdm) ||
      !egis0575_p_span_valid (finger_present, sizeof *finger_present) ||
      egis0575_p_overlap (vdm, sizeof *vdm, finger_present, sizeof *finger_present))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (quality_out &&
      (!egis0575_p_span_valid (quality_out, sizeof *quality_out) ||
       egis0575_p_overlap (quality_out, sizeof *quality_out, vdm, sizeof *vdm) ||
       egis0575_p_overlap (quality_out, sizeof *quality_out, finger_present, sizeof *finger_present)))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (vdm->width != EGIS0575_P_WIDTH || vdm->height != EGIS0575_P_HEIGHT ||
      !egis0575_p_span_valid (vdm->data, EGIS0575_P_PIXELS) ||
      egis0575_p_overlap (vdm, sizeof *vdm, vdm->data, EGIS0575_P_PIXELS) ||
      egis0575_p_overlap (finger_present, sizeof *finger_present, vdm->data, EGIS0575_P_PIXELS) ||
      (quality_out &&
       egis0575_p_overlap (quality_out, sizeof *quality_out, vdm->data, EGIS0575_P_PIXELS)))
    return EGIS0575_P_ERROR_ARGUMENT;

  memset (&measured, 0, sizeof measured);
  status = egis0575_p_quality (vdm, &measured);
  if (status != EGIS0575_P_OK)
    return status;

  *finger_present = measured.quality > EGIS0575_P_VDM_FINGER_THRESHOLD ? 1 : 0;
  if (quality_out)
    memcpy (quality_out, &measured, sizeof measured);
  egis0575_p_erase (&measured, sizeof measured);
  return EGIS0575_P_OK;
}
