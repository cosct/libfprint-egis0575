/*
 * Offline UMDF 3.7.2.1 154E8 finger-presence / ridge-band detector and
 * A55C/A30C multi-frame selection state machine.
 * Reference EgisTouchFP0575.dll SHA-256:
 * 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
 *
 * Pure read-only x86-64 disassembly port of:
 *   154E8 -> 132EC (5358 median, 57B0 Otsu<240, 13524, 2x 1341C)
 *         -> 13604(a4=5) (557C Otsu<240 spread, 131E4/130D8/1355C 12 scan bands)
 *   A55C (state 20, up to 5 frames) and A30C (state 21, up to 10 frames).
 *
 * Argument/alias guards, atomic state updates and workspace wiping are offline
 * host contracts. No USB I/O, TLS or runtime policy is implemented here.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"

#include <stdlib.h>
#include <string.h>

#define S_W EGIS0575_P_WIDTH
#define S_H EGIS0575_P_HEIGHT
#define S_N EGIS0575_P_PIXELS

typedef struct
{
  uint8_t primary[S_N];
  uint8_t scratch[S_N];
} FingerWorkspace;

static int32_t
s_i32 (uint32_t value)
{
  if (value <= INT32_MAX)
    return (int32_t) value;
  return -1 - (int32_t) (UINT32_MAX - value);
}

static int
s_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
s_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a, bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static void
s_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

/* RVA 55CC(a6=1): integer Otsu excluding intensities >= 240, returning
 * threshold and both class means (0 if no split updates the best score). */
static uint8_t
s_otsu_below240 (const uint8_t *pixels, uint8_t *high_mean_out, uint8_t *low_mean_out)
{
  uint32_t histogram[256] = { 0 };
  uint32_t total_count = 0, total_sum = 0, left_count = 0, left_sum = 0;
  uint32_t best_right_sum = 0, best_right_count = 1;
  uint32_t best_left_sum = 0, best_left_count = 1;
  uint64_t best = 0;
  uint8_t threshold = 0;

  for (int i = 0; i < S_N; i++)
    if (pixels[i] < 240)
      {
        histogram[pixels[i]]++;
        total_count++;
        total_sum += pixels[i];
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

        l = (uint64_t) (int64_t) s_i32 (left_count);
        r = (uint64_t) (int64_t) s_i32 (right_count);
        s = (uint64_t) (int64_t) s_i32 (left_sum);
        q = (uint64_t) (int64_t) s_i32 (right_sum);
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
  s_erase (histogram, sizeof histogram);
  return threshold;
}

/* RVA 5358: 3x3 median filter on interior pixels; border pixels unchanged. */
static void
s_median3x3 (const uint8_t *src, uint8_t *dst)
{
  memcpy (dst, src, S_N);
  for (int y = 1; y < S_H - 1; y++)
    for (int x = 1; x < S_W - 1; x++)
      {
        uint8_t w[9];
        int p = (y - 1) * S_W + (x - 1);

        w[0] = src[p];
        w[1] = src[p + 1];
        w[2] = src[p + 2];
        w[3] = src[p + S_W];
        w[4] = src[p + S_W + 1];
        w[5] = src[p + S_W + 2];
        w[6] = src[p + 2 * S_W];
        w[7] = src[p + 2 * S_W + 1];
        w[8] = src[p + 2 * S_W + 2];
        for (int i = 8; i > 0; i--)
          for (int j = 0; j < i; j++)
            if (w[j] > w[j + 1])
              {
                uint8_t t = w[j];

                w[j] = w[j + 1];
                w[j + 1] = t;
              }
        dst[y * S_W + x] = w[4];
      }
}

/* RVA 1341C: 2-step dark-region propagation into brighter right/down neighbors. */
static void
s_propagate_dark (uint8_t *pixels, uint8_t *flags, uint8_t high_mean)
{
  memset (flags, 0, S_N);
  for (int y = 0; y < S_H - 1; y++)
    for (int x = 0; x < S_W - 1; x++)
      {
        int p = y * S_W + x;

        if (flags[p] <= 1 && pixels[p] < high_mean)
          {
            int down = (y + 1) * S_W + x;
            int right = p + 1;
            uint8_t inc = flags[p] != 0 ? 2 : 1;

            if (pixels[down] > high_mean)
              {
                pixels[down] = (uint8_t) (pixels[down] - high_mean);
                flags[down] = (uint8_t) (flags[down] + inc);
              }
            if (pixels[p] < high_mean && pixels[right] > high_mean)
              {
                pixels[right] = (uint8_t) (pixels[right] - high_mean);
                flags[right] = (uint8_t) (flags[right] + inc);
              }
          }
      }
}

/* RVA 132EC: detect percentage (0..100), or -2 when Otsu threshold == 0. */
static int
s_detect_percentage (const uint8_t *pixels, int32_t *percentage_out)
{
  FingerWorkspace *work = malloc (sizeof *work);
  uint8_t high_mean = 0, low_mean = 0, threshold;
  int32_t count = 0;

  if (!work)
    return EGIS0575_P_ERROR_ALLOCATION;
  s_median3x3 (pixels, work->primary);
  threshold = s_otsu_below240 (work->primary, &high_mean, &low_mean);
  if (threshold == 0)
    {
      s_erase (work, sizeof *work);
      free (work);
      *percentage_out = EGIS0575_P_DETECT_PCT_NO_SPLIT;
      return EGIS0575_P_OK;
    }

  /* RVA 13524: saturating subtract high_mean on every byte < high_mean (sets 0). */
  for (int i = 0; i < S_N; i++)
    if (work->primary[i] < high_mean)
      work->primary[i] = 0;

  s_propagate_dark (work->primary, work->scratch, high_mean);
  s_propagate_dark (work->primary, work->scratch, high_mean);

  for (int i = 0; i < S_N; i++)
    if (work->primary[i] < threshold)
      count++;

  s_erase (work, sizeof *work);
  free (work);
  *percentage_out = 100 * count / S_N;
  return EGIS0575_P_OK;
}

/* RVA 1355C: 8-sample peak-to-valley contrast when peak/valley spacing is 2..5. */
static uint8_t
s_window8_contrast (const uint8_t *base, int stride)
{
  uint8_t min_val = 255, max_val = 0;
  int min_idx = 0, max_idx = 0;

  for (int i = 0; i < 8; i++)
    {
      uint8_t v = base[i * stride];

      if (v < min_val)
        {
          min_val = v;
          min_idx = i;
        }
      if (v > max_val)
        {
          max_val = v;
          max_idx = i;
        }
    }
  if (max_val <= min_val)
    return 0;
  {
    int dist = max_idx > min_idx ? max_idx - min_idx : min_idx - max_idx;

    if ((uint32_t) (dist - 2) > 3u)
      return 0;
  }
  return (uint8_t) (max_val - min_val);
}

/* RVA 131E4 (a5 = 5): 5-row horizontal band around center_y. */
static int
s_horizontal_band (const uint8_t *pixels, int center_y, int threshold)
{
  int passing = 0;

  for (int y = center_y - 2; y <= center_y + 2; y++)
    {
      int crossings = 0;
      int x = 2;

      while (x < S_W - 8)
        {
          int contrast = s_window8_contrast (pixels + y * S_W + x, 1);

          if (contrast > threshold)
            {
              crossings++;
              x += 9;
            }
          else
            x += 1;
        }
      if (crossings > 4)
        passing++;
    }
  return passing >= 2;
}

/* RVA 130D8 (a5 = 5): 5-column vertical band around center_x. */
static int
s_vertical_band (const uint8_t *pixels, int center_x, int threshold)
{
  int passing = 0;

  for (int x = center_x - 2; x <= center_x + 2; x++)
    {
      int crossings = 0;
      int y = 2;

      while (y < S_H - 8)
        {
          int contrast = s_window8_contrast (pixels + y * S_W + x, S_W);

          if (contrast > threshold)
            {
              crossings++;
              y += 9;
            }
          else
            y += 1;
        }
      if (crossings > 4)
        passing++;
    }
  return passing >= 2;
}

/* RVA 13604 (a4 = 5): count passing bands across 2 thresholds x (3 rows + 3 cols). */
static int32_t
s_ridge_bands (const uint8_t *pixels)
{
  uint8_t high_mean = 0, low_mean = 0;
  uint8_t spread, t1, t2;
  int32_t total = 0;
  int thresholds[2];

  (void) s_otsu_below240 (pixels, &high_mean, &low_mean);
  spread = (uint8_t) (high_mean - low_mean);
  t1 = 18;
  if (spread != 0)
    {
      uint8_t half = spread >> 1;

      t1 = half < 18 ? 18 : half;
    }
  t2 = (uint8_t) ((3 * (int) t1) / 2);
  thresholds[0] = t1;
  thresholds[1] = t2;

  for (int k = 0; k < 2; k++)
    {
      int t = thresholds[k];

      total += s_horizontal_band (pixels, 5, t);
      total += s_horizontal_band (pixels, S_H / 2, t);
      total += s_horizontal_band (pixels, S_H - 5, t);
      total += s_vertical_band (pixels, S_W / 4, t);
      total += s_vertical_band (pixels, S_W / 2, t);
      total += s_vertical_band (pixels, (3 * S_W) / 4, t);
    }
  return total;
}

int
egis0575_p_finger_check (const Egis0575EImage *image,
                         int compute_percentage,
                         Egis0575PFingerCheck *result)
{
  Egis0575PFingerCheck computed;
  int status;

  if (!s_span_valid (image, sizeof *image) || !s_span_valid (result, sizeof *result) ||
      s_overlap (image, sizeof *image, result, sizeof *result) ||
      (compute_percentage != 0 && compute_percentage != 1))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (image->width != S_W || image->height != S_H ||
      !s_span_valid (image->data, S_N) ||
      s_overlap (image, sizeof *image, image->data, S_N) ||
      s_overlap (result, sizeof *result, image->data, S_N))
    return EGIS0575_P_ERROR_ARGUMENT;

  memset (&computed, 0, sizeof computed);
  if (compute_percentage)
    {
      status = s_detect_percentage (image->data, &computed.detect_percentage);
      if (status != EGIS0575_P_OK)
        return status;
    }
  computed.ridge_bands = s_ridge_bands (image->data);
  memcpy (result, &computed, sizeof computed);
  s_erase (&computed, sizeof computed);
  return EGIS0575_P_OK;
}

void
egis0575_p_select_init (Egis0575PSelectState *state)
{
  if (!state)
    return;
  memset (state, 0, sizeof *state);
  state->stage = EGIS0575_P_SELECT_STAGE_DOWN;
}

void
egis0575_p_select_clear (Egis0575PSelectState *state)
{
  if (!state)
    return;
  s_erase (state, sizeof *state);
}

static int
s_select_arguments_valid (const Egis0575PSelectState *state,
                          const Egis0575EImage *frame,
                          const Egis0575PSelectOutcome *outcome)
{
  const void *storage[4];
  const size_t sizes[4] = { sizeof *state, sizeof *frame, sizeof *outcome, S_N };

  if (!s_span_valid (state, sizeof *state) ||
      !s_span_valid (frame, sizeof *frame) ||
      !s_span_valid (outcome, sizeof *outcome) ||
      s_overlap (state, sizeof *state, frame, sizeof *frame) ||
      s_overlap (state, sizeof *state, outcome, sizeof *outcome) ||
      s_overlap (frame, sizeof *frame, outcome, sizeof *outcome))
    return 0;
  if ((state->stage != EGIS0575_P_SELECT_STAGE_DOWN &&
       state->stage != EGIS0575_P_SELECT_STAGE_BEST) ||
      frame->width != S_W || frame->height != S_H ||
      !s_span_valid (frame->data, S_N))
    return 0;

  storage[0] = state;
  storage[1] = frame;
  storage[2] = outcome;
  storage[3] = frame->data;
  for (size_t i = 0; i < 4; i++)
    for (size_t j = i + 1; j < 4; j++)
      if (s_overlap (storage[i], sizes[i], storage[j], sizes[j]))
        return 0;
  return 1;
}

int
egis0575_p_select_step (Egis0575PSelectState *state,
                        const Egis0575EImage *minshifted_frame,
                        int32_t background_control,
                        Egis0575PSelectOutcome *outcome)
{
  Egis0575EImage working = { S_W, S_H, NULL };
  Egis0575PSelectState next;
  Egis0575PQualityResult quality;
  Egis0575PSelectOutcome result_outcome = EGIS0575_P_SELECT_CONTINUE;
  uint32_t corner_offset = 0;
  int status;

  if (!s_select_arguments_valid (state, minshifted_frame, outcome))
    return EGIS0575_P_ERROR_ARGUMENT;
  working.data = malloc (S_N);
  if (!working.data)
    return EGIS0575_P_ERROR_ALLOCATION;

  memcpy (&next, state, sizeof next);
  memcpy (working.data, minshifted_frame->data, S_N);
  memset (&quality, 0, sizeof quality);

  status = egis0575_p_invert (&working, 0);
  if (status != EGIS0575_P_OK)
    goto out;
  if (background_control == 0)
    {
      status = egis0575_p_normalize_corners (&working, 0, &corner_offset);
      if (status != EGIS0575_P_OK)
        goto out;
    }
  status = egis0575_p_quality (&working, &quality);
  if (status != EGIS0575_P_OK)
    goto out;

  if (next.stage == EGIS0575_P_SELECT_STAGE_DOWN)
    {
      /* A55C: finger-down confirmation (up to 5 frames). */
      Egis0575PFingerCheck post_check, pre_check;
      int accepted = 0;

      status = egis0575_p_finger_check (&working, 1, &post_check);
      if (status != EGIS0575_P_OK)
        goto out;

      next.prev_quality = quality.quality;
      if ((int32_t) quality.mean > next.max_intensity)
        next.max_intensity = (int32_t) quality.mean;

      if (quality.quality > 120 && quality.corner8 - quality.corner4 >= 2)
        {
          int band_ok = 0;

          if (post_check.detect_percentage <= 50)
            band_ok = (post_check.detect_percentage >= 31 && post_check.ridge_bands >= 4);
          else
            band_ok = (post_check.ridge_bands >= 6);

          if (band_ok)
            {
              status = egis0575_p_finger_check (minshifted_frame, 0, &pre_check);
              if (status != EGIS0575_P_OK)
                goto out;
              if (pre_check.ridge_bands >= 1)
                accepted = 1;
            }
        }

      next.down_frames++;
      if (accepted)
        {
          next.max_intensity = (int32_t) quality.mean;
          next.best_quality = quality.quality;
          next.best_corner8 = quality.corner8;
          next.best_ridge_bands = post_check.ridge_bands;
          next.best_detect_percentage = post_check.detect_percentage;
          next.has_best = 1;
          memcpy (next.best_image, working.data, S_N);
          next.stage = EGIS0575_P_SELECT_STAGE_BEST;
          result_outcome = EGIS0575_P_SELECT_DOWN_CONFIRMED;
        }
      else if (next.down_frames >= EGIS0575_P_SELECT_DOWN_MAX_FRAMES)
        {
          next.stage = EGIS0575_P_SELECT_STAGE_DONE;
          result_outcome = EGIS0575_P_SELECT_DOWN_FAILED;
        }
      else
        result_outcome = EGIS0575_P_SELECT_CONTINUE;
    }
  else
    {
      /* A30C: best-frame selection (up to 10 frames). */
      int32_t diff = next.prev_quality - quality.quality;
      int stable;

      if (diff < 0)
        diff = -diff;
      next.best_frames++;
      if (!next.has_best ||
          (quality.quality >= next.best_quality && quality.corner8 >= next.best_corner8))
        {
          next.best_quality = quality.quality;
          next.best_corner8 = quality.corner8;
          next.has_best = 1;
          memcpy (next.best_image, working.data, S_N);
        }

      stable = quality.corner8 >= 8 && diff <= 8 && next.best_frames >= 2;
      if (quality.quality < 60 || next.best_frames >= EGIS0575_P_SELECT_BEST_MAX_FRAMES || stable)
        {
          if (stable)
            next.prev_quality = quality.quality;
          next.area_flags = 0;
          if (next.best_corner8 < 8)
            next.area_flags |= next.best_corner8 <= 1 ?
                               EGIS0575_P_SELECT_FLAG_TINY_AREA :
                               EGIS0575_P_SELECT_FLAG_PARTIAL_AREA;
          next.stage = EGIS0575_P_SELECT_STAGE_DONE;
          result_outcome = EGIS0575_P_SELECT_COMPLETE;
        }
      else
        {
          next.prev_quality = quality.quality;
          result_outcome = EGIS0575_P_SELECT_CONTINUE;
        }
    }

  memcpy (state, &next, sizeof next);
  *outcome = result_outcome;

out:
  s_erase (working.data, S_N);
  free (working.data);
  s_erase (&next, sizeof next);
  s_erase (&quality, sizeof quality);
  s_erase (&working, sizeof working);
  return status;
}
