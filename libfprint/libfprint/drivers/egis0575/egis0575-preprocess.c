/*
 * Offline EH575 preprocessing from EgisTouchFP0575.dll 3.7.2.1.
 * Reference SHA-256: 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b.
 * Hardware/TLS wrappers, runtime routing and the B848 repair wrapper are not
 * implemented. See docs/windows-engine-pipeline.md for the evidence boundary.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"
#include "egis0575-preprocess-internal.h"

#include <limits.h>
#include <string.h>

static int
image_valid (const Egis0575EImage *image)
{
  size_t bytes;

  if (!egis0575_p_span_valid (image, sizeof *image) || !image->data ||
      image->width <= 0 || image->height <= 0 ||
      image->width > INT_MAX / image->height)
    return 0;
  bytes = (size_t) image->width * (size_t) image->height;
  return egis0575_p_span_valid (image->data, bytes) &&
         !egis0575_p_overlap (image, sizeof *image, image->data, bytes);
}

static int
sensor_image_valid (const Egis0575EImage *image)
{
  return image_valid (image) && image->width == EGIS0575_P_WIDTH &&
         image->height == EGIS0575_P_HEIGHT;
}

/* Pure steps extracted from 85D0; not its hardware return value. */
int
egis0575_p_build_bad_mask (const Egis0575EImage frames[EGIS0575_P_CAL_FRAMES],
                            uint8_t *mask, size_t mask_length, uint32_t *bad_count)
{
  uint8_t raw[EGIS0575_P_PIXELS] = { 0 };
  uint32_t count = 0;
  size_t frames_bytes = sizeof (Egis0575EImage) * EGIS0575_P_CAL_FRAMES;

  if (!egis0575_p_span_valid (frames, frames_bytes) || mask_length != EGIS0575_P_PIXELS ||
      !egis0575_p_span_valid (mask, mask_length) ||
      egis0575_p_overlap (mask, mask_length, frames, frames_bytes))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (bad_count &&
      (!egis0575_p_span_valid (bad_count, sizeof *bad_count) ||
       egis0575_p_overlap (bad_count, sizeof *bad_count, mask, mask_length) ||
       egis0575_p_overlap (bad_count, sizeof *bad_count, frames, frames_bytes)))
    return EGIS0575_P_ERROR_ARGUMENT;
  for (int t = 0; t < EGIS0575_P_CAL_FRAMES; t++)
    {
      if (!sensor_image_valid (&frames[t]) ||
          egis0575_p_overlap (mask, mask_length, frames[t].data, EGIS0575_P_PIXELS) ||
          (bad_count && egis0575_p_overlap (bad_count, sizeof *bad_count, frames[t].data, EGIS0575_P_PIXELS)))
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
  egis0575_p_erase (raw, sizeof raw);
  if (bad_count)
    *bad_count = count;
  return mask[EGIS0575_P_BAD_CENTER] == 1 || count > EGIS0575_P_MAX_BAD_PIXELS ?
         EGIS0575_P_REJECT_MASK : EGIS0575_P_OK;
}

/* Pure 0x26 6-byte detect-grid bad-pixel avoidance extracted from 85D0. */
int
egis0575_p_adjust_detect_grid (const uint8_t *mask, size_t mask_length,
                               uint8_t grid[EGIS0575_P_DETECT_GRID_BYTES],
                               uint32_t *used_fallback)
{
  static const uint8_t fallback[EGIS0575_P_DETECT_GRID_BYTES] = {
    0x06, 0x60, 0x05, 0x05, 0x2F, 0x06,
  };
  uint8_t out[EGIS0575_P_DETECT_GRID_BYTES];
  int x_step, y_step, found = 0;

  if (mask_length != EGIS0575_P_PIXELS ||
      !egis0575_p_span_valid (mask, mask_length) ||
      !egis0575_p_span_valid (grid, EGIS0575_P_DETECT_GRID_BYTES) ||
      egis0575_p_overlap (mask, mask_length, grid, EGIS0575_P_DETECT_GRID_BYTES))
    return EGIS0575_P_ERROR_ARGUMENT;
  if (used_fallback &&
      (!egis0575_p_span_valid (used_fallback, sizeof *used_fallback) ||
       egis0575_p_overlap (used_fallback, sizeof *used_fallback, mask, mask_length) ||
       egis0575_p_overlap (used_fallback, sizeof *used_fallback, grid, EGIS0575_P_DETECT_GRID_BYTES)))
    return EGIS0575_P_ERROR_ARGUMENT;

  memcpy (out, grid, sizeof out);
  x_step = out[2];
  y_step = out[5];

  if (x_step != 0 && y_step != 0)
    {
      int dx = 0;
      int x0 = out[0];
      int x1 = out[1];

      while (x1 < EGIS0575_P_WIDTH && x0 >= 0)
        {
          int dy = 0;
          int y0 = out[3];
          int y1 = out[4];

          while (y1 < EGIS0575_P_HEIGHT && y0 >= 0)
            {
              int collision = 0;

              for (int y = y0; y <= y1; y += y_step)
                {
                  const uint8_t *row = mask + (size_t) y * EGIS0575_P_WIDTH;

                  for (int x = x0; x <= x1; x += x_step)
                    if (row[x] == 1)
                      {
                        collision = 1;
                        break;
                      }
                  if (collision)
                    break;
                }
              if (!collision)
                {
                  out[0] = (uint8_t) x0;
                  out[1] = (uint8_t) x1;
                  out[3] = (uint8_t) y0;
                  out[4] = (uint8_t) y1;
                  found = 1;
                  break;
                }
              dy = dy == 0 ? 1 : (dy <= 0 ? -dy + 1 : -dy);
              y0 = (int) grid[3] + dy;
              y1 = (int) grid[4] + dy;
            }
          if (found)
            break;
          dx = dx == 0 ? 1 : (dx <= 0 ? -dx + 1 : -dx);
          x0 = (int) grid[0] + dx;
          x1 = (int) grid[1] + dx;
        }
    }

  if (!found)
    memcpy (out, fallback, sizeof out);
  memcpy (grid, out, sizeof out);
  if (used_fallback)
    *used_fallback = found ? 0u : 1u;
  return EGIS0575_P_OK;
}

/* Supplied-frame 7D04 logic with explicit native mask/VDM inputs. */
int
egis0575_p_statistics (Egis0575EImage *image, const uint8_t *mask,
                         size_t mask_length, uint8_t vdm_mean,
                         Egis0575PStatistics *statistics)
{
  Egis0575PStatistics result;
  uint32_t sum = 0;

  if (!egis0575_p_span_valid (image, sizeof *image) || !egis0575_p_span_valid (statistics, sizeof *statistics) ||
      mask_length != EGIS0575_P_PIXELS || !egis0575_p_span_valid (mask, mask_length) ||
      egis0575_p_overlap (image, sizeof *image, statistics, sizeof *statistics) ||
      egis0575_p_overlap (image, sizeof *image, mask, mask_length) ||
      egis0575_p_overlap (statistics, sizeof *statistics, mask, mask_length) ||
      !sensor_image_valid (image) ||
      egis0575_p_overlap (image->data, EGIS0575_P_PIXELS, mask, mask_length) ||
      egis0575_p_overlap (image->data, EGIS0575_P_PIXELS, statistics, sizeof *statistics))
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
    image->data[i] = egis0575_p_sat_u8 (egis0575_p_i32 ((uint32_t) image->data[i] +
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
      int32_t value = egis0575_p_i32 ((uint32_t) gain16 * (255 - image->data[i]) + 8u);

      image->data[i] = 255 - egis0575_p_sat_u8 (value / 16);
    }
  return EGIS0575_P_OK;
}

/* 57D0: integer Otsu with separate unsigned divisions and strict best ties. */
int
egis0575_p_otsu (const Egis0575EImage *image, uint8_t *threshold)
{
  size_t pixels;

  if (!egis0575_p_span_valid (image, sizeof *image) ||
      !egis0575_p_span_valid (threshold, sizeof *threshold) ||
      egis0575_p_overlap (image, sizeof *image, threshold, sizeof *threshold) ||
      !image_valid (image))
    return EGIS0575_P_ERROR_ARGUMENT;
  pixels = (size_t) image->width * (size_t) image->height;
  if (egis0575_p_overlap (image->data, pixels, threshold, sizeof *threshold))
    return EGIS0575_P_ERROR_ARGUMENT;
  *threshold = egis0575_p_otsu_core (image->data, pixels, 1, NULL, NULL);
  return EGIS0575_P_OK;
}

/* 4C40: the Otsu threshold, not two class means, sets the contrast gain. */
int
egis0575_p_gain (const Egis0575EImage *image, int32_t target, int32_t *gain16)
{
  uint8_t threshold;
  int status;

  if (!egis0575_p_span_valid (image, sizeof *image) ||
      !egis0575_p_span_valid (gain16, sizeof *gain16) ||
      egis0575_p_overlap (image, sizeof *image, gain16, sizeof *gain16) ||
      !image_valid (image) ||
      egis0575_p_overlap (image->data, (size_t) image->width * (size_t) image->height,
                          gain16, sizeof *gain16))
    return EGIS0575_P_ERROR_ARGUMENT;
  status = egis0575_p_otsu (image, &threshold);
  if (status != EGIS0575_P_OK)
    return status;
  *gain16 = egis0575_p_gain_from_threshold (threshold, target);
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
