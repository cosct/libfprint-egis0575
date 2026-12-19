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
c_min (int a, int b)
{
  return a < b ? a : b;
}

static int
c_max (int a, int b)
{
  return a > b ? a : b;
}

static int32_t
c_i32 (uint32_t value)
{
  if (value <= INT32_MAX)
    return (int32_t) value;
  return -1 - (int32_t) (UINT32_MAX - value);
}

/* Portable equivalent of the DLL's arithmetic SAR 2, including negative /36
 * quotients. Signed C division alone would instead truncate toward zero. */
static int32_t
c_sar2 (int32_t value)
{
  return value >= 0 ? value / 4 : -1 - (-(value + 1) / 4);
}

static int
c_native_image (const Egis0575EImage *image)
{
  return image && image->data && image->width == EGIS0575_P_WIDTH &&
         image->height == EGIS0575_P_HEIGHT;
}

static int
c_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
c_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a;
  uintptr_t bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static void
c_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

/* Reject output and descriptor/data aliases instead of corrupting the image or
 * its descriptor. This is an offline API guard, not a reverse-engineered DLL gate. */
static int
c_arguments_valid (const Egis0575EImage *image, const void *output, size_t size)
{
  if (!c_span_valid (image, sizeof *image) || !c_span_valid (output, size) ||
      c_overlap (output, size, image, sizeof *image))
    return 0;
  return c_native_image (image) &&
         c_span_valid (image->data, EGIS0575_P_PIXELS) &&
         !c_overlap (image, sizeof *image, image->data, EGIS0575_P_PIXELS) &&
         !c_overlap (output, size, image->data, EGIS0575_P_PIXELS);
}

static void
c_integral (CornerWorkspace *work, const uint8_t *src)
{
  memset (work->integral, 0, C_IW * sizeof work->integral[0]);
  for (int y = 0; y < C_H; y++)
    {
      uint32_t row_sum = 0;
      int current = (y + 1) * C_IW;
      int previous = y * C_IW;

      work->integral[current] = 0;
      for (int x = 0; x < C_W; x++)
        {
          row_sum += src[y * C_W + x];
          work->integral[current + x + 1] = work->integral[previous + x + 1] + row_sum;
        }
    }
}

static uint32_t
c_rectangle (const CornerWorkspace *work, int x0, int y0, int x1, int y1)
{
  return work->integral[y1 * C_IW + x1] - work->integral[y0 * C_IW + x1] -
         work->integral[y1 * C_IW + x0] + work->integral[y0 * C_IW + x0];
}

/* RVAs 14A6C (radius 1) and 14C04 (radius 4). Their sliding sums perform one
 * full two-dimensional division, including the smaller clipped border areas.
 * Do not replace this with two separately quantized one-dimensional blurs. */
static void
c_box (CornerWorkspace *work, const uint8_t *src, uint8_t *dst, int radius)
{
  c_integral (work, src);
  for (int y = 0; y < C_H; y++)
    {
      int y0 = c_max (0, y - radius);
      int y1 = c_min (C_H, y + radius + 1);

      for (int x = 0; x < C_W; x++)
        {
          int x0 = c_max (0, x - radius);
          int x1 = c_min (C_W, x + radius + 1);
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));

          dst[y * C_W + x] = (uint8_t) (c_rectangle (work, x0, y0, x1, y1) / count);
        }
    }
}

/* RVA 1466C, radius 64. A is the radius-1 image and B its radius-4 average.
 * The mean absolute difference is pooled before B is overwritten, preserving
 * the DLL's original-B center byte and its single final division. */
static void
c_local_normalize (CornerWorkspace *work)
{
  const uint8_t *a = work->plane[1];
  uint8_t *b = work->plane[2];
  uint8_t *difference = work->plane[0];

  for (int i = 0; i < C_N; i++)
    difference[i] = (uint8_t) abs ((int) a[i] - b[i]);
  c_integral (work, difference);
  for (int y = 0; y < C_H; y++)
    {
      int y0 = c_max (0, y - 64);
      int y1 = c_min (C_H, y + 65);

      for (int x = 0; x < C_W; x++)
        {
          int x0 = c_max (0, x - 64);
          int x1 = c_min (C_W, x + 65);
          int index = y * C_W + x;
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));
          int mean = (int) (c_rectangle (work, x0, y0, x1, y1) / count);
          int lo = c_max (0, b[index] - mean);
          int hi = c_min (255, b[index] + mean);
          int value = a[index];

          if (hi != lo)
            {
              if (value <= lo)
                value = 0;
              else if (value >= hi)
                value = 255;
              else
                value = 255 * (value - lo) / (hi - lo);
            }
          b[index] = (uint8_t) value;
        }
    }
}

/* The 13DAC lookup chain at 1450C..145A0, based at 34F40, was checked over
 * every q in [0,65024]: it is exactly nearest integer sqrt. Strict '<' keeps
 * the lower root on a tie. Values >=65025 take the DLL's saturated branch. */
static uint8_t
c_coherence_root (uint32_t value)
{
  uint32_t lo = 0, hi = 255;

  if (value >= 65025)
    return 255;
  while (lo < hi)
    {
      uint32_t mid = (lo + hi + 1) / 2;

      if (mid * mid <= value)
        lo = mid;
      else
        hi = mid - 1;
    }
  if ((lo + 1) * (lo + 1) - value < value - lo * lo)
    lo++;
  return (uint8_t) lo;
}

/* RVA 13DAC: [1,4,1] gradient tensors in complete 16x16 tiles, followed by
 * clipped 3x3 tile sums. Even border tiles use the fixed divisor 2304.
 * All tensor additions and the +1152 round term retain 32-bit wrap. */
static void
c_coherence (const uint8_t *src, uint8_t scores[4])
{
  uint32_t tensor[3][C_BN] = { { 0 } };
  uint8_t coherence[C_BN];

  for (int by = 0; by < C_BH; by++)
    for (int bx = 0; bx < C_BW; bx++)
      for (int y = c_max (1, by * 16); y < c_min (C_H - 1, (by + 1) * 16); y++)
        for (int x = c_max (1, bx * 16); x < c_min (C_W - 1, (bx + 1) * 16); x++)
          {
            int p = y * C_W + x;
            int diagonal = src[p + C_W + 1] - src[p - C_W - 1];
            int cross_diagonal = src[p - C_W + 1] - src[p + C_W - 1];
            int gx = diagonal + 4 * (src[p + 1] - src[p - 1]) + cross_diagonal;
            int gy = diagonal + 4 * (src[p + C_W] - src[p - C_W]) - cross_diagonal;
            int block = by * C_BW + bx;

            tensor[0][block] += (uint32_t) (gx * gx);
            tensor[1][block] += (uint32_t) (gy * gy);
            tensor[2][block] += (uint32_t) (gx * gy);
          }

  for (int by = 0; by < C_BH; by++)
    for (int bx = 0; bx < C_BW; bx++)
      {
        uint32_t sum[3] = { 0 };
        int32_t a, b, c, a36, b36, delta, total, cross, denominator;
        uint32_t value = 0;

        for (int y = c_max (0, by - 1); y <= c_min (C_BH - 1, by + 1); y++)
          for (int x = c_max (0, bx - 1); x <= c_min (C_BW - 1, bx + 1); x++)
            for (int k = 0; k < 3; k++)
              sum[k] += tensor[k][y * C_BW + x];
        a = c_i32 (sum[0] + 1152u) / 2304;
        b = c_i32 (sum[1] + 1152u) / 2304;
        c = c_i32 (sum[2] + 1152u) / 2304;
        a36 = a / 36;
        b36 = b / 36;
        delta = c_sar2 (a36) - c_sar2 (b36);
        total = c_sar2 (a36) + c_sar2 (b36);
        cross = 2 * c_sar2 (c / 36);
        denominator = c_i32 ((uint32_t) total * (uint32_t) total) / 65025;

        /* Even with arbitrary wrapped tensors, |a,b,c|<=932067 and their
         * /36 quotients lie in [-25890,25890]. SAR2 is [-6473,6472], so
         * delta^2+cross^2<=335171941<INT32_MAX. minEnergy=50 gives total>=624
         * whenever the 2500 gate passes: denominator>=5 and q cannot be
         * negative. The DLL's unchecked negative LUT index is unreachable. */
        if (a36 + b36 >= 2500 && denominator != 0)
          {
            uint32_t numerator = (uint32_t) delta * (uint32_t) delta +
                                 (uint32_t) cross * (uint32_t) cross;

            value = (uint32_t) (c_i32 (numerator) / denominator);
          }
        coherence[by * C_BW + bx] = c_coherence_root (value);
      }

  scores[0] = coherence[0];
  scores[1] = coherence[C_BW - 1];
  scores[2] = coherence[(C_BH - 1) * C_BW];
  scores[3] = coherence[C_BN - 1];
  c_erase (tensor, sizeof tensor);
  c_erase (coherence, sizeof coherence);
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
      c_erase (work, sizeof *work);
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
      c_box (work, work->plane[0], work->plane[1], 1);
      c_box (work, work->plane[1], work->plane[2], 4);
      c_local_normalize (work);
      c_box (work, work->plane[2], work->plane[0], 1);
      c_coherence (work->plane[0], result);
    }
  c_erase (work, sizeof *work);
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
