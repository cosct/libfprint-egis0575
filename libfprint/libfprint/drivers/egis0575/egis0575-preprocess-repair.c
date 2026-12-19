/*
 * Offline model-5 repair from EgisTouchFP0575.dll 3.7.2.1.
 * SHA-256: 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
 *
 * D evidence: RVAs 4CB0, 4E54, 5254 and the pure pair scan at B895..B8B1.
 * Win64 pointers are full 64-bit; coordinates, dimensions, rounds, bin and
 * algorithm results use 32 bits. 5254 receives image/mask row pointers, not
 * image bases. Its safe host API below takes an image descriptor instead.
 * Argument/alias guards and explicit padding are host contracts, not DLL gates.
 * B848 copies 5356 bytes into uninitialized 5360-byte scratch; the deterministic
 * calibrated API is not an equivalent implementation of that full entry point.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "egis0575-preprocess.h"

#include <string.h>

/* RVA 238F0, all 129 bytes also equal quality.c's direction_atan table. Only
 * this small math table and its quadrant fold are used, not the classifier. */
static const uint8_t repair_atan[129] = {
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

/* RVA 238B0: NW,N,NE,W,E,SW,S,SE, with the center absent. At an invalid row
 * the original function does not advance the index into this eight-byte row. */
static const uint8_t repair_weights[8][8] = {
  { 0, 0, 0, 16, 16, 0, 0, 0 },
  { 8, 0, 0, 8, 8, 0, 0, 8 },
  { 16, 0, 0, 0, 0, 0, 0, 16 },
  { 8, 8, 0, 0, 0, 0, 8, 8 },
  { 0, 16, 0, 0, 0, 0, 16, 0 },
  { 0, 8, 8, 0, 0, 8, 8, 0 },
  { 0, 0, 16, 0, 0, 16, 0, 0 },
  { 0, 0, 8, 8, 8, 8, 0, 0 },
};

static int32_t
repair_i32 (uint32_t value)
{
  return value <= INT32_MAX ? (int32_t) value :
         -1 - (int32_t) (UINT32_MAX - value);
}

static int
repair_span_valid (const void *pointer, size_t size)
{
  return pointer && size && (uintptr_t) pointer <= UINTPTR_MAX - (size - 1);
}

static int
repair_overlap (const void *a, size_t a_size, const void *b, size_t b_size)
{
  uintptr_t aa = (uintptr_t) a, bb = (uintptr_t) b;

  return aa <= bb ? bb - aa < a_size : aa - bb < b_size;
}

/* Reject all overlapping descriptor/data/mask/output ranges before writing
 * anything. Fixed lengths also bound the work and every integer pixel offset.
 * As for Egis0575EImage elsewhere, callers must own a complete pixel buffer. */
static int
repair_arguments_valid (const Egis0575EImage *image, const uint8_t *mask,
                        size_t mask_length, size_t required_length,
                        const void *output)
{
  if (mask_length != required_length ||
      !repair_span_valid (image, sizeof *image) ||
      !repair_span_valid (mask, mask_length) ||
      !repair_span_valid (output, sizeof (uint32_t)) ||
      repair_overlap (mask, mask_length, image, sizeof *image) ||
      repair_overlap (output, sizeof (uint32_t), image, sizeof *image) ||
      repair_overlap (output, sizeof (uint32_t), mask, mask_length))
    return 0;
  if (!image->data || image->width != EGIS0575_P_WIDTH ||
      image->height != EGIS0575_P_HEIGHT ||
      !repair_span_valid (image->data, EGIS0575_P_PIXELS))
    return 0;

  return !repair_overlap (image, sizeof *image, image->data, EGIS0575_P_PIXELS) &&
         !repair_overlap (mask, mask_length, image->data, EGIS0575_P_PIXELS) &&
         !repair_overlap (output, sizeof (uint32_t), image->data, EGIS0575_P_PIXELS);
}

static int
repair_point_valid (int32_t x, int32_t y)
{
  return x >= 0 && x < EGIS0575_P_WIDTH && y >= 0 && y < EGIS0575_P_HEIGHT;
}

/* Portable LE32 & 0xffffff00 at column x-1: the participating bytes are x,
 * x+1,x+2. Do not reduce this word to a boolean, mask&1, or an OR of rows. */
static uint32_t
repair_mask_word (const uint8_t *row)
{
  return ((uint32_t) row[1] << 8) | ((uint32_t) row[2] << 16) |
         ((uint32_t) row[3] << 24);
}

/* 5074..5107, the same fold as quality.c q_direction. Native Prewitt samples
 * satisfy |gradient|<=765 and count<=256, so tensor sums, doubled averages,
 * absolute values and ratio*128 fit signed 32 bits. The code is not degrees. */
static uint32_t
repair_direction_code (int32_t delta, int32_t cross)
{
  int32_t ax, ay, value;

  if (!delta)
    return cross > 0 ? 90 : 30;
  ax = delta < 0 ? -delta : delta;
  ay = cross < 0 ? -cross : cross;
  if (ax < ay)
    value = 480 - repair_atan[(ay / 2 + ax * 128) / ay];
  else
    value = repair_atan[(ax / 2 + ay * 128) / ax];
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

static uint32_t
repair_direction (const uint8_t *pixels, const uint8_t *mask, int32_t x, int32_t y)
{
  uint32_t tensor[3] = { 0, 0, 0 };
  int32_t count = 0;
  int32_t half = EGIS0575_P_REPAIR_WINDOW / 2;
  int32_t a, b, c;

  /* 4E54 scans columns first, over [x-8,x+8) x [y-8,y+8). Bounds are checked
   * before any pointer is formed, unlike the DLL's unchecked pointer setup. */
  for (int32_t xx = x - half; xx < x + half; xx++)
    {
      if (xx <= 0 || xx >= EGIS0575_P_WIDTH - 1)
        continue;
      for (int32_t yy = y - half; yy < y + half; yy++)
        {
          int32_t p, gx, gy;
          const uint8_t *top, *middle, *bottom;
          uint32_t gate;

          if (yy <= 0 || yy >= EGIS0575_P_HEIGHT - 1)
            continue;
          p = yy * EGIS0575_P_WIDTH + xx;
          /* 4F51..4F6A: ADD ECX wraps. At xx=101,yy=50 the bottom word's
           * last byte is mask[5356], the sole byte beyond the N-pixel mask. */
          gate = repair_mask_word (mask + p - EGIS0575_P_WIDTH - 1) +
                 repair_mask_word (mask + p - 1) +
                 repair_mask_word (mask + p + EGIS0575_P_WIDTH - 1);
          if (gate)
            continue;
          top = pixels + p - EGIS0575_P_WIDTH - 1;
          middle = pixels + p - 1;
          bottom = pixels + p + EGIS0575_P_WIDTH - 1;
          gx = top[2] + middle[2] + bottom[2] - top[0] - middle[0] - bottom[0];
          gy = bottom[0] + bottom[1] + bottom[2] - top[0] - top[1] - top[2];
          tensor[0] += (uint32_t) (gx * gx);
          tensor[1] += (uint32_t) (gy * gy);
          tensor[2] += (uint32_t) (gx * gy);
          count++;
        }
    }
  if (!count)
    return EGIS0575_P_NO_DIRECTION;

  /* 5035..505D: add positive floor(count/2) to each signed sum separately,
   * then IDIV toward zero, even for a negative cross sum. Double only after
   * division; this is not symmetric rounding or an atan of raw tensor sums. */
  a = repair_i32 (tensor[0] + (uint32_t) (count / 2)) / count;
  b = repair_i32 (tensor[1] + (uint32_t) (count / 2)) / count;
  c = repair_i32 (tensor[2] + (uint32_t) (count / 2)) / count;
  return repair_direction_code (a - b, 2 * c);
}

static int32_t
repair_interpolate (const uint8_t *pixels, const uint8_t *mask,
                    int32_t x, int32_t y, uint32_t bin)
{
  int32_t weighted_sum = 0, weight_sum = 0;
  uint32_t index = 0;

  /* 5254's full-width row pointers plus (x-width-1) are expressed as bounded
   * image-base indices. No out-of-object pointer is formed for a skipped row. */
  for (int32_t dy = -1; dy <= 1; dy++)
    {
      int32_t yy = y + dy;

      if (yy < 0 || yy >= EGIS0575_P_HEIGHT)
        continue;
      for (int32_t dx = -1; dx <= 1; dx++)
        {
          int32_t xx = x + dx;

          if (!dx && !dy)
            continue;
          /* 52CD..52D0 deliberately exclude the last image column as a
           * source. Invalid columns still advance index at 5308. */
          if (xx >= 0 && xx < EGIS0575_P_WIDTH - 1)
            {
              int32_t p = yy * EGIS0575_P_WIDTH + xx;

              if (!(mask[p] & 1u))
                {
                  int32_t weight = repair_weights[bin][index];

                  weighted_sum += weight * pixels[p];
                  weight_sum += weight;
                }
            }
          index++;
        }
    }
  return weight_sum > 0 ? weighted_sum / weight_sum : EGIS0575_P_NO_PIXEL;
}

static uint32_t
repair_pixels (uint8_t *pixels, uint8_t *mask, int32_t rounds)
{
  uint32_t remaining = 0;

  for (int32_t round = 0; round < rounds; round++)
    {
      remaining = 0;
      for (int32_t y = 0; y < EGIS0575_P_HEIGHT; y++)
        for (int32_t x = 0; x < EGIS0575_P_WIDTH; x++)
          {
            int32_t p = y * EGIS0575_P_WIDTH + x;

            if (mask[p] & 1u)
              {
                uint32_t code = repair_direction (pixels, mask, x, y);
                int32_t value = EGIS0575_P_NO_PIXEL;

                if (code != EGIS0575_P_NO_DIRECTION)
                  {
                    /* 4D85..4DA6 uses the encoded code, not degrees. All
                     * legal codes are nonnegative, so unsigned division agrees. */
                    uint32_t bin = (274u * (code + 7u) / 4096u) % 8u;

                    value = repair_interpolate (pixels, mask, x, y, bin);
                  }
                if (value < 0)
                  remaining++;
                else
                  {
                    /* 4DD1..4DD4: both writes are immediately visible to
                     * later pixels in this same row-major scan. mask 2 is a
                     * valid interpolation source but is not a zero gate byte. */
                    pixels[p] = (uint8_t) value;
                    mask[p] = 2;
                  }
              }
          }
      if (!remaining)
        break;
    }
  return remaining;
}

int
egis0575_p_repair_direction (const Egis0575EImage *image, const uint8_t *mask,
                              size_t mask_length, int32_t x, int32_t y,
                              uint32_t *code)
{
  if (!repair_arguments_valid (image, mask, mask_length,
                               EGIS0575_P_REPAIR_MASK_BYTES, code) ||
      !repair_point_valid (x, y))
    return EGIS0575_P_ERROR_ARGUMENT;
  *code = repair_direction (image->data, mask, x, y);
  return EGIS0575_P_OK;
}

int
egis0575_p_repair_interpolate (const Egis0575EImage *image, const uint8_t *mask,
                                size_t mask_length, int32_t x, int32_t y,
                                uint32_t bin, int32_t *value)
{
  if (!repair_arguments_valid (image, mask, mask_length,
                               EGIS0575_P_REPAIR_MASK_BYTES, value) ||
      !repair_point_valid (x, y) || bin >= 8)
    return EGIS0575_P_ERROR_ARGUMENT;
  *value = repair_interpolate (image->data, mask, x, y, bin);
  return EGIS0575_P_OK;
}

int
egis0575_p_repair_pixels (Egis0575EImage *image, uint8_t *mask,
                           size_t mask_length, int32_t rounds,
                           uint32_t *remaining)
{
  if (!repair_arguments_valid (image, mask, mask_length,
                               EGIS0575_P_REPAIR_MASK_BYTES, remaining) ||
      rounds < 0 || rounds > EGIS0575_P_REPAIR_MAX_ROUNDS)
    return EGIS0575_P_ERROR_ARGUMENT;
  *remaining = repair_pixels (image->data, mask, rounds);
  return EGIS0575_P_OK;
}

static void
repair_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

int
egis0575_p_repair_calibrated (Egis0575EImage *image, const uint8_t *cal_mask,
                               size_t cal_length, uint8_t padding,
                               uint32_t *remaining)
{
  uint8_t work_mask[EGIS0575_P_REPAIR_MASK_BYTES];
  uint32_t result;

  if (!repair_arguments_valid (image, cal_mask, cal_length,
                               EGIS0575_P_PIXELS, remaining))
    return EGIS0575_P_ERROR_ARGUMENT;
  memcpy (work_mask, cal_mask, EGIS0575_P_PIXELS);
  work_mask[EGIS0575_P_PIXELS] = padding;
  /* B895..B8B1: exact byte 1 consumes its successor as a pair, with a second
   * increment at the loop tail. A newly set successor does not cascade. The
   * final pixel may change the explicit owned padding, never cal_mask[N]. */
  for (size_t i = 0; i < EGIS0575_P_PIXELS; i++)
    if (work_mask[i] == 1 && work_mask[++i] != 1)
      work_mask[i] = 1;
  result = repair_pixels (image->data, work_mask, EGIS0575_P_REPAIR_MAX_ROUNDS);
  repair_erase (work_mask, sizeof work_mask);
  *remaining = result;
  return EGIS0575_P_OK;
}
