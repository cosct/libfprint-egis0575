/*
 * Experimental EH575/model-5 image-type classifier, ported from
 * EgisTouchFPEngine0575.dll 3.7.1.1. Static evidence is the retained
 * refs/python-egistec-eh575/ghidra_dumps/EgisTouchFPEngine0575.c, supplemented
 * by the original x86-64 instructions (several decompiled returns are void).
 * DLL SHA-256: 4a469f19451e95900effbeecce2abd0660684946881ce4bee5f3590e6111da27.
 *
 * This is the full image-statistics / six-class pairwise model, not the
 * feature extractor's binarization-status test. It is intentionally separate
 * from production capture policy; synthetic agreement is not finger-quality
 * validation. No DLL, Windows runtime, or model file is needed at runtime.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-quality.h"
#include "egis0575-engine.h"

#include <stdlib.h>
#include <string.h>

#define Q_W EGIS0575_Q_WIDTH
#define Q_H EGIS0575_Q_HEIGHT
#define Q_N (Q_W * Q_H)
#define Q_BW (Q_W / 16)
#define Q_BH (Q_H / 16)
#define Q_BN (Q_BW * Q_BH)

/* Extracted from PE RVA 0x47d80 (file offset 0x46380), 15 x 8 signed LE i32.
 * RVA 0x4410 selects these coefficients for sensor model 5; RVA 0x8c40's
 * NULL-table defaults are a DIFFERENT model and must not be substituted. */
static const int32_t model_weights[EGIS0575_Q_PAIRS][EGIS0575_Q_FEATURES] = {
  { -658, 19389, -689, 4940, 1910, 1382, 624, 0 },
  { 597, -4802, -3551, 3491, 2691, -5076, 73, 9 },
  { -1310, -326, -1244, -4672, 5169, -8551, 492, 6304 },
  { -884, 2739, -126, 392, 4021, -9929, 1393, 3228 },
  { 769, 3352, -3948, 5020, 2911, -10717, -1820, 2828 },
  { 387, -35240, -1968, 3146, -236, -3288, -1764, 0 },
  { -1752, -3116, 10832, -10747, -2484, -3790, -1208, 826 },
  { -394, -2070, 7628, -4310, 2696, -10376, 158, 0 },
  { 38, -2118, 4435, -3205, 828, -8964, -1412, -2563 },
  { -2262, 5271, 5504, -4801, -970, 288, 522, 1351 },
  { -1223, 8388, 4717, 1448, 521, -6328, 1108, 727 },
  { -779, 6124, -1915, 5976, -634, -8658, -1694, 2561 },
  { 668, -4651, -10744, 733, 758, -6480, 4228, -6036 },
  { 2045, 5393, -8723, 9552, 378, -4049, 1638, -2053 },
  { 1450, -2134, -15965, 4365, -1230, 1220, -1247, -5830 },
};

/* PE RVA 0x481e0 (file offset 0x467e0), subtracted, not added. */
static const int32_t model_biases[EGIS0575_Q_PAIRS] = {
  1048086, -1039025, -1048374, -1048869, -2966012,
  -1048722, -4486615, -1048547, -3653259, -1338937,
  -1048356, -4083354, -5816566, 182018, -8064765,
};

/* PE RVA 0x38110: atan ratio in units of 1/16 of a direction bin. */
static const uint8_t direction_atan[129] = {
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
  uint8_t  first[Q_N];
  uint8_t  mean[Q_N];
  uint8_t  mapped[Q_N];
  uint8_t  range[Q_N];
  uint32_t integral[(Q_W + 1) * (Q_H + 1)];
} QWorkspace;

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

/* Explicit two's-complement wrap avoids signed-overflow UB in DLL dot products
 * and tensor sums. GCC/Clang provide the DLL's arithmetic signed right shift. */
static int32_t
q_i32 (uint32_t value)
{
  if (value <= INT32_MAX)
    return (int32_t) value;
  return -1 - (int32_t) (UINT32_MAX - value);
}

/* RVAs 0x7d90 / 0x7f60. The true return is the first best split byte, EAX at
 * 0x7f31 / 0x8069, NOT void as in the C export. Intensities >= 240 are omitted.
 * Strict '>' for the objective preserves the first threshold on ties. */
static uint8_t
q_histogram (const uint8_t *data, uint8_t *low_mean, uint8_t *high_mean)
{
  uint32_t histogram[256] = { 0 };
  uint32_t count = 0, sum = 0, left_count = 0, left_sum = 0;
  uint32_t best_left_count = 1, best_right_count = 1;
  uint32_t best_left_sum = 0, best_right_sum = 0;
  uint64_t best = 0;
  uint8_t threshold = 0;

  for (int i = 0; i < Q_N; i++)
    if (data[i] < 240)
      {
        histogram[data[i]]++;
        sum += data[i];
        count++;
      }

  for (int i = 0; i < 256; i++)
    if (histogram[i])
      {
        uint32_t right_count, right_sum;
        uint64_t objective;

        left_count += histogram[i];
        left_sum += histogram[i] * i;
        right_count = count - left_count;
        right_sum = sum - left_sum;
        if (!left_count || !right_count)
          continue;
        objective = (uint64_t) left_sum * left_sum * right_count / left_count +
                    (uint64_t) right_sum * right_sum * left_count / right_count -
                    (uint64_t) left_sum * right_sum * 2;
        if (objective > best)
          {
            best = objective;
            threshold = (uint8_t) i;
            best_left_count = left_count;
            best_right_count = right_count;
            best_left_sum = left_sum;
            best_right_sum = right_sum;
          }
      }

  if (low_mean)
    *low_mean = (uint8_t) (best_left_sum / best_left_count);
  if (high_mean)
    *high_mean = (uint8_t) (best_right_sum / best_right_count);
  return threshold;
}

/* RVA 0x80a0: two-slope mapping, not the feature engine's binarizer. */
static int
q_histogram_normalize (const uint8_t *src, uint8_t *dst, Egis0575QResult *result)
{
  uint8_t low, high, threshold;
  int pivot, lower_scale, upper_scale;

  threshold = q_histogram (src, &low, &high);
  result->histogram_threshold = threshold;
  result->histogram_low_mean = low;
  result->histogram_high_mean = high;
  if (!low || !high || threshold == low || threshold == high)
    return EGIS0575_Q_ERROR_HISTOGRAM;

  pivot = (uint8_t) ((threshold - low) * 150 / (high - low) + 70);
  lower_scale = (pivot - 70) * 16 / (threshold - low);
  upper_scale = (220 - pivot) * 16 / (high - threshold);
  for (int i = 0; i < Q_N; i++)
    {
      int value;

      if (src[i] < threshold)
        value = pivot - (threshold - src[i]) * lower_scale / 16;
      else
        value = pivot + (src[i] - threshold) * upper_scale / 16;
      dst[i] = (uint8_t) q_max (0, q_min (255, value));
    }
  return 0;
}

static void
q_integral (const uint8_t *data, uint32_t *integral)
{
  memset (integral, 0, (Q_W + 1) * sizeof *integral);
  for (int y = 0; y < Q_H; y++)
    {
      uint32_t row_sum = 0;

      integral[(y + 1) * (Q_W + 1)] = 0;
      for (int x = 0; x < Q_W; x++)
        {
          row_sum += data[y * Q_W + x];
          integral[(y + 1) * (Q_W + 1) + x + 1] =
            integral[y * (Q_W + 1) + x + 1] + row_sum;
        }
    }
}

static int
q_box_sum (const uint32_t *integral, int x0, int y0, int x1, int y1)
{
  return (int) (integral[y1 * (Q_W + 1) + x1] -
                integral[y0 * (Q_W + 1) + x1] -
                integral[y1 * (Q_W + 1) + x0] +
                integral[y0 * (Q_W + 1) + x0]);
}

/* RVA 0x10020 (radius 1) / 0x10210 (radius 4). Border windows shrink.
 * The full 3x3 window uses the DLL's approximate divide-by-nine expression;
 * replacing it with sum/9 changes constant images and the later statistics. */
static void
q_blur (const uint8_t *src, uint8_t *dst, int radius, uint32_t *integral)
{
  q_integral (src, integral);
  for (int y = 0; y < Q_H; y++)
    for (int x = 0; x < Q_W; x++)
      {
        int x0 = q_max (0, x - radius), x1 = q_min (Q_W, x + radius + 1);
        int y0 = q_max (0, y - radius), y1 = q_min (Q_H, y + radius + 1);
        int count = (x1 - x0) * (y1 - y0);
        int sum = q_box_sum (integral, x0, y0, x1, y1);

        if (radius == 1 && count == 9)
          dst[y * Q_W + x] = (uint8_t) ((sum >> 10) - (sum >> 6) + (sum >> 3));
        else
          dst[y * Q_W + x] = (uint8_t) (sum / count);
      }
}

/* RVA 0x81d0: classify overlapping 12x12 windows at stride 6. A window is
 * dark/light at >=135 matching pixels, not at the histogram split alone. */
static void
q_uniform_windows (const uint8_t *data, int32_t *dark, int32_t *light)
{
  uint8_t threshold = q_histogram (data, NULL, NULL);
  int dark_count = 0, light_count = 0, count = 0;

  for (int y = 0; y <= Q_H - 12; y += 6)
    for (int x = 0; x <= Q_W - 12; x += 6)
      {
        int below = 0;

        for (int dy = 0; dy < 12; dy++)
          for (int dx = 0; dx < 12; dx++)
            below += data[(y + dy) * Q_W + x + dx] < threshold;
        if (below >= 135)
          dark_count++;
        else if (144 - below >= 135)
          light_count++;
        count++;
      }
  *dark = dark_count * 100 / count;
  *light = light_count * 100 / count;
}

/* RVA 0x103e0. Normalise around a 9x9 mean by the 17x17 mean absolute
 * deviation. Low-range (<4) pixels are filled by their original-intensity
 * bucket mean, or by the mean of low-range pixels when that bucket is empty.
 * 'range' is the additional byte plane used by RVA 0x11740. */
static void
q_local_contrast (QWorkspace *work)
{
  uint32_t histogram_sum[64] = { 0 };
  uint32_t histogram_count[64] = { 0 };
  uint8_t *flags = work->mapped;
  int flat_sum = 0, flat_count = 0;

  for (int i = 0; i < Q_N; i++)
    flags[i] = (uint8_t) abs ((int) work->first[i] - work->mean[i]);
  q_integral (flags, work->integral);
  for (int y = 0; y < Q_H; y++)
    for (int x = 0; x < Q_W; x++)
      {
        int index = y * Q_W + x;
        int x0 = q_max (0, x - 8), x1 = q_min (Q_W, x + 9);
        int y0 = q_max (0, y - 8), y1 = q_min (Q_H, y + 9);
        int deviation = q_box_sum (work->integral, x0, y0, x1, y1) /
                        ((x1 - x0) * (y1 - y0));
        int low = q_max (0, work->mean[index] - deviation);
        int high = q_min (255, work->mean[index] + deviation);
        int range = high - low;
        int value = work->first[index];

        work->range[index] = (uint8_t) range;
        flags[index] = range < 4;
        if (range < 4)
          {
            work->mean[index] = (uint8_t) value;
            flat_sum += value;
            flat_count++;
          }
        else
          {
            int mapped = value <= low ? 0 : value >= high ? 255 : (value - low) * 255 / range;

            work->mean[index] = (uint8_t) mapped;
            histogram_sum[value >> 2] += mapped;
            histogram_count[value >> 2]++;
          }
      }

  for (int i = 0; i < 64; i++)
    if (histogram_count[i] > 1)
      histogram_sum[i] /= histogram_count[i];
  if (flat_count > 1)
    flat_sum /= flat_count;
  for (int i = 0; i < Q_N; i++)
    if (flags[i])
      {
        int bucket = work->mean[i] >> 2;

        work->mean[i] = (uint8_t) (histogram_count[bucket] ? histogram_sum[bucket] : (uint32_t) flat_sum);
      }
}

/* RVA 0x10b40: integer direction in 120 bins, including its x==0 special case. */
static uint8_t
q_direction (int x, int y)
{
  int ax, ay, value;

  if (!x)
    return y > 0 ? 90 : 30;
  ax = abs (x);
  ay = abs (y);
  if (ax < ay)
    value = 480 - direction_atan[(ay / 2 + ax * 128) / ay];
  else
    value = direction_atan[(ax / 2 + ay * 128) / ax];
  value = (value + 8) / 16;
  if (x < 0)
    {
      if (y >= 0 && value)
        value = 120 - value;
    }
  else if (y < 0)
    value = 60 - value;
  else
    value += 60;
  return (uint8_t) value;
}

/* The DLL's lookup chain at 0x11403..0x1147c is exactly nearest integer sqrt
 * for 0..65024 (all 65025 inputs checked against the extracted PE tables).
 * Use a bounded integer search, avoiding six approximation tables/floats. */
static uint8_t
q_coherence_sqrt (int value)
{
  int low = 0, high = 255;

  if (value >= 65025)
    return 255;
  while (low < high)
    {
      int mid = (low + high + 1) / 2;

      if (mid * mid <= value)
        low = mid;
      else
        high = mid - 1;
    }
  if ((low + 1) * (low + 1) - value < value - low * low)
    low++;
  return (uint8_t) low;
}

/* RVA 0x10c00: [1,4,1] gradient tensor in 16x16 tiles, then sum 3x3 tiles.
 * Only floor(width/16) x floor(height/16) tiles are emitted; bottom 8 rows do
 * not contribute tensor samples. Border gradients omit the outermost pixel.
 * The DLL uses a fixed /2304 even for the smaller border neighborhoods. */
static void
q_directions (const uint8_t *data, uint8_t *direction, uint8_t *coherence)
{
  uint32_t tensor[3][Q_BN] = { { 0 } };

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      for (int y = q_max (1, by * 16); y < q_min (Q_H - 1, (by + 1) * 16); y++)
        for (int x = q_max (1, bx * 16); x < q_min (Q_W - 1, (bx + 1) * 16); x++)
          {
            int p = y * Q_W + x;
            int diagonal = data[p + Q_W + 1] - data[p - Q_W - 1];
            int cross_diagonal = data[p - Q_W + 1] - data[p + Q_W - 1];
            int gx = diagonal + 4 * (data[p + 1] - data[p - 1]) + cross_diagonal;
            int gy = diagonal + 4 * (data[p + Q_W] - data[p - Q_W]) - cross_diagonal;
            int block = by * Q_BW + bx;

            tensor[0][block] += (uint32_t) (gx * gx);
            tensor[1][block] += (uint32_t) (gy * gy);
            tensor[2][block] += (uint32_t) (gx * gy);
          }

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      {
        uint32_t sum[3] = { 0 };
        int a, b, c, a36, b36, delta, cross, total, denominator, value;
        int index = by * Q_BW + bx;

        for (int y = q_max (0, by - 1); y <= q_min (Q_BH - 1, by + 1); y++)
          for (int x = q_max (0, bx - 1); x <= q_min (Q_BW - 1, bx + 1); x++)
            for (int k = 0; k < 3; k++)
              sum[k] += tensor[k][y * Q_BW + x];
        a = q_i32 (sum[0] + 1152u) / 2304;
        b = q_i32 (sum[1] + 1152u) / 2304;
        c = q_i32 (sum[2] + 1152u) / 2304;
        direction[index] = q_direction (a - b, c * 2);
        a36 = a / 36;
        b36 = b / 36;
        delta = (a36 >> 2) - (b36 >> 2);
        total = (a36 >> 2) + (b36 >> 2);
        cross = (c / 36 >> 2) * 2;
        denominator = total * total / 65025;
        if (a36 + b36 < 2500 || !denominator)
          value = 0;
        else
          value = (delta * delta + cross * cross) / denominator;
        coherence[index] = q_coherence_sqrt (value);
      }
}

/* RVA 0x115b0: mask direction when <= half of the clamped 3x3 neighborhood
 * has coherence >80. Returns the true invalid-block count used by 0x8400. */
static int
q_mask_directions (uint8_t *direction, const uint8_t *coherence)
{
  int invalid = 0;

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      {
        int count = 0, good = 0;

        for (int y = q_max (0, by - 1); y <= q_min (Q_BH - 1, by + 1); y++)
          for (int x = q_max (0, bx - 1); x <= q_min (Q_BW - 1, bx + 1); x++)
            {
              good += coherence[y * Q_BW + x] > 80;
              count++;
            }
        if (good <= count / 2)
          {
            direction[by * Q_BW + bx] = 255;
            invalid++;
          }
      }
  return invalid;
}

/* RVA 0x8400, plus its output helpers 0x8360 / 0x11740. Unlike the C export,
 * 0x8801 returns EAX = 256 - ((invalid << 8) / number_of_blocks). */
static int
q_statistics (QWorkspace *work, int32_t *features)
{
  uint8_t direction[Q_BN], coherence[Q_BN];
  int histogram[120] = { 0 };
  int mean = 0, valid = 0, coherence_sum = 0;
  int contrast_sum = 0, contrast_count = 0;
  int running = 0, best = 0;

  for (int i = 0; i < Q_N; i++)
    mean += work->mapped[i];
  if (mean / Q_N >= 245)
    {
      memset (features, 0, 7 * sizeof *features);
      return 0;
    }
  q_blur (work->mapped, work->first, 1, work->integral);
  q_uniform_windows (work->first, &features[1], &features[2]);
  q_blur (work->first, work->mean, 4, work->integral);
  q_local_contrast (work);
  q_blur (work->mean, work->mapped, 1, work->integral);
  q_directions (work->mapped, direction, coherence);
  features[0] = 256 - q_mask_directions (direction, coherence) * 256 / Q_BN;
  features[6] = (coherence[0] > 80) + (coherence[Q_BW - 1] > 80) +
                (coherence[(Q_BH - 1) * Q_BW] > 80) + (coherence[Q_BN - 1] > 80);

  for (int by = 0; by < Q_BH; by++)
    for (int bx = 0; bx < Q_BW; bx++)
      {
        int block = by * Q_BW + bx;

        if (direction[block] != 255)
          {
            coherence_sum += coherence[block];
            histogram[direction[block]]++;
            valid++;
          }
        /* The contrast helper tests COHERENCE !=255, not the direction mask.
         * Changing this to the apparently more natural direction test is wrong. */
        if (coherence[block] != 255)
          {
            contrast_count++;
            for (int dy = 0; dy < 16; dy++)
              for (int dx = 0; dx < 16; dx++)
                contrast_sum += work->range[(by * 16 + dy) * Q_W + bx * 16 + dx];
          }
      }
  if (!contrast_count)
    return EGIS0575_Q_ERROR_STATISTICS;
  features[3] = contrast_sum / contrast_count;
  features[5] = valid ? coherence_sum / valid : 0;
  for (int i = 0; i < 130; i++)
    {
      if (i >= 10)
        {
          best = q_max (best, running);
          running -= histogram[i - 10];
        }
      running += histogram[i % 120];
    }
  features[4] = valid ? best * 100 / valid : -1;
  return 0;
}

/* RVA 0x8830: post-vote corrections on UNSCALED statistics. Preserve the
 * independent if statements: a later rule can overwrite an earlier class. */
static int
q_adjust_class (int image_type, const int32_t *f)
{
  int area = f[0], dark = f[1], light = f[2], contrast = f[3];
  int direction = f[4], coherence = f[5], corners = f[6], mean = f[7];
  int adjusted_area = area, density = 0;

  if (light < 100)
    adjusted_area = area * 100 / (100 - light);
  if (light + dark < 100)
    density = ((contrast / 128 * (256 - mean) * area) / 65536 * 100) /
              (100 - light - dark);

  if (image_type == 0)
    {
      if ((area > 223 && contrast > 15900 && coherence > 135 && corners > 1) ||
          (area > 200 && contrast > 11800 && coherence > 171 && corners == 2) ||
          (density > 16 && contrast > 12000) ||
          (area > 220 && contrast > 9000 && dark > 20 && coherence > 119 && mean < 120) ||
          (area > 250 && light > 50 && contrast > 11500 && coherence > 150))
        image_type = 3;
      if ((area > 204 && light > 14 && contrast > 11500 && direction > 80 && coherence > 153) ||
          (area > 125 && light > 27 && contrast > 10300 && direction < 37 && corners < 3) ||
          (contrast > 9000 && direction == 100 && coherence > 119 && mean < 160) ||
          (area > 170 && contrast > 8200 && light > 25 && coherence > 129 && corners == 2))
        image_type = 4;
      if (area > 100 && light > 50 && contrast > 7000 && coherence > 135 && corners == 2)
        image_type = 5;
      if ((uint32_t) (density - 28) < 19 && area < 140 && mean < 130)
        image_type = 2;
    }
  else if (image_type == 2)
    {
      if ((area > 232 && dark > 49 && contrast > 8300 && coherence > 138 && corners > 2) ||
          (area > 220 && contrast > 15000 && coherence > 150 && corners > 1))
        image_type = 3;
      if ((adjusted_area > 161 && light > 27 && contrast > 6900 && coherence > 107 &&
           corners == 2 && mean > 143) ||
          (area > 172 && light > 29 && contrast > 10000 && mean > 154) ||
          (area > 148 && light > 54 && contrast > 9100 && coherence > 125 && mean > 208) ||
          (area > 180 && light > 15 && contrast > 13000 && coherence > 200 && corners < 3) ||
          (area > 200 && light > 16 && coherence > 169 && corners == 2) ||
          (area > 159 && light > 29 && coherence > 150 && corners == 2))
        image_type = 4;
      if (!corners && !coherence && !direction && !contrast && !light && !dark && !area && mean == 254)
        image_type = 1;
    }
  else if (image_type == 4 &&
           ((area > 240 && contrast > 15000 && light < 15) ||
            (area > 249 && contrast > 15000 && corners == 4)))
    image_type = 3;
  return image_type;
}

/* RVA 0x16680: 15 one-versus-one linear decisions in lexicographic pair
 * order. A zero decision votes for the second class; vote ties select the
 * first class. Scaling is arithmetic right shift for feature 3, not /32. */
static int
q_model (Egis0575QResult *result)
{
  static const int shifts[EGIS0575_Q_FEATURES] = { 2, 3, 3, -5, 3, 2, 8, 2 };
  int32_t scaled[EGIS0575_Q_FEATURES];
  int pair = 0, winner = 0;

  for (int i = 0; i < EGIS0575_Q_FEATURES; i++)
    if (shifts[i] < 0)
      scaled[i] = result->features[i] >> -shifts[i];
    else
      scaled[i] = q_i32 ((uint32_t) result->features[i] << shifts[i]);
  for (int a = 0; a < EGIS0575_Q_CLASSES - 1; a++)
    for (int b = a + 1; b < EGIS0575_Q_CLASSES; b++, pair++)
      {
        uint32_t decision = 0;

        for (int i = 0; i < EGIS0575_Q_FEATURES; i++)
          decision += (uint32_t) model_weights[pair][i] * (uint32_t) scaled[i];
        result->decisions[pair] = q_i32 (decision - (uint32_t) model_biases[pair]);
        result->votes[result->decisions[pair] > 0 ? a : b]++;
      }
  for (int i = 1; i < EGIS0575_Q_CLASSES; i++)
    if (result->votes[i] > result->votes[winner])
      winner = i;
  result->model_class = winner;
  result->image_type = q_adjust_class (winner, result->features);
  return result->image_type;
}

static int
q_result_init (Egis0575QResult *result)
{
  if (!result)
    return EGIS0575_Q_ERROR_ARGUMENT;
  memset (result, 0, sizeof *result);
  result->image_type = EGIS0575_Q_ERROR_ARGUMENT;
  result->model_class = -1;
  return 0;
}

int
egis0575_q_evaluate_features_for_test (const int32_t features[EGIS0575_Q_FEATURES],
                                        Egis0575QResult *result)
{
  int32_t copy[EGIS0575_Q_FEATURES];

  if (!features)
    {
      q_result_init (result);
      return EGIS0575_Q_ERROR_ARGUMENT;
    }
  memcpy (copy, features, sizeof copy);
  if (q_result_init (result) < 0)
    return EGIS0575_Q_ERROR_ARGUMENT;
  memcpy (result->features, copy, sizeof copy);
  return q_model (result);
}

int
egis0575_q_classify176 (const uint8_t *image, Egis0575QResult *result)
{
  QWorkspace *work;
  int status;
  int mean = 0;

  if (q_result_init (result) < 0 || !image)
    return EGIS0575_Q_ERROR_ARGUMENT;
  work = malloc (sizeof *work);
  if (!work)
    return result->image_type = EGIS0575_Q_ERROR_ALLOC;
  status = q_histogram_normalize (image, work->mapped, result);
  if (!status)
    {
      for (int i = 0; i < Q_N; i++)
        mean += work->mapped[i];
      result->features[7] = mean / Q_N;
      status = q_statistics (work, result->features);
    }
  free (work);
  if (status < 0)
    return result->image_type = status;
  return q_model (result);
}

int
egis0575_q_classify103 (const uint8_t *raw, Egis0575QResult *result)
{
  uint8_t image[Q_N] = { 0 };

  if (!raw)
    {
      q_result_init (result);
      return EGIS0575_Q_ERROR_ARGUMENT;
    }
  if (!result)
    return EGIS0575_Q_ERROR_ARGUMENT;
  memcpy (image, raw, EGIS0575_Q_RAW_WIDTH * EGIS0575_Q_RAW_HEIGHT);
  /* RVA 0x4410: same area resampler as feature extraction, not bilinear. */
  if (egis0575_e_area_resample (image, EGIS0575_Q_RAW_WIDTH, EGIS0575_Q_RAW_HEIGHT,
                                EGIS0575_Q_WIDTH, EGIS0575_Q_HEIGHT) < 0)
    {
      q_result_init (result);
      return result->image_type = EGIS0575_Q_ERROR_ALLOC;
    }
  return egis0575_q_classify176 (image, result);
}
