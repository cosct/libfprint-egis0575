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

#include <stdlib.h>
#include <string.h>

#define Q_W 144
#define Q_H 80
#define Q_N (Q_W * Q_H)
#define Q_BW (Q_W / 16)
#define Q_BH (Q_H / 16)
#define Q_BN (Q_BW * Q_BH)
#define Q_IW (Q_W + 1)

/* RVA 35310 (identical byte-for-byte to 238F0 / quality.c direction_atan). */
static const uint8_t quality_atan[129] = {
  0, 2, 5, 7, 10, 12, 14, 17, 19, 21, 24, 26, 29, 31, 33, 36,
  38, 40, 43, 45, 47, 50, 52, 54, 57, 59, 61, 64, 66, 68, 70, 73,
  75, 77, 79, 82, 84, 86, 88, 90, 93, 95, 97, 99, 101, 103, 105, 108,
  110, 112, 114, 116, 118, 120, 122, 124, 126, 128, 130, 132, 134, 136, 138, 140,
  142, 144, 145, 147, 149, 151, 153, 155, 157, 158, 160, 162, 164, 165, 167, 169,
  171, 172, 174, 176, 177, 179, 181, 182, 184, 186, 187, 189, 190, 192, 194, 195,
  197, 198, 200, 201, 203, 204, 206, 207, 209, 210, 211, 213, 214, 216, 217, 218,
  220, 221, 222, 224, 225, 226, 228, 229, 230, 231, 233, 234, 235, 236, 238, 239,
  240,
};

typedef struct
{
  uint8_t  resampled[Q_N];
  uint8_t  plane[3][Q_N];
  uint32_t integral[Q_IW * (Q_H + 1)];
} QualityWorkspace;

static int
q_min (int a, int b)
{
  return a < b ? a : b;
}

static int
q_max (int a, int b)
{
  return a > b ? a : b;
}

static int32_t
q_i32 (uint32_t value)
{
  if (value <= INT32_MAX)
    return (int32_t) value;
  return -1 - (int32_t) (UINT32_MAX - value);
}

static int32_t
q_sar2 (int32_t value)
{
  return value >= 0 ? value / 4 : -1 - (-(value + 1) / 4);
}

static int
q_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
q_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a, bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static void
q_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

static int
q_arguments_valid (const Egis0575EImage *image, const Egis0575PQualityResult *result)
{
  if (!q_span_valid (image, sizeof *image) || !q_span_valid (result, sizeof *result) ||
      q_overlap (image, sizeof *image, result, sizeof *result))
    return 0;
  return image->width == EGIS0575_P_WIDTH && image->height == EGIS0575_P_HEIGHT &&
         q_span_valid (image->data, EGIS0575_P_PIXELS) &&
         !q_overlap (image, sizeof *image, image->data, EGIS0575_P_PIXELS) &&
         !q_overlap (result, sizeof *result, image->data, EGIS0575_P_PIXELS);
}

static void
q_integral (QualityWorkspace *work, const uint8_t *src)
{
  memset (work->integral, 0, Q_IW * sizeof work->integral[0]);
  for (int y = 0; y < Q_H; y++)
    {
      uint32_t row_sum = 0;
      int current = (y + 1) * Q_IW;
      int previous = y * Q_IW;

      work->integral[current] = 0;
      for (int x = 0; x < Q_W; x++)
        {
          row_sum += src[y * Q_W + x];
          work->integral[current + x + 1] = work->integral[previous + x + 1] + row_sum;
        }
    }
}

static uint32_t
q_rectangle (const QualityWorkspace *work, int x0, int y0, int x1, int y1)
{
  return work->integral[y1 * Q_IW + x1] - work->integral[y0 * Q_IW + x1] -
         work->integral[y1 * Q_IW + x0] + work->integral[y0 * Q_IW + x0];
}

/* RVAs 14A6C (radius 1) and 14C04 (radius 4): full clipped 2D box average. */
static void
q_box (QualityWorkspace *work, const uint8_t *src, uint8_t *dst, int radius)
{
  q_integral (work, src);
  for (int y = 0; y < Q_H; y++)
    {
      int y0 = q_max (0, y - radius);
      int y1 = q_min (Q_H, y + radius + 1);

      for (int x = 0; x < Q_W; x++)
        {
          int x0 = q_max (0, x - radius);
          int x1 = q_min (Q_W, x + radius + 1);
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));

          dst[y * Q_W + x] = (uint8_t) (q_rectangle (work, x0, y0, x1, y1) / count);
        }
    }
}

/* RVA 1466C (radius 64): local contrast normalization from A=plane[1], B=plane[2]. */
static void
q_local_normalize (QualityWorkspace *work)
{
  const uint8_t *a = work->plane[1];
  uint8_t *b = work->plane[2];
  uint8_t *difference = work->plane[0];

  for (int i = 0; i < Q_N; i++)
    difference[i] = (uint8_t) abs ((int) a[i] - b[i]);
  q_integral (work, difference);
  for (int y = 0; y < Q_H; y++)
    {
      int y0 = q_max (0, y - 64);
      int y1 = q_min (Q_H, y + 65);

      for (int x = 0; x < Q_W; x++)
        {
          int x0 = q_max (0, x - 64);
          int x1 = q_min (Q_W, x + 65);
          int index = y * Q_W + x;
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));
          int mean = (int) (q_rectangle (work, x0, y0, x1, y1) / count);
          int lo = q_max (0, b[index] - mean);
          int hi = q_min (255, b[index] + mean);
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
      {
        int32_t v = (int32_t) pixels[i] + shift;

        pixels[i] = v >= 255 ? 255 : v <= 0 ? 0 : (uint8_t) v;
      }
  q_erase (histogram, sizeof histogram);
}

/* RVA 55AC -> 55CC(a6=0): full-range 0..255 integer Otsu returning threshold
 * and upper-class mean (0 when no split updates the best score). */
static uint8_t
q_full_otsu (const uint8_t *pixels, uint8_t *high_mean_out)
{
  uint32_t histogram[256] = { 0 };
  uint32_t total_sum = 0, left_count = 0, left_sum = 0;
  uint32_t best_right_sum = 0, best_right_count = 1;
  uint64_t best = 0;
  uint8_t threshold = 0;

  for (int i = 0; i < Q_N; i++)
    {
      histogram[pixels[i]]++;
      total_sum += pixels[i];
    }
  for (int i = 0; i < 256; i++)
    if (histogram[i])
      {
        uint32_t right_count, right_sum;
        uint64_t l, r, s, q, score;

        left_count += histogram[i];
        left_sum += (uint32_t) i * histogram[i];
        right_count = Q_N - left_count;
        right_sum = total_sum - left_sum;
        if (!left_count || !right_count)
          continue;

        l = (uint64_t) (int64_t) q_i32 (left_count);
        r = (uint64_t) (int64_t) q_i32 (right_count);
        s = (uint64_t) (int64_t) q_i32 (left_sum);
        q = (uint64_t) (int64_t) q_i32 (right_sum);
        score = (s * s * r) / l + (q * q * l) / r - 2u * s * q;
        if (score > best)
          {
            best = score;
            threshold = (uint8_t) i;
            best_right_sum = right_sum;
            best_right_count = right_count;
          }
      }
  *high_mean_out = (uint8_t) (best_right_sum / best_right_count);
  q_erase (histogram, sizeof histogram);
  return threshold;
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

static uint8_t
q_direction_code (int32_t delta, int32_t cross)
{
  int32_t ax, ay, value;

  if (!delta)
    return cross > 0 ? 90 : 30;
  ax = delta < 0 ? -delta : delta;
  ay = cross < 0 ? -cross : cross;
  if (ax < ay)
    value = 480 - quality_atan[(ay / 2 + ax * 128) / ay];
  else
    value = quality_atan[(ax / 2 + ay * 128) / ax];
  value = (value + 8) / 16;
  if (delta < 0)
    {
      if (cross >= 0 && value)
        value = 120 - value;
    }
  else if (cross < 0)
    value = 60 - value;
  else
    value += 60;
  return (uint8_t) value;
}

static uint8_t
q_coherence_root (uint32_t value)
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

/* RVA 13DAC: 9x5 tile direction and coherence maps, min_energy = 50. */
static void
q_directions_and_coherence (const uint8_t *src, uint8_t direction[Q_BN],
                            uint8_t coherence[Q_BN])
{
  uint32_t tensor[3][Q_BN] = { { 0 } };

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      for (int y = q_max (1, by * 16); y < q_min (Q_H - 1, (by + 1) * 16); y++)
        for (int x = q_max (1, bx * 16); x < q_min (Q_W - 1, (bx + 1) * 16); x++)
          {
            int p = y * Q_W + x;
            int diagonal = src[p + Q_W + 1] - src[p - Q_W - 1];
            int cross_diagonal = src[p - Q_W + 1] - src[p + Q_W - 1];
            int gx = diagonal + 4 * (src[p + 1] - src[p - 1]) + cross_diagonal;
            int gy = diagonal + 4 * (src[p + Q_W] - src[p - Q_W]) - cross_diagonal;
            int block = by * Q_BW + bx;

            tensor[0][block] += (uint32_t) (gx * gx);
            tensor[1][block] += (uint32_t) (gy * gy);
            tensor[2][block] += (uint32_t) (gx * gy);
          }

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      {
        uint32_t sum[3] = { 0 };
        int32_t a, b, c, a36, b36, delta, total, cross, denominator;
        uint32_t value = 0;
        int block = by * Q_BW + bx;

        for (int y = q_max (0, by - 1); y <= q_min (Q_BH - 1, by + 1); y++)
          for (int x = q_max (0, bx - 1); x <= q_min (Q_BW - 1, bx + 1); x++)
            for (int k = 0; k < 3; k++)
              sum[k] += tensor[k][y * Q_BW + x];
        a = q_i32 (sum[0] + 1152u) / 2304;
        b = q_i32 (sum[1] + 1152u) / 2304;
        c = q_i32 (sum[2] + 1152u) / 2304;
        direction[block] = q_direction_code (a - b, 2 * c);

        a36 = a / 36;
        b36 = b / 36;
        delta = q_sar2 (a36) - q_sar2 (b36);
        total = q_sar2 (a36) + q_sar2 (b36);
        cross = 2 * q_sar2 (c / 36);
        denominator = q_i32 ((uint32_t) total * (uint32_t) total) / 65025;
        if (a36 + b36 >= 2500 && denominator != 0)
          {
            uint32_t numerator = (uint32_t) delta * (uint32_t) delta +
                                 (uint32_t) cross * (uint32_t) cross;

            value = (uint32_t) (q_i32 (numerator) / denominator);
          }
        coherence[block] = q_coherence_root (value);
      }
  q_erase (tensor, sizeof tensor);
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

        for (int y = q_max (0, by - 1); y <= q_min (Q_BH - 1, by + 1); y++)
          for (int x = q_max (0, bx - 1); x <= q_min (Q_BW - 1, bx + 1); x++)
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
      q_erase (work, sizeof *work);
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
  otsu_threshold = q_full_otsu (work->plane[0], &high_mean);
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

  q_box (work, work->resampled, work->plane[1], 1);
  q_box (work, work->plane[1], work->plane[2], 4);
  q_local_normalize (work);
  q_box (work, work->plane[2], work->plane[0], 1);
  q_directions_and_coherence (work->plane[0], direction, coherence);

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
  q_erase (direction, sizeof direction);
  q_erase (coherence, sizeof coherence);
  q_erase (block_means, sizeof block_means);

commit:
  q_erase (work, sizeof *work);
  free (work);
  memcpy (result, &computed, sizeof computed);
  q_erase (&computed, sizeof computed);
  return EGIS0575_P_OK;
}
