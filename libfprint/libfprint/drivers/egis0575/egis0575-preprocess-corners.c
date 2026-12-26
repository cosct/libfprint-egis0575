/*
 * Offline observable part of Windows 3.7.2.1 RVA 0x7A34, model 5 (103x52).
 * EgisTouchFP0575.dll SHA-256:
 * 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
 *
 * Evidence is read-only x86-64 disassembly, not an executed Windows pipeline.
 * 7A34 -> 5910 -> 14E80 (JMP 138A0, mode 3, NULL corner-count output) ->
 * 9E04 -> 5B9C. Mode 3 returns the second, coherence image; 13C28 changes
 * only the unused direction image. No old six-class quality model is used.
 * The source-global 0x33920 gate, capture, bad-mask repair and flip are outside
 * these two APIs. Allocation/argument errors are safe offline contracts, not
 * claims about the DLL's unchecked allocation or alias behavior.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"
#include "egis0575-preprocess-internal.h"

#include <stdlib.h>
#include <string.h>

#define C_W 160
#define C_H 80
#define C_N (C_W * C_H)
#define C_BW (C_W / 16)
#define C_BH (C_H / 16)
#define C_BN (C_BW * C_BH)
#define C_IW (C_W + 1)

/* All planes are completely written before use. One allocation also owns the
 * integral workspace; the reused engine resampler owns its separate scratch. */
typedef struct
{
  uint8_t  plane[3][C_N];
  uint32_t integral[C_IW * (C_H + 1)];
} CornerWorkspace;

static int
c_native_image (const Egis0575EImage *image)
{
  return image && image->data && image->width == EGIS0575_P_WIDTH &&
         image->height == EGIS0575_P_HEIGHT;
}

/* Reject output and descriptor/data aliases instead of corrupting the image or
 * its descriptor. This is an offline API guard, not a reverse-engineered DLL gate. */
static int
c_arguments_valid (const Egis0575EImage *image, const void *output, size_t size)
{
  if (!egis0575_p_span_valid (image, sizeof *image) || !egis0575_p_span_valid (output, size) ||
      egis0575_p_overlap (output, size, image, sizeof *image))
    return 0;
  return c_native_image (image) &&
         egis0575_p_span_valid (image->data, EGIS0575_P_PIXELS) &&
         !egis0575_p_overlap (image, sizeof *image, image->data, EGIS0575_P_PIXELS) &&
         !egis0575_p_overlap (output, size, image->data, EGIS0575_P_PIXELS);
}

static void
c_coherence (const uint8_t *src, uint8_t scores[4])
{
  uint8_t coherence[C_BN];

  egis0575_p_tile_coherence (src, C_W, C_H, NULL, coherence);
  scores[0] = coherence[0];
  scores[1] = coherence[C_BW - 1];
  scores[2] = coherence[(C_BH - 1) * C_BW];
  scores[3] = coherence[C_BN - 1];
  egis0575_p_erase (coherence, sizeof coherence);
}

int
egis0575_p_corner_scores (const Egis0575EImage *image, uint8_t scores[4])
{
  CornerWorkspace *work;
  uint8_t result[4];
  uint32_t sum = 0;

  if (!c_arguments_valid (image, scores, sizeof result))
    return EGIS0575_P_ERROR_ARGUMENT;
  work = malloc (sizeof *work);
  if (!work)
    return EGIS0575_P_ERROR_ALLOCATION;
  memcpy (work->plane[0], image->data, EGIS0575_P_PIXELS);

  /* 5910 matches e_area_resample: sy=(52<<10)/80=665, sx=(103<<10)/160=659;
   * vertical scratch and horizontal output each use sum=step/2 then /step.
   * Its x86-64 loops at 599E..5A4F / 5A62..5B16 were checked directly against
   * the engine helper. Scratch failure is propagated instead of classifying
   * the DLL's unresampled/uninitialized buffer. */
  if (egis0575_e_area_resample (work->plane[0], EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT,
                              C_W, C_H) < 0)
    {
      egis0575_p_erase (work, sizeof *work);
      free (work);
      return EGIS0575_P_ERROR_ALLOCATION;
    }
  for (int i = 0; i < C_N; i++)
    sum += work->plane[0][i];

  /* RVA 138A0: mean>=245 returns without mode-3 image replacement.
   * 7A34 still samples bytes 0,9,40,49 of the resampled pixels, not zeroes. */
  if (sum / C_N >= 245)
    {
      result[0] = work->plane[0][0];
      result[1] = work->plane[0][9];
      result[2] = work->plane[0][40];
      result[3] = work->plane[0][49];
    }
  else
    {
      egis0575_p_box (work->integral, work->plane[0], work->plane[1], C_W, C_H, 1);
      egis0575_p_box (work->integral, work->plane[1], work->plane[2], C_W, C_H, 4);
      egis0575_p_local_normalize (work->integral, work->plane[1], work->plane[2],
                                  work->plane[0], C_W, C_H);
      egis0575_p_box (work->integral, work->plane[2], work->plane[0], C_W, C_H, 1);
      c_coherence (work->plane[0], result);
    }
  egis0575_p_erase (work, sizeof *work);
  free (work);
  memcpy (scores, result, sizeof result);
  return EGIS0575_P_OK;
}

int
egis0575_p_normalize_corners (Egis0575EImage *image, int32_t black_flag,
                                uint32_t *offset)
{
  uint8_t scores[4];
  uint32_t sum[2] = { 0 }, count[2] = { 0 };
  uint32_t magnitude = 0;
  int32_t adjustment = 0;
  int apply = 0;
  int status;

  if (!c_arguments_valid (image, offset, sizeof *offset))
    return EGIS0575_P_ERROR_ARGUMENT;
  status = egis0575_p_corner_scores (image, scores);
  if (status != EGIS0575_P_OK)
    return status;

  /* 9E04: classify each original 8x8 corner using its corresponding score.
   * Score 60..120 inclusive is ignored, not a third mean or a finger class. */
  for (int corner = 0; corner < 4; corner++)
    {
      int group = scores[corner] < 60 ? 0 : scores[corner] > 120 ? 1 : -1;
      int x0 = (corner & 1) ? EGIS0575_P_WIDTH - 8 : 0;
      int y0 = (corner & 2) ? EGIS0575_P_HEIGHT - 8 : 0;

      if (group < 0)
        continue;
      for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
          sum[group] += image->data[(y0 + y) * EGIS0575_P_WIDTH + x0 + x];
      count[group] += 64;
    }
  if (count[0])
    {
      int32_t low = (int32_t) (sum[0] / count[0]);
      int32_t high = count[1] ? (int32_t) (sum[1] / count[1]) : 0;

      if (black_flag == 0)
        {
          if (low >= high)
            {
              magnitude = (uint32_t) (255 - low);
              adjustment = (int32_t) magnitude;
              apply = 1;
            }
        }
      else if (!(high > 0 && low > high))
        {
          magnitude = (uint32_t) low;
          adjustment = -low;
          apply = 1;
        }
    }
  if (apply)
    {
      /* 5B9C only mutates after all allocating work succeeds. The already
       * validated native dimensions cannot fail add_offset's argument guard. */
      status = egis0575_p_add_offset (image, adjustment);
      if (status != EGIS0575_P_OK)
        return status;
    }
  *offset = magnitude;
  return EGIS0575_P_OK;
}
