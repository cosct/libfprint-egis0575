/*
 * Offline EH575 preprocessing from EgisTouchFP0575.dll 3.7.2.1.
 * Reference SHA-256: 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b.
 * Hardware/TLS wrappers, runtime routing and the B848 repair wrapper are not
 * implemented. See docs/windows-engine-pipeline.md for the evidence boundary.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"

#include <limits.h>
#include <string.h>

static int
span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
bytes_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a, bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

static void
erase_bytes (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

static int
image_valid (const Egis0575EImage *image)
{
  size_t bytes;

  if (!span_valid (image, sizeof *image) || !image->data ||
      image->width <= 0 || image->height <= 0 ||
      image->width > INT_MAX / image->height)
    return 0;
  bytes = (size_t) image->width * (size_t) image->height;
  return span_valid (image->data, bytes) &&
         !bytes_overlap (image, sizeof *image, image->data, bytes);
}

static int
sensor_image_valid (const Egis0575EImage *image)
{
  return image_valid (image) && image->width == EGIS0575_P_WIDTH &&
         image->height == EGIS0575_P_HEIGHT;
}

static int32_t
wrapped_i32 (uint32_t value)
{
  return value <= INT32_MAX ? (int32_t) value :
         -1 - (int32_t) (UINT32_MAX - value);
}

static uint8_t
saturated_byte (int32_t value)
{
  return value <= 0 ? 0 : value >= 255 ? 255 : (uint8_t) value;
}

/* Pure steps extracted from 85D0; not its hardware return value. */
int
egis0575_p_build_bad_mask (const Egis0575EImage frames[EGIS0575_P_CAL_FRAMES],
                            uint8_t *mask, size_t mask_length, uint32_t *bad_count)
{
  uint8_t raw[EGIS0575_P_PIXELS] = { 0 };
  uint32_t count = 0;
  size_t frames_bytes = sizeof (Egis0575EImage) * EGIS0575_P_CAL_FRAMES;

  if (!span_valid (frames, frames_bytes) || mask_length != EGIS0575_P_PIXELS ||
      !span_valid (mask, mask_length) ||
      bytes_overlap (mask, mask_length, frames, frames_bytes))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (bad_count &&
      (!span_valid (bad_count, sizeof *bad_count) ||
       bytes_overlap (bad_count, sizeof *bad_count, mask, mask_length) ||
       bytes_overlap (bad_count, sizeof *bad_count, frames, frames_bytes)))
    return EGIS0575_P_ERROR_ARGUMENT;
  for (int t = 0; t < EGIS0575_P_CAL_FRAMES; t++)
    {
      if (!sensor_image_valid (&frames[t]) ||
          bytes_overlap (mask, mask_length, frames[t].data, EGIS0575_P_PIXELS) ||
          (bad_count && bytes_overlap (bad_count, sizeof *bad_count, frames[t].data, EGIS0575_P_PIXELS)))
        return EGIS0575_P_ERROR_ARGUMENT;
    }

  for (int t = 0; t < EGIS0575_P_CAL_FRAMES; t++)
    {
      uint32_t sum = 0;

      /* 5124/5154: each frame has its own floor-divided mean. */
      for (int i = 0; i < EGIS0575_P_PIXELS; i++)
        sum += frames[t].data[i];
      int32_t mean = sum / EGIS0575_P_PIXELS;

      for (int i = 0; i < EGIS0575_P_PIXELS; i++)
        {
          int32_t difference = mean - frames[t].data[i];

          raw[i] |= difference > 32 || difference < -32;
        }
    }

  /* One linear successor from the original mask, including row boundaries.
   * An expanded point must not cascade into the next point. */
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    {
      mask[i] = raw[i] || (i > 0 && raw[i - 1]);
      count += mask[i];
    }
  erase_bytes (raw, sizeof raw);
  if (bad_count)
    *bad_count = count;
  return mask[EGIS0575_P_BAD_CENTER] == 1 || count > EGIS0575_P_MAX_BAD_PIXELS ?
         EGIS0575_P_REJECT_MASK : EGIS0575_P_OK;
}

/* Supplied-frame 7D04 logic with explicit native mask/VDM inputs. */
int
egis0575_p_statistics (Egis0575EImage *image, const uint8_t *mask,
                         size_t mask_length, uint8_t vdm_mean,
                         Egis0575PStatistics *statistics)
{
  Egis0575PStatistics result;
  uint32_t sum = 0;

  if (!span_valid (image, sizeof *image) || !span_valid (statistics, sizeof *statistics) ||
      mask_length != EGIS0575_P_PIXELS || !span_valid (mask, mask_length) ||
      bytes_overlap (image, sizeof *image, statistics, sizeof *statistics) ||
      bytes_overlap (image, sizeof *image, mask, mask_length) ||
      bytes_overlap (statistics, sizeof *statistics, mask, mask_length) ||
      !sensor_image_valid (image) ||
      bytes_overlap (image->data, EGIS0575_P_PIXELS, mask, mask_length) ||
      bytes_overlap (image->data, EGIS0575_P_PIXELS, statistics, sizeof *statistics))
    return EGIS0575_P_ERROR_ARGUMENT;

  memset (&result, 0, sizeof result);
  result.minimum = 255;

  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    if (mask[i] != 1)
      {
        uint8_t value = image->data[i];

        if (value < result.minimum)
          result.minimum = value;
        if (value > result.maximum)
          result.maximum = value;
        sum += value;
        result.valid_pixels++;
      }

  /* Deliberate safety boundary: the DLL fills first, then divides by zero.
   * Reject without mutation rather than reproducing that fault. */
  if (!result.valid_pixels)
    return EGIS0575_P_ERROR_STATISTICS;

  result.mean = sum / result.valid_pixels;
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    if (mask[i] == 1)
      image->data[i] = (uint8_t) ((uint32_t) vdm_mean + 1);
  /* memcpy preserves the zeroed padding byte deterministically. */
  memcpy (statistics, &result, sizeof result);
  return EGIS0575_P_OK;
}

/* 8F9C: statistics/fill, then byte subtraction on all pixels. */
int
egis0575_p_subtract_minimum (Egis0575EImage *image, const uint8_t *mask,
                               size_t mask_length, uint8_t vdm_mean,
                               Egis0575PStatistics *statistics)
{
  int status = egis0575_p_statistics (image, mask, mask_length, vdm_mean, statistics);

  if (status != EGIS0575_P_OK)
    return status;
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    image->data[i] = (uint8_t) (image->data[i] - statistics->minimum);
  return EGIS0575_P_OK;
}

/* 5B9C: wrap the addition before signed saturation. */
int
egis0575_p_add_offset (Egis0575EImage *image, int32_t offset)
{
  if (!image_valid (image))
    return EGIS0575_P_ERROR_ARGUMENT;
  for (int i = 0; i < image->width * image->height; i++)
    image->data[i] = saturated_byte (wrapped_i32 ((uint32_t) image->data[i] +
                                                  (uint32_t) offset));
  return EGIS0575_P_OK;
}

/* 5B4C: signed division truncates toward zero, including negative gains. */
int
egis0575_p_contrast_gain (Egis0575EImage *image, int32_t gain16)
{
  if (!image_valid (image))
    return EGIS0575_P_ERROR_ARGUMENT;
  for (int i = 0; i < image->width * image->height; i++)
    {
      int32_t value = wrapped_i32 ((uint32_t) gain16 * (255 - image->data[i]) + 8u);

      image->data[i] = 255 - saturated_byte (value / 16);
    }
  return EGIS0575_P_OK;
}

/* 57D0: integer Otsu with separate unsigned divisions and strict best ties. */
int
egis0575_p_otsu (const Egis0575EImage *image, uint8_t *threshold)
{
  uint32_t histogram[256] = { 0 };
  uint32_t count = 0, sum = 0, left_count = 0, left_sum = 0;
  uint64_t best = 0;
  uint8_t result = 0;

  if (!span_valid (image, sizeof *image) || !span_valid (threshold, sizeof *threshold) ||
      bytes_overlap (image, sizeof *image, threshold, sizeof *threshold) ||
      !image_valid (image) ||
      bytes_overlap (image->data, (size_t) image->width * (size_t) image->height,
                     threshold, sizeof *threshold))
    return EGIS0575_P_ERROR_ARGUMENT;
  for (int i = 0; i < image->width * image->height; i++)
    if (image->data[i] < 240)
      {
        uint8_t value = image->data[i];

        histogram[value]++;
        count++;
        sum += value;
      }

  for (int i = 0; i < 256; i++)
    if (histogram[i])
      {
        uint64_t l, r, s, q, score;

        left_count += histogram[i];
        left_sum += (uint32_t) i * histogram[i];
        if (!left_count || count == left_count)
          continue;

        l = (uint64_t) (int64_t) wrapped_i32 (left_count);
        r = (uint64_t) (int64_t) wrapped_i32 (count - left_count);
        s = (uint64_t) (int64_t) wrapped_i32 (left_sum);
        q = (uint64_t) (int64_t) wrapped_i32 (sum - left_sum);
        score = (s * s * r) / l + (q * q * l) / r - 2u * s * q;
        if (score > best)
          {
            best = score;
            result = i;
          }
      }
  *threshold = result;
  return EGIS0575_P_OK;
}

/* 4C40: the Otsu threshold, not two class means, sets the contrast gain. */
int
egis0575_p_gain (const Egis0575EImage *image, int32_t target, int32_t *gain16)
{
  uint8_t threshold;
  int status;

  if (!span_valid (image, sizeof *image) || !span_valid (gain16, sizeof *gain16) ||
      bytes_overlap (image, sizeof *image, gain16, sizeof *gain16) ||
      !image_valid (image) ||
      bytes_overlap (image->data, (size_t) image->width * (size_t) image->height,
                     gain16, sizeof *gain16))
    return EGIS0575_P_ERROR_ARGUMENT;
  status = egis0575_p_otsu (image, &threshold);
  if (status != EGIS0575_P_OK)
    return status;
  *gain16 = threshold == 255 ? 16 :
            wrapped_i32 ((255u - (uint32_t) target) << 4) / (255 - threshold);
  return EGIS0575_P_OK;
}

/* 4C74: gain computation followed by 5B4C. */
int
egis0575_p_contrast (Egis0575EImage *image, int32_t target)
{
  int32_t gain16;
  int status = egis0575_p_gain (image, target, &gain16);

  return status == EGIS0575_P_OK ? egis0575_p_contrast_gain (image, gain16) : status;
}

/* ACF4 uses fixed model-5 geometry; AD3C is its nonzero-flag alternative. */
int
egis0575_p_invert (Egis0575EImage *image, int32_t flag)
{
  if (!sensor_image_valid (image))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (!flag)
    return egis0575_e_image_invert (image);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    {
      int value = 3 * image->data[i];

      image->data[i] = 255 - (value > 255 ? 255 : value);
    }
  return EGIS0575_P_OK;
}
