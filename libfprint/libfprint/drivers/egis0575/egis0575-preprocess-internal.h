/*
 * Shared internal helpers for offline EH575 Windows 3.7.2.1 preprocessing.
 * Pure static-inline header so standalone unit tests and the preprocess oracle
 * can compile arbitrary subsets of egis0575-preprocess*.c without extra link
 * objects or heap allocations.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define EGIS0575_P_MAX_TILES 50

static inline int
egis0575_p_min_i (int a, int b)
{
  return a < b ? a : b;
}

static inline int
egis0575_p_max_i (int a, int b)
{
  return a > b ? a : b;
}

static inline int32_t
egis0575_p_i32 (uint32_t value)
{
  return value <= INT32_MAX ? (int32_t) value :
         -1 - (int32_t) (UINT32_MAX - value);
}

/* Portable equivalent of x86 arithmetic SAR 2 (rounds toward -infinity). */
static inline int32_t
egis0575_p_sar2 (int32_t value)
{
  return value >= 0 ? value / 4 : -1 - (-(value + 1) / 4);
}

static inline uint8_t
egis0575_p_sat_u8 (int32_t value)
{
  return value <= 0 ? 0 : value >= 255 ? 255 : (uint8_t) value;
}

static inline int
egis0575_p_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static inline int
egis0575_p_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a;
  uintptr_t bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static inline void
egis0575_p_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = (volatile uint8_t *) buffer;

  while (size--)
    *bytes++ = 0;
}

/* RVAs 238F0 / 35310 (129 bytes) + 120-bin quadrant fold (5074..5107 / 13DAC). */
static inline uint8_t
egis0575_p_direction_code (int32_t delta, int32_t cross)
{
  static const uint8_t atan_lut[129] = {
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
  int32_t ax, ay, value;

  if (!delta)
    return cross > 0 ? 90 : 30;
  ax = delta < 0 ? -delta : delta;
  ay = cross < 0 ? -cross : cross;
  if (ax < ay)
    value = 480 - atan_lut[(ay / 2 + ax * 128) / ay];
  else
    value = atan_lut[(ax / 2 + ay * 128) / ax];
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

/* Nearest integer sqrt matching the 13DAC lookup table at 34F40 over [0,65024],
 * saturating to 255 at >=65025 and keeping the lower root on ties. */
static inline uint8_t
egis0575_p_coherence_root (uint32_t value)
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

static inline void
egis0575_p_integral (uint32_t *integral, const uint8_t *src, int w, int h)
{
  int iw = w + 1;

  memset (integral, 0, (size_t) iw * sizeof integral[0]);
  for (int y = 0; y < h; y++)
    {
      uint32_t row_sum = 0;
      int current = (y + 1) * iw;
      int previous = y * iw;

      integral[current] = 0;
      for (int x = 0; x < w; x++)
        {
          row_sum += src[y * w + x];
          integral[current + x + 1] = integral[previous + x + 1] + row_sum;
        }
    }
}

static inline uint32_t
egis0575_p_rect (const uint32_t *integral, int iw, int x0, int y0, int x1, int y1)
{
  return integral[y1 * iw + x1] - integral[y0 * iw + x1] -
         integral[y1 * iw + x0] + integral[y0 * iw + x0];
}

/* RVAs 14A6C (radius 1) and 14C04 (radius 4): full clipped 2D box average. */
static inline void
egis0575_p_box (uint32_t *integral, const uint8_t *src, uint8_t *dst,
                int w, int h, int radius)
{
  int iw = w + 1;

  egis0575_p_integral (integral, src, w, h);
  for (int y = 0; y < h; y++)
    {
      int y0 = egis0575_p_max_i (0, y - radius);
      int y1 = egis0575_p_min_i (h, y + radius + 1);

      for (int x = 0; x < w; x++)
        {
          int x0 = egis0575_p_max_i (0, x - radius);
          int x1 = egis0575_p_min_i (w, x + radius + 1);
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));

          dst[y * w + x] = (uint8_t) (egis0575_p_rect (integral, iw, x0, y0, x1, y1) / count);
        }
    }
}

/* RVA 1466C (radius 64): local contrast normalization from A and B. */
static inline void
egis0575_p_local_normalize (uint32_t *integral, const uint8_t *a, uint8_t *b,
                            uint8_t *difference, int w, int h)
{
  int iw = w + 1;
  int n = w * h;

  for (int i = 0; i < n; i++)
    difference[i] = (uint8_t) abs ((int) a[i] - b[i]);
  egis0575_p_integral (integral, difference, w, h);
  for (int y = 0; y < h; y++)
    {
      int y0 = egis0575_p_max_i (0, y - 64);
      int y1 = egis0575_p_min_i (h, y + 65);

      for (int x = 0; x < w; x++)
        {
          int x0 = egis0575_p_max_i (0, x - 64);
          int x1 = egis0575_p_min_i (w, x + 65);
          int index = y * w + x;
          uint32_t count = (uint32_t) ((x1 - x0) * (y1 - y0));
          int mean = (int) (egis0575_p_rect (integral, iw, x0, y0, x1, y1) / count);
          int lo = egis0575_p_max_i (0, b[index] - mean);
          int hi = egis0575_p_min_i (255, b[index] + mean);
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

/* RVA 13DAC: [1,4,1] gradient tensors in 16x16 tiles (bw*bh <= MAX_TILES)
 * followed by clipped 3x3 sums with fixed divisor 2304 and min_energy = 50.
 * direction_out is optional (NULL for corner-only mode). */
static inline void
egis0575_p_tile_coherence (const uint8_t *src, int w, int h,
                           uint8_t *direction_out, uint8_t *coherence_out)
{
  int bw = w / 16;
  int bh = h / 16;
  uint32_t tensor[3][EGIS0575_P_MAX_TILES] = { { 0 } };

  for (int by = 0; by < bh; by++)
    for (int bx = 0; bx < bw; bx++)
      for (int y = egis0575_p_max_i (1, by * 16); y < egis0575_p_min_i (h - 1, (by + 1) * 16); y++)
        for (int x = egis0575_p_max_i (1, bx * 16); x < egis0575_p_min_i (w - 1, (bx + 1) * 16); x++)
          {
            int p = y * w + x;
            int diagonal = src[p + w + 1] - src[p - w - 1];
            int cross_diagonal = src[p - w + 1] - src[p + w - 1];
            int gx = diagonal + 4 * (src[p + 1] - src[p - 1]) + cross_diagonal;
            int gy = diagonal + 4 * (src[p + w] - src[p - w]) - cross_diagonal;
            int block = by * bw + bx;

            tensor[0][block] += (uint32_t) (gx * gx);
            tensor[1][block] += (uint32_t) (gy * gy);
            tensor[2][block] += (uint32_t) (gx * gy);
          }

  for (int by = 0; by < bh; by++)
    for (int bx = 0; bx < bw; bx++)
      {
        uint32_t sum[3] = { 0 };
        int32_t a, b, c, a36, b36, delta, total, cross, denominator;
        uint32_t value = 0;
        int block = by * bw + bx;

        for (int y = egis0575_p_max_i (0, by - 1); y <= egis0575_p_min_i (bh - 1, by + 1); y++)
          for (int x = egis0575_p_max_i (0, bx - 1); x <= egis0575_p_min_i (bw - 1, bx + 1); x++)
            for (int k = 0; k < 3; k++)
              sum[k] += tensor[k][y * bw + x];
        a = egis0575_p_i32 (sum[0] + 1152u) / 2304;
        b = egis0575_p_i32 (sum[1] + 1152u) / 2304;
        c = egis0575_p_i32 (sum[2] + 1152u) / 2304;
        if (direction_out)
          direction_out[block] = egis0575_p_direction_code (a - b, 2 * c);

        a36 = a / 36;
        b36 = b / 36;
        delta = egis0575_p_sar2 (a36) - egis0575_p_sar2 (b36);
        total = egis0575_p_sar2 (a36) + egis0575_p_sar2 (b36);
        cross = 2 * egis0575_p_sar2 (c / 36);
        denominator = egis0575_p_i32 ((uint32_t) total * (uint32_t) total) / 65025;
        if (a36 + b36 >= 2500 && denominator != 0)
          {
            uint32_t numerator = (uint32_t) delta * (uint32_t) delta +
                                 (uint32_t) cross * (uint32_t) cross;

            value = (uint32_t) (egis0575_p_i32 (numerator) / denominator);
          }
        coherence_out[block] = egis0575_p_coherence_root (value);
      }

  egis0575_p_erase (tensor, sizeof tensor);
}

/* RVAs 57D0 / 55CC: integer Otsu with optional >=240 exclusion and class means.
 * Keeps separate unsigned divisions and strict '>' so ties keep the first bin. */
static inline uint8_t
egis0575_p_otsu_core (const uint8_t *pixels, size_t n, int exclude_ge240,
                      uint8_t *high_mean_out, uint8_t *low_mean_out)
{
  uint32_t histogram[256] = { 0 };
  uint32_t total_count = 0, total_sum = 0, left_count = 0, left_sum = 0;
  uint32_t best_right_sum = 0, best_right_count = 1;
  uint32_t best_left_sum = 0, best_left_count = 1;
  uint64_t best = 0;
  uint8_t threshold = 0;

  for (size_t i = 0; i < n; i++)
    {
      uint8_t value = pixels[i];

      if (!exclude_ge240 || value < 240)
        {
          histogram[value]++;
          total_count++;
          total_sum += value;
        }
    }
  for (int i = 0; i < 256; i++)
    if (histogram[i])
      {
        uint32_t right_count, right_sum;
        uint64_t l, r, s, q, score;

        left_count += histogram[i];
        left_sum += (uint32_t) i * histogram[i];
        right_count = total_count - left_count;
        right_sum = total_sum - left_sum;
        if (!left_count || !right_count)
          continue;

        l = (uint64_t) (int64_t) egis0575_p_i32 (left_count);
        r = (uint64_t) (int64_t) egis0575_p_i32 (right_count);
        s = (uint64_t) (int64_t) egis0575_p_i32 (left_sum);
        q = (uint64_t) (int64_t) egis0575_p_i32 (right_sum);
        score = (s * s * r) / l + (q * q * l) / r - 2u * s * q;
        if (score > best)
          {
            best = score;
            threshold = (uint8_t) i;
            best_right_sum = right_sum;
            best_right_count = right_count;
            best_left_sum = left_sum;
            best_left_count = left_count;
          }
      }
  if (high_mean_out)
    *high_mean_out = (uint8_t) (best_right_sum / best_right_count);
  if (low_mean_out)
    *low_mean_out = (uint8_t) (best_left_sum / best_left_count);
  egis0575_p_erase (histogram, sizeof histogram);
  return threshold;
}

static inline int32_t
egis0575_p_gain_from_threshold (uint8_t threshold, int32_t target)
{
  return threshold == 255 ? 16 :
         egis0575_p_i32 ((255u - (uint32_t) target) << 4) / (255 - threshold);
}
