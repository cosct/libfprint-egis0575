/*
 * EgisTec EH575 feature engine: function-level port of the Windows engine
 * EgisTouchFPEngine0575.dll 3.7.1.1 (see egis0575-engine.h).
 *
 * Copyright (C) 2026 cosct <cosct@outlook.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "egis0575-engine.h"
#include <limits.h>

#include <stdlib.h>
#include <string.h>

/* The DLL uses 32-bit signed arithmetic throughout: right shifts of negative
 * values are arithmetic and division truncates toward zero (x86-64). GCC and
 * Clang, the compilers libfprint requires, give the same semantics. */

int
egis0575_e_image_alloc (Egis0575EImage *image, int width, int height)
{
  image->width = width;
  image->height = height;
  image->data = malloc ((size_t) width * height);
  return image->data ? 0 : -1;
}

void
egis0575_e_image_free (Egis0575EImage *image)
{
  free (image->data);
  image->data = NULL;
}

static int
image_valid (const Egis0575EImage *image)
{
  return image && image->data && image->width > 0 && image->height > 0 &&
         (size_t) image->width <= INT_MAX / (size_t) image->height;
}

/* 3.7.2.1 ACF4 and 16DC0 use these stages; the rest of the host chain is separate. */
int
egis0575_e_image_invert (Egis0575EImage *image)
{
  if (!image_valid (image))
    return -1;
  for (size_t i = 0; i < (size_t) image->width * image->height; i++)
    image->data[i] = (uint8_t) ~image->data[i];
  return 0;
}

int
egis0575_e_image_flip_vertical (Egis0575EImage *image)
{
  if (!image_valid (image))
    return -1;
  for (int y = 0; y < image->height / 2; y++)
    {
      uint8_t *top = image->data + (size_t) y * image->width;
      uint8_t *bottom = image->data + (size_t) (image->height - 1 - y) * image->width;

      for (int x = 0; x < image->width; x++)
        {
          uint8_t value = top[x];

          top[x] = bottom[x];
          bottom[x] = value;
        }
    }
  return 0;
}

int
egis0575_e_plane_alloc (Egis0575EPlane *plane, int width, int height)
{
  plane->width = width;
  plane->height = height;
  plane->data = calloc ((size_t) width * height, sizeof (int32_t));
  return plane->data ? 0 : -1;
}

void
egis0575_e_plane_free (Egis0575EPlane *plane)
{
  free (plane->data);
  plane->data = NULL;
}

/* Area resampling weights (Q10) for one output sample: the source samples
 * covered by [pos, pos + step), the first one partially. Returns how many
 * source samples take part. */
static int
area_weights (int *weights, int pos, int step, int *first_out)
{
  int first, rest, left, n = 0;

  first = (pos + (pos < 0 ? 0x3ff : 0)) >> 10;
  rest = (first + 1) * 0x400 - pos;
  left = step;
  if (step > 0)
    {
      do
        {
          int take = left < rest ? left : rest;

          weights[n++] = take;
          left -= take;
          rest = 0x400;
        }
      while (left > 0);
    }
  *first_out = first;
  return n;
}

static uint8_t
area_value (const uint8_t *values, const int *weights, int n, int step)
{
  int sum = step / 2;

  for (int i = 0; i < n; i++)
    sum += weights[i] * values[i];

  return (uint8_t) (sum / step);
}

/* RVA 0x4540: separable area resample in Q10, rows into a scratch image,
 * then columns in place. The output overwrites the input buffer, which must
 * hold width_out * height_out bytes. Report scratch-allocation failure so
 * callers cannot classify or extract an incompletely resampled image. */
static void
engine_erase (void *buffer, size_t size)
{
  volatile uint8_t *bytes = buffer;

  while (size--)
    *bytes++ = 0;
}

int
egis0575_e_area_resample (uint8_t *data, int width_in, int height_in,
                          int width_out, int height_out)
{
  uint8_t *scratch;
  size_t scratch_size = (size_t) height_out * width_in;
  int step_y, step_x, weights[64];
  int row, col;

  scratch = malloc (scratch_size);
  if (!scratch)
    return -1;

  step_y = (height_in << 10) / height_out;
  step_x = (width_in << 10) / width_out;

  for (row = 0; row < height_out; row++)
    {
      int first, n;

      n = area_weights (weights, row * step_y, step_y, &first);
      for (col = 0; col < width_in; col++)
        {
          const uint8_t *column = data + (size_t) first * width_in + col;
          uint8_t samples[64];

          for (int i = 0; i < n; i++)
            samples[i] = column[(size_t) i * width_in];
          scratch[(size_t) row * width_in + col] = area_value (samples, weights, n, step_y);
        }
    }

  for (row = 0; row < height_out; row++)
    {
      const uint8_t *line = scratch + (size_t) row * width_in;

      for (col = 0; col < width_out; col++)
        {
          int first, n;

          n = area_weights (weights, col * step_x, step_x, &first);
          data[(size_t) row * width_out + col] = area_value (line + first, weights, n, step_x);
        }
    }
  engine_erase (scratch, scratch_size);
  free (scratch);
  return 0;
}

/* Source position of an output sample in the DLL's bilinear grid: pixel
 * centres aligned, in Q20 (step is Q10). */
static void
bilinear_position (int pos, int *index_out, int *fraction_out)
{
  int biased = pos + (pos < 0 ? 0x3ff : 0);
  int sign = biased < 0 ? 0x3ff : 0;
  int scaled = (biased >> 10) + sign;

  *index_out = scaled >> 10;
  *fraction_out = (scaled & 0x3ff) - sign;
}

/* RVA 0x11900: bilinear resample on a pixel-centre aligned grid (Q10), the
 * source position of output sample j being (j - 0.5) * scale - 0.5. */
int
egis0575_e_bilinear_resample (const Egis0575EImage *src, int width_out, int height_out,
                              Egis0575EImage *out)
{
  int step_y, step_x, row, col;

  if (egis0575_e_image_alloc (out, width_out, height_out) < 0)
    return -1;

  step_y = (src->height << 10) / height_out;
  step_x = (src->width << 10) / width_out;

  for (row = 0; row < height_out; row++)
    {
      int src_y, frac_y, src_x, frac_x;
      const uint8_t *above, *below;

      bilinear_position (step_y * (row * 0x400 - 0x200), &src_y, &frac_y);
      if (src_y == src->height - 1)
        frac_y = 0;
      above = src->data + (size_t) src_y * src->width;
      below = above + src->width;

      for (col = 0; col < width_out; col++)
        {
          const uint8_t *top, *bottom;
          int value;

          bilinear_position (step_x * (col * 0x400 - 0x200), &src_x, &frac_x);
          if (src_x == src->width - 1)
            frac_x = 0;
          top = above + src_x;
          bottom = below + src_x;

          if (frac_y < 1)
            {
              if (frac_x < 1)
                value = *top;
              else
                {
                  value = (top[0] * (0x400 - frac_x) + 0x200 + top[1] * frac_x) * 0x400;
                  value = (value + (value >> 0x1f & 0xfffff)) >> 0x14;
                }
            }
          else
            {
              if (frac_x < 1)
                {
                  value = (bottom[0] * frac_y + top[0] * (0x400 - frac_y) + 0x200) * 0x400;
                  value = (value + (value >> 0x1f & 0xfffff)) >> 0x14;
                }
              else
                {
                  value = (top[0] * (0x400 - frac_y) + bottom[0] * frac_y) * (0x400 - frac_x) +
                          (top[1] * (0x400 - frac_y) + bottom[1] * frac_y) * frac_x + 0x80000;
                  value = (value + (value >> 0x1f & 0xfffff)) >> 0x14;
                }
            }
          out->data[(size_t) row * width_out + col] = (uint8_t) value;
        }
    }
  return 0;
}

/* RVA 0x13690: byte image to Q13 plane (0..255 -> 0..8191). */
void
egis0575_e_plane_from_image (Egis0575EPlane *plane, const Egis0575EImage *image)
{
  size_t n = (size_t) image->width * image->height;

  for (size_t i = 0; i < n; i++)
    plane->data[i] = (int32_t) (((uint32_t) image->data[i] * 0x202020u + 0x8000u) >> 16);
}

/* Interpret the DLL's wrapped 32-bit arithmetic without signed C overflow. */
static inline int32_t
wrapped_i32 (uint32_t value)
{
  return value <= INT32_MAX ? (int32_t) value : -1 - (int32_t) (UINT32_MAX - value);
}

/* Signed division by 128 rounded toward zero (the DLL's shift idiom). */
static inline int
div128 (int value)
{
  return (value + (value < 0 ? 0x7f : 0)) >> 7;
}

static inline int
div8 (int value)
{
  return (value + (value < 0 ? 7 : 0)) >> 3;
}

/* RVA 0x11c60: mean squared deviation of the whole image, integer division. */
unsigned int
egis0575_e_image_mean_square_deviation (const Egis0575EImage *image)
{
  size_t n = (size_t) image->width * image->height;
  unsigned int mean = 0, sum = 0;

  for (size_t i = 0; i < n; i++)
    mean += image->data[i];
  mean /= (unsigned int) n;

  for (size_t i = 0; i < n; i++)
    sum += ((unsigned int) image->data[i] - mean) * ((unsigned int) image->data[i] - mean);

  return sum / (unsigned int) n;
}

/* RVA 0x11e50: classify a 12x12 block at (x, y) by its structure tensor and
 * return the block mean. Class 2: strongly oriented (ridges), class 1: weakly
 * oriented, class 0: unoriented or below the contrast gate that
 * egis0575_e_image_mean_square_deviation() scales. */
int
egis0575_e_block_class (const Egis0575EImage *image, int x, int y,
                        unsigned int mean_square_deviation, int *class_out)
{
  int sxx = 0, syy = 0, sxy = 0, sum = 0;
  int dxx, dxy, trace, anisotropy, energy, gate;

  for (int yy = y; yy < y + 12; yy++)
    {
      const uint8_t *above = image->data + (size_t) (yy - 1) * image->width;
      const uint8_t *row = above + image->width;
      const uint8_t *below = row + image->width;

      for (int i = x; i < x + 12; i++)
        {
          int dx = (row[i + 1] - row[i - 1]) * 4 - below[i - 1] - above[i - 1] + below[i + 1] + above[i + 1];
          int dy = (below[i] - above[i]) * 4 - above[i - 1] - above[i + 1] + below[i - 1] + below[i + 1];

          sum += row[i];
          sxx += dx * dx;
          syy += dy * dy;
          sxy += dx * dy;
        }
    }

  dxx = div8 (div128 (sxx - syy));
  dxy = div8 (div128 (sxy * 2));
  anisotropy = wrapped_i32 ((uint32_t) dxx * (uint32_t) dxx + (uint32_t) dxy * (uint32_t) dxy);
  trace = div128 (syy) + div128 (sxx);
  energy = div8 (trace);
  energy = wrapped_i32 ((uint32_t) energy * (uint32_t) energy) / 0xfe01;

  gate = (int) (mean_square_deviation * 0x42 + 0xa39);
  if (gate <= 0x1323)
    gate = 0x1324;
  else if (gate > 0x1b90)
    gate = 0x1b90;

  if (energy < 1 || trace <= gate)
    *class_out = 0;
  else if (anisotropy < energy * 0x6400)
    *class_out = energy * 0x1900 <= anisotropy;
  else
    *class_out = 2;

  return sum / 0x90;
}

/* RVA 0x7780: each pixel becomes the mean of the valid pixels of its
 * (2 * radius + 1) square window, computed from the original values. The
 * per-column sums of the rows currently in the window slide down the image,
 * and a second sliding sum walks each output row. */
int
egis0575_e_box_blur (Egis0575EImage *image, int radius)
{
  int width = image->width, height = image->height, count = 0, window = 2 * radius + 1;
  int *colsum = calloc ((size_t) width, sizeof (int));
  uint8_t *out = malloc ((size_t) width * height);

  if (!colsum || !out)
    {
      free (colsum);
      free (out);
      return -1;
    }

  for (int row = -radius; row < height; row++)
    {
      if (row - radius - 1 >= 0)
        {
          for (int i = 0; i < width; i++)
            colsum[i] -= image->data[(size_t) (row - radius - 1) * width + i];
          count--;
        }
      if (row + radius < height)
        {
          for (int i = 0; i < width; i++)
            colsum[i] += image->data[(size_t) (row + radius) * width + i];
          count++;
        }

      if (row < 0)
        continue;

      for (int x = 0, sum = 0, cells = 0; x < width + radius; x++)
        {
          if (x - window >= 0)
            {
              sum -= colsum[x - window];
              cells -= count;
            }
          if (x < width)
            {
              sum += colsum[x];
              cells += count;
            }
          if (x - radius >= 0)
            out[(size_t) row * width + x - radius] = (uint8_t) (sum / cells);
        }
    }

  memcpy (image->data, out, (size_t) width * height);
  free (out);
  free (colsum);
  return 0;
}

/* RVA 0x120b0: adaptive binarisation. The threshold is the mean grey level of
 * the most oriented block class, applied to the radius 12 box blur of the
 * image. Returns 0 when every block fell in class 0, otherwise the black
 * pixel fraction scaled to 128. Returns -1 on allocation failure. */
int
egis0575_e_binarize (const Egis0575EImage *image, Egis0575EImage *out)
{
  int width = image->width, height = image->height;
  Egis0575EImage blurred;
  unsigned int deviation;
  int sum[3] = { 0, 0, 0 }, blocks[3] = { 0, 0, 0 }, all_blocks = 0;
  int threshold, black;

  if (egis0575_e_image_alloc (&blurred, width, height) < 0)
    return -1;
  memcpy (blurred.data, image->data, (size_t) width * height);

  deviation = egis0575_e_image_mean_square_deviation (image);
  memset (out->data, 0, (size_t) width * height);

  if (height - 12 >= 2)
    {
      for (int y = 1; y < height - 12; y += 12)
        {
          all_blocks += (int) ((unsigned int) (width - 14) / 12 + 1);
          for (int x = 1; x < width - 12; x += 12)
            {
              int class, mean;

              mean = egis0575_e_block_class (image, x, y, deviation, &class);
              sum[class] += mean;
              blocks[class]++;
            }
        }
    }

  if (blocks[2] > 0)
    threshold = sum[2] / blocks[2];
  else if (blocks[1] > 0)
    threshold = sum[1] / blocks[1];
  else if (blocks[0] > 0)
    threshold = sum[0] / blocks[0];
  else
    threshold = 0;

  if (egis0575_e_box_blur (&blurred, 12) < 0)
    {
      egis0575_e_image_free (&blurred);
      return -1;
    }
  threshold = 255 - (255 - threshold) / 2;

  black = width * height;
  for (size_t i = 0; i < (size_t) width * height; i++)
    if (blurred.data[i] >= threshold)
      {
        out->data[i] = 0xff;
        black--;
      }

  egis0575_e_image_free (&blurred);

  if (blocks[2] == 0 && blocks[1] == 0 && blocks[0] == all_blocks)
    return 0;
  return (black << 7) / (width * height);
}

/* RVA 0x7a30: local contrast normalisation of a binary image against its
 * blurred copy. The window mean of |blurred - binary| sets a half-width
 * around the blurred value, and the binary pixel is mapped by it. The result
 * replaces the blurred copy. Same sliding sums as the box blur, radius 8. */
static int
local_normalize (const Egis0575EImage *binary, Egis0575EImage *blurred)
{
  enum { RADIUS = 8, WINDOW = 2 * RADIUS + 1 };
  int width = binary->width, height = binary->height, count = 0;
  int *colsum = calloc ((size_t) width, sizeof (int));
  uint8_t *out = malloc ((size_t) width * height);

  if (!colsum || !out)
    {
      free (colsum);
      free (out);
      return -1;
    }

  for (int row = -RADIUS; row < height; row++)
    {
      if (row - RADIUS - 1 >= 0)
        {
          for (int i = 0; i < width; i++)
            colsum[i] -= abs (blurred->data[(size_t) (row - RADIUS - 1) * width + i] -
                              binary->data[(size_t) (row - RADIUS - 1) * width + i]);
          count--;
        }
      if (row + RADIUS < height)
        {
          for (int i = 0; i < width; i++)
            colsum[i] += abs (blurred->data[(size_t) (row + RADIUS) * width + i] -
                              binary->data[(size_t) (row + RADIUS) * width + i]);
          count++;
        }

      if (row < 0)
        continue;

      for (int x = 0, sum = 0, cells = 0; x < width + RADIUS; x++)
        {
          if (x - WINDOW >= 0)
            {
              sum -= colsum[x - WINDOW];
              cells -= count;
            }
          if (x < width)
            {
              sum += colsum[x];
              cells += count;
            }
          if (x - RADIUS >= 0)
            {
              const uint8_t *b = blurred->data + (size_t) row * width;
              const uint8_t *v = binary->data + (size_t) row * width;
              int column = x - RADIUS;
              int half = (uint8_t) (sum / cells);
              int low = b[column] < half ? 0 : b[column] - half;
              int high = 0xff - half < b[column] ? 0xff : b[column] + half;
              int range = (uint8_t) (high - low);
              int value = v[column];

              if (range)
                {
                  if (low < value)
                    value = value < high ? (uint8_t) ((value - low) * 0xff / range) : 0xff;
                  else
                    value = 0;
                }
              out[(size_t) row * width + column] = (uint8_t) value;
            }
        }
    }

  memcpy (blurred->data, out, (size_t) width * height);
  free (out);
  free (colsum);
  return 0;
}

/* RVA 0x11bc0: box blur by 5, then local normalisation of the original
 * against it. */
int
egis0575_e_normalize (Egis0575EImage *image)
{
  Egis0575EImage blurred;

  if (egis0575_e_image_alloc (&blurred, image->width, image->height) < 0)
    return -1;
  memcpy (blurred.data, image->data, (size_t) image->width * image->height);
  if (egis0575_e_box_blur (&blurred, 5) < 0 || local_normalize (image, &blurred) < 0)
    {
      egis0575_e_image_free (&blurred);
      return -1;
    }
  memcpy (image->data, blurred.data, (size_t) image->width * image->height);
  egis0575_e_image_free (&blurred);
  return 0;
}

/* ---- tables (read from the DLL; see the RVA comments) ---- */
/* DLL RVA 0x3eac0: sin(i degrees) in Q16, i = 0..359. */
static const int32_t sin_q16[360] =
{
        0,    1144,    2287,    3430,    4572,    5712,    6850,    7987,    9121,   10252,   11380,   12505,
    13626,   14742,   15855,   16962,   18064,   19161,   20252,   21336,   22415,   23486,   24550,   25607,
    26656,   27697,   28729,   29753,   30767,   31772,   32768,   33754,   34729,   35693,   36647,   37590,
    38521,   39441,   40348,   41243,   42126,   42995,   43852,   44695,   45525,   46341,   47143,   47930,
    48703,   49461,   50203,   50931,   51643,   52339,   53020,   53684,   54332,   54963,   55578,   56175,
    56756,   57319,   57865,   58393,   58903,   59396,   59870,   60326,   60764,   61183,   61584,   61966,
    62328,   62672,   62997,   63303,   63589,   63856,   64104,   64332,   64540,   64729,   64898,   65048,
    65177,   65287,   65376,   65446,   65496,   65526,   65536,   65526,   65496,   65446,   65376,   65287,
    65177,   65048,   64898,   64729,   64540,   64332,   64104,   63856,   63589,   63303,   62997,   62672,
    62328,   61966,   61584,   61183,   60764,   60326,   59870,   59396,   58903,   58393,   57865,   57319,
    56756,   56175,   55578,   54963,   54332,   53684,   53020,   52339,   51643,   50931,   50203,   49461,
    48703,   47930,   47143,   46341,   45525,   44695,   43852,   42995,   42126,   41243,   40348,   39441,
    38521,   37590,   36647,   35693,   34729,   33754,   32768,   31772,   30767,   29753,   28729,   27697,
    26656,   25607,   24550,   23486,   22415,   21336,   20252,   19161,   18064,   16962,   15855,   14742,
    13626,   12505,   11380,   10252,    9121,    7987,    6850,    5712,    4572,    3430,    2287,    1144,
        0,   -1144,   -2287,   -3430,   -4572,   -5712,   -6850,   -7987,   -9121,  -10252,  -11380,  -12505,
   -13626,  -14742,  -15855,  -16962,  -18064,  -19161,  -20252,  -21336,  -22415,  -23486,  -24550,  -25607,
   -26656,  -27697,  -28729,  -29753,  -30767,  -31772,  -32768,  -33754,  -34729,  -35693,  -36647,  -37590,
   -38521,  -39441,  -40348,  -41243,  -42126,  -42995,  -43852,  -44695,  -45525,  -46341,  -47143,  -47930,
   -48703,  -49461,  -50203,  -50931,  -51643,  -52339,  -53020,  -53684,  -54332,  -54963,  -55578,  -56175,
   -56756,  -57319,  -57865,  -58393,  -58903,  -59396,  -59870,  -60326,  -60764,  -61183,  -61584,  -61966,
   -62328,  -62672,  -62997,  -63303,  -63589,  -63856,  -64104,  -64332,  -64540,  -64729,  -64898,  -65048,
   -65177,  -65287,  -65376,  -65446,  -65496,  -65526,  -65536,  -65526,  -65496,  -65446,  -65376,  -65287,
   -65177,  -65048,  -64898,  -64729,  -64540,  -64332,  -64104,  -63856,  -63589,  -63303,  -62997,  -62672,
   -62328,  -61966,  -61584,  -61183,  -60764,  -60326,  -59870,  -59396,  -58903,  -58393,  -57865,  -57319,
   -56756,  -56175,  -55578,  -54963,  -54332,  -53684,  -53020,  -52339,  -51643,  -50931,  -50203,  -49461,
   -48703,  -47930,  -47143,  -46341,  -45525,  -44695,  -43852,  -42995,  -42126,  -41243,  -40348,  -39441,
   -38521,  -37590,  -36647,  -35693,  -34729,  -33754,  -32768,  -31772,  -30767,  -29753,  -28729,  -27697,
   -26656,  -25607,  -24550,  -23486,  -22415,  -21336,  -20252,  -19161,  -18064,  -16962,  -15855,  -14742,
   -13626,  -12505,  -11380,  -10252,   -9121,   -7987,   -6850,   -5712,   -4572,   -3430,   -2287,   -1144,
};

/* DLL RVA 0x3f060: cos(i degrees) in Q16, i = 0..359. */
static const int32_t cos_q16[360] =
{
    65536,   65526,   65496,   65446,   65376,   65287,   65177,   65048,   64898,   64729,   64540,   64332,
    64104,   63856,   63589,   63303,   62997,   62672,   62328,   61966,   61584,   61183,   60764,   60326,
    59870,   59396,   58903,   58393,   57865,   57319,   56756,   56175,   55578,   54963,   54332,   53684,
    53020,   52339,   51643,   50931,   50203,   49461,   48703,   47930,   47143,   46341,   45525,   44695,
    43852,   42995,   42126,   41243,   40348,   39441,   38521,   37590,   36647,   35693,   34729,   33754,
    32768,   31772,   30767,   29753,   28729,   27697,   26656,   25607,   24550,   23486,   22415,   21336,
    20252,   19161,   18064,   16962,   15855,   14742,   13626,   12505,   11380,   10252,    9121,    7987,
     6850,    5712,    4572,    3430,    2287,    1144,       0,   -1144,   -2287,   -3430,   -4572,   -5712,
    -6850,   -7987,   -9121,  -10252,  -11380,  -12505,  -13626,  -14742,  -15855,  -16962,  -18064,  -19161,
   -20252,  -21336,  -22415,  -23486,  -24550,  -25607,  -26656,  -27697,  -28729,  -29753,  -30767,  -31772,
   -32768,  -33754,  -34729,  -35693,  -36647,  -37590,  -38521,  -39441,  -40348,  -41243,  -42126,  -42995,
   -43852,  -44695,  -45525,  -46341,  -47143,  -47930,  -48703,  -49461,  -50203,  -50931,  -51643,  -52339,
   -53020,  -53684,  -54332,  -54963,  -55578,  -56175,  -56756,  -57319,  -57865,  -58393,  -58903,  -59396,
   -59870,  -60326,  -60764,  -61183,  -61584,  -61966,  -62328,  -62672,  -62997,  -63303,  -63589,  -63856,
   -64104,  -64332,  -64540,  -64729,  -64898,  -65048,  -65177,  -65287,  -65376,  -65446,  -65496,  -65526,
   -65536,  -65526,  -65496,  -65446,  -65376,  -65287,  -65177,  -65048,  -64898,  -64729,  -64540,  -64332,
   -64104,  -63856,  -63589,  -63303,  -62997,  -62672,  -62328,  -61966,  -61584,  -61183,  -60764,  -60326,
   -59870,  -59396,  -58903,  -58393,  -57865,  -57319,  -56756,  -56175,  -55578,  -54963,  -54332,  -53684,
   -53020,  -52339,  -51643,  -50931,  -50203,  -49461,  -48703,  -47930,  -47143,  -46341,  -45525,  -44695,
   -43852,  -42995,  -42126,  -41243,  -40348,  -39441,  -38521,  -37590,  -36647,  -35693,  -34729,  -33754,
   -32768,  -31772,  -30767,  -29753,  -28729,  -27697,  -26656,  -25607,  -24550,  -23486,  -22415,  -21336,
   -20252,  -19161,  -18064,  -16962,  -15855,  -14742,  -13626,  -12505,  -11380,  -10252,   -9121,   -7987,
    -6850,   -5712,   -4572,   -3430,   -2287,   -1144,       0,    1144,    2287,    3430,    4572,    5712,
     6850,    7987,    9121,   10252,   11380,   12505,   13626,   14742,   15855,   16962,   18064,   19161,
    20252,   21336,   22415,   23486,   24550,   25607,   26656,   27697,   28729,   29753,   30767,   31772,
    32768,   33754,   34729,   35693,   36647,   37590,   38521,   39441,   40348,   41243,   42126,   42995,
    43852,   44695,   45525,   46341,   47143,   47930,   48703,   49461,   50203,   50931,   51643,   52339,
    53020,   53684,   54332,   54963,   55578,   56175,   56756,   57319,   57865,   58393,   58903,   59396,
    59870,   60326,   60764,   61183,   61584,   61966,   62328,   62672,   62997,   63303,   63589,   63856,
    64104,   64332,   64540,   64729,   64898,   65048,   65177,   65287,   65376,   65446,   65496,   65526,
};

/* DLL RVA 0x40320: 8 * atan(i / 128) in degrees, i = 0..128 (the
 * engine reads the 129th entry for a 45 degree ratio). */
static const uint16_t atan_lut[129] =
{
        0,       4,       7,      11,      14,      18,      21,      25,      29,      32,      36,      39,      43,      46,      50,      53,
       57,      61,      64,      68,      71,      75,      78,      81,      85,      88,      92,      95,      99,     102,     106,     109,
      112,     116,     119,     122,     126,     129,     132,     136,     139,     142,     145,     149,     152,     155,     158,     161,
      164,     168,     171,     174,     177,     180,     183,     186,     189,     192,     195,     198,     201,     204,     207,     210,
      213,     215,     218,     221,     224,     227,     229,     232,     235,     238,     240,     243,     246,     248,     251,     253,
      256,     259,     261,     264,     266,     269,     271,     274,     276,     278,     281,     283,     286,     288,     290,     293,
      295,     297,     300,     302,     304,     306,     308,     311,     313,     315,     317,     319,     321,     323,     325,     327,
      329,     332,     334,     336,     337,     339,     341,     343,     345,     347,     349,     351,     353,     355,     356,     358,
      360,
};

/* DLL RVA 0x40130: 11x11 orientation histogram weights. */
static const int32_t pyramid[121] =
{
        0,       0,      28,      42,      53,      57,      53,      42,      28,       0,       0,
        0,      33,      57,      86,     109,     118,     109,      86,      57,      33,       0,
       28,      57,     101,     150,     191,     207,     191,     150,     101,      57,      28,
       42,      86,     150,     224,     285,     308,     285,     224,     150,      86,      42,
       53,     109,     191,     285,     362,     392,     362,     285,     191,     109,      53,
       57,     118,     207,     308,     392,     425,     392,     308,     207,     118,      57,
       53,     109,     191,     285,     362,     392,     362,     285,     191,     109,      53,
       42,      86,     150,     224,     285,     308,     285,     224,     150,      86,      42,
       28,      57,     101,     150,     191,     207,     191,     150,     101,      57,      28,
        0,      33,      57,      86,     109,     118,     109,      86,      57,      33,       0,
        0,       0,      28,      42,      53,      57,      53,      42,      28,       0,       0,
};


/* ---- model 5 engine constants (FUN_1800130c0, sensor model 5) ---- */
#define RADIUS 9                 /* cfg[4]: descriptor and suppression radius */
#define MIN_RESPONSE 1000        /* cfg[1]: candidate threshold */
#define MARGIN 11                /* candidate scan margin (FUN_180014d60) */

/* DLL RVA 0x3ffd0 + 36: ridge template kernel 6 (9 taps), selected by cfg[0] - 10. */
static const int32_t ridge_taps[9] = { 361, 1415, 3757, 6748, 8205, 6749, 3757, 1415, 361 };

/* The DLL's 32-bit arithmetic wraps; keep that exact where values are unbounded. */
static inline int32_t
wrap_mul (int32_t a, int32_t b)
{
  return (int32_t) ((uint32_t) a * (uint32_t) b);
}

static inline int32_t
wrap_add (int32_t a, int32_t b)
{
  return (int32_t) ((uint32_t) a + (uint32_t) b);
}

static inline int32_t
wrap_sub (int32_t a, int32_t b)
{
  return (int32_t) ((uint32_t) a - (uint32_t) b);
}

static inline uint32_t
abs32 (int32_t value)
{
  return ((uint32_t) value ^ (uint32_t) (value >> 31)) - (uint32_t) (value >> 31);
}

/* RVA 0x15360: atan2(y, x) in integer degrees through the DLL's table. */
static int
angle_degrees (int32_t y, int32_t x)
{
  uint32_t ay = abs32 (y), ax = abs32 (x);
  int a;

  if (ax == 0)
    return y > 0 ? 90 : 270;
  if (ay == 0)
    return x > 0 ? 0 : 180;

  if (ax < ay)
    a = 720 - atan_lut[((ay >> 1) + ax * 0x80) / ay];
  else
    a = atan_lut[((ax >> 1) + ay * 0x80) / ax];

  if (x < 1)
    {
      if (y < 0)
        return (a + 0x5a4) >> 3;
      a = 0x5a0 - a;
    }
  else
    {
      if (y >= 0)
        return (a + 4) >> 3;
      if (a < 5)
        return 0;
      a = 0xb40 - a;
    }
  return (a + 4) >> 3;
}

/* Clamp table of FUN_180014250: sample i - len/2 of a len-tap kernel, folded at the borders. */
static void
clamp_table (int32_t *table, int count, int len)
{
  for (int i = 0; i < count + len - 1; i++)
    table[i] = i < len / 2 ? 0 : (i < len / 2 + count ? i - len / 2 : count - 1);
}

/* RVA 0x14250 + 0x142d0: separable convolution with a symmetric 1-D kernel,
 * rows then columns, in place. */
int
egis0575_e_plane_convolve (Egis0575EPlane *plane, const int *taps, int len)
{
  int width = plane->width, height = plane->height;
  int32_t *table_x = malloc (sizeof (int32_t) * ((size_t) width + len - 1));
  int32_t *table_y = malloc (sizeof (int32_t) * ((size_t) height + len - 1));
  int32_t *tmp = malloc (sizeof (int32_t) * (size_t) width * height);

  if (!table_x || !table_y || !tmp)
    {
      free (table_x);
      free (table_y);
      free (tmp);
      return -1;
    }

  clamp_table (table_x, width, len);
  clamp_table (table_y, height, len);

  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++)
      {
        int32_t sum = 0;

        for (int k = 0; k < len; k++)
          sum += plane->data[(size_t) y * width + table_x[x + k]] * taps[k];
        tmp[(size_t) y * width + x] = (sum + 0x4000) >> 15;
      }

  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++)
      {
        int32_t sum = 0;

        for (int k = 0; k < len; k++)
          sum += tmp[(size_t) table_y[y + k] * width + x] * taps[k];
        plane->data[(size_t) y * width + x] = (sum + 0x4000) >> 15;
      }

  free (tmp);
  free (table_x);
  free (table_y);
  return 0;
}

/* Neighbour indices of the gradient stencil: two steps out, folded at the border. */
static inline int
stencil_before (int i)
{
  return i > 1 ? i - 2 : 1 - i;
}

static inline int
stencil_after (int i, int count)
{
  if (i < count - 2)
    return i + 2;
  return i == count - 2 ? count - 1 : count - 2;
}

static inline int32_t
div64_round (int32_t value)
{
  return (value + (value > 0 ? 0x20 : 0x1f)) >> 6;
}

/* RVA 0xfc20 / 0xfa80: derivatives on a stride-2 stencil with weights 3 and
 * 10, below minus above and right minus left. With grad_x NULL only grad_y
 * is produced. */
static void
gradient (const Egis0575EPlane *src, Egis0575EPlane *grad_x, Egis0575EPlane *grad_y)
{
  int width = src->width, height = src->height;

  for (int y = 0; y < height; y++)
    {
      const int32_t *above = src->data + (size_t) stencil_before (y) * width;
      const int32_t *row = src->data + (size_t) y * width;
      const int32_t *below = src->data + (size_t) stencil_after (y, height) * width;

      for (int x = 0; x < width; x++)
        {
          int before = stencil_before (x), after = stencil_after (x, width);
          int32_t dy = 3 * ((below[before] - above[before]) + (below[after] - above[after])) +
                      10 * (below[x] - above[x]);

          if (grad_x)
            grad_x->data[(size_t) y * width + x] =
              div64_round (3 * ((below[after] - below[before]) + (above[after] - above[before])) +
                           10 * (row[after] - row[before]));
          grad_y->data[(size_t) y * width + x] = div64_round (dy);
        }
    }
}

void
egis0575_e_context_clear (Egis0575EContext *context)
{
  egis0575_e_plane_free (&context->grad_x);
  egis0575_e_plane_free (&context->grad_y);
  egis0575_e_plane_free (&context->image);
  egis0575_e_plane_free (&context->response);
  egis0575_e_image_free (&context->flags);
  free (context->pos_x);
  free (context->pos_y);
  memset (context, 0, sizeof (*context));
}

/* FUN_180016260 up to FUN_180014750. The flags image is the binarisation of
 * the resampled image. The resampled image itself is normalised in place,
 * converted to a Q13 plane and smoothed with the ridge kernel. */
int
egis0575_e_context_prepare (Egis0575EContext *context, const Egis0575EImage *resampled)
{
  Egis0575EImage grey = { 0, 0, NULL };
  int width = resampled->width, height = resampled->height;
  int binarize_status;

  memset (context, 0, sizeof (*context));
  context->width = width;
  context->height = height;

  if (egis0575_e_image_alloc (&context->flags, width, height) < 0 ||
      egis0575_e_image_alloc (&grey, width, height) < 0 ||
      egis0575_e_plane_alloc (&context->image, width, height) < 0)
    goto fail;

  binarize_status = egis0575_e_binarize (resampled, &context->flags);
  if (binarize_status < 0)
    goto fail;
  context->binarize_status = (uint8_t) binarize_status;

  memcpy (grey.data, resampled->data, (size_t) width * height);
  if (egis0575_e_normalize (&grey) < 0)
    goto fail;
  egis0575_e_plane_from_image (&context->image, &grey);
  if (egis0575_e_plane_convolve (&context->image, ridge_taps, 9) < 0)
    goto fail;

  egis0575_e_image_free (&grey);
  return 0;

fail:
  egis0575_e_image_free (&grey);
  egis0575_e_context_clear (context);
  return -1;
}

/* RVA 0x14bd0: gradient planes of the smoothed image, second derivatives,
 * and the response plane candidates are found on:
 * round16(second_y * second_x - cross^2), where second_y is negated by its
 * gradient call. Pixels of the flags image other than 0xff become the sign of
 * second_x (1: negative). */
int
egis0575_e_context_planes (Egis0575EContext *context)
{
  int width = context->width, height = context->height;
  Egis0575EPlane second_x = { 0, 0, NULL }, cross = { 0, 0, NULL }, second_y = { 0, 0, NULL };

  if (egis0575_e_plane_alloc (&context->grad_x, width, height) < 0 ||
      egis0575_e_plane_alloc (&context->grad_y, width, height) < 0 ||
      egis0575_e_plane_alloc (&second_x, width, height) < 0 ||
      egis0575_e_plane_alloc (&cross, width, height) < 0 ||
      egis0575_e_plane_alloc (&second_y, width, height) < 0 ||
      egis0575_e_plane_alloc (&context->response, width, height) < 0)
    {
      egis0575_e_plane_free (&second_x);
      egis0575_e_plane_free (&cross);
      egis0575_e_plane_free (&second_y);
      return -1;
    }

  gradient (&context->image, &context->grad_x, &context->grad_y);
  gradient (&context->grad_x, &second_x, &cross);
  gradient (&context->grad_y, NULL, &second_y);

  for (size_t i = 0; i < (size_t) width * height; i++)
    {
      int32_t value = wrap_sub (wrap_mul (second_y.data[i], second_x.data[i]),
                                wrap_mul (cross.data[i], cross.data[i]));

      context->response.data[i] = (value + 7 + (value > 0)) >> 4;
      if (context->flags.data[i] != 0xff)
        context->flags.data[i] = second_x.data[i] < 0;
    }

  egis0575_e_plane_free (&second_x);
  egis0575_e_plane_free (&cross);
  egis0575_e_plane_free (&second_y);
  return 0;
}

typedef struct
{
  int32_t x, y, value;
  uint8_t flag;
} Candidate;

/* RVA 0x14d60: strict 3x3 maxima of the response plane above MIN_RESPONSE
 * outside the 0xff pixels, keeping the stronger of two candidates closer than
 * the suppression radius. Returns the candidate count. */
static int
detect_candidates (const Egis0575EContext *context, Candidate **candidates_out)
{
  int width = context->width, height = context->height, count = 0;
  int capacity = width * height / (RADIUS * RADIUS);
  const int32_t *n = context->response.data;
  const uint8_t *flags = context->flags.data;
  Candidate *candidates = calloc ((size_t) capacity, sizeof (*candidates));

  *candidates_out = candidates;
  if (!candidates)
    return 0;

  for (int y = MARGIN; y < height - MARGIN && count < capacity; y++)
    for (int x = MARGIN; x < width - MARGIN; x++)
      {
        size_t i = (size_t) y * width + x;
        int32_t value = n[i], slot;

        if (flags[i] == 0xff || value <= MIN_RESPONSE)
          continue;
        if (!(n[i - 1] < value && n[i + 1] < value &&
              n[i - width - 1] < value && n[i - width] < value && n[i - width + 1] < value &&
              n[i + width - 1] < value && n[i + width] < value && n[i + width + 1] < value))
          continue;

        slot = count;
        for (int k = 0; k < count; k++)
          if ((y - candidates[k].y) * (y - candidates[k].y) + (x - candidates[k].x) * (x - candidates[k].x) <
              RADIUS - (RADIUS >> 2))
            {
              if (abs32 (value) <= (uint32_t) candidates[k].value)
                {
                  slot = -1;
                  break;
                }
              slot = k;
              break;
            }

        if (slot < 0)
          continue;
        if (slot == count)
          count++;
        candidates[slot].x = x;
        candidates[slot].y = y;
        candidates[slot].value = (int32_t) abs32 (value);
        candidates[slot].flag = flags[i];

        if (count >= capacity)
          goto done;
      }

done:
  return count;
}

/* RVA 0x150b0: sub-pixel offset of a response maximum by a quadratic surface. */
static int
subpixel_offset (const Egis0575EPlane *plane, int x, int y, int32_t *offset_x, int32_t *offset_y)
{
  int width = plane->width;
  const int32_t *above = plane->data + (size_t) (y - 1) * width;
  const int32_t *row = above + width;
  const int32_t *below = row + width;
  int32_t left = row[x - 1], centre = row[x], right = row[x + 1];
  int32_t dxx = wrap_sub (wrap_add (left, right), wrap_mul (2, centre));
  int32_t dyy = wrap_sub (wrap_add (above[x], below[x]), wrap_mul (2, centre));
  int32_t dx = (right - left + 1) / 2;
  int32_t dy = (below[x] - above[x] + 1) / 2;
  int32_t mixed = wrap_add (wrap_add (above[x - 1], below[x + 1]),
                            wrap_sub (2, wrap_add (below[x - 1], above[x + 1])));
  int32_t determinant, a, b, scaled, rounding;

  mixed = (mixed + (mixed < 0 ? 3 : 0)) >> 2;
  determinant = wrap_sub (wrap_mul (mixed, mixed), wrap_mul (dyy, dxx));
  if (determinant == 0)
    return 0;

  a = wrap_sub (wrap_mul (dyy, dx), wrap_mul (mixed, dy));
  b = wrap_sub (wrap_mul (dxx, dy), wrap_mul (mixed, dx));
  if (abs32 (a) > abs32 (determinant) || abs32 (b) > abs32 (determinant))
    return 0;

  scaled = determinant >> 16;
  if (scaled == 0)
    {
      *offset_x = 0;
      *offset_y = 0;
      return 1;
    }
  rounding = (scaled - (determinant >> 31)) >> 1;
  *offset_x = (rounding + a) / scaled;
  *offset_y = (rounding + b) / scaled;
  return 1;
}

int
egis0575_e_detect_count_for_test (const Egis0575EContext *context)
{
  Candidate *candidates;
  int count = detect_candidates (context, &candidates);

  free (candidates);
  return count;
}

int
egis0575_e_detect (Egis0575EContext *context, Egis0575EFeatureSet *set)
{
  Candidate *candidates;
  int count;

  memset (set, 0, sizeof (*set));
  count = detect_candidates (context, &candidates);
  if (!candidates)
    return -1;

  set->features = calloc ((size_t) count + 1, sizeof (*set->features));
  if (!set->features)
    {
      free (candidates);
      return -1;
    }
  set->count = count;
  set->width = context->width;
  set->height = context->height;
  set->binarize_status = context->binarize_status;

  for (int i = 0; i < count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];

      feature->x = candidates[i].x;
      feature->y = candidates[i].y;
      feature->value = candidates[i].value > 0x1fff ? 0x1fff : candidates[i].value;
      feature->flag = candidates[i].flag;
    }
  free (candidates);
  return 0;
}

/* RVA 0x151f0: sub-pixel positions; candidates without a quadratic fit are dropped. */
int
egis0575_e_refine (Egis0575EFeatureSet *set, Egis0575EContext *context)
{
  int kept = 0;

  free (context->pos_x);
  free (context->pos_y);
  context->pos_x = calloc ((size_t) set->count + 1, sizeof (int));
  context->pos_y = calloc ((size_t) set->count + 1, sizeof (int));
  if (!context->pos_x || !context->pos_y)
    {
      free (context->pos_x);
      free (context->pos_y);
      context->pos_x = context->pos_y = NULL;
      set->count = 0;
      return -1;
    }

  for (int i = 0; i < set->count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];
      int32_t offset_x, offset_y;

      if (!subpixel_offset (&context->response, feature->x, feature->y, &offset_x, &offset_y))
        continue;

      context->pos_x[kept] = feature->x * 0x10000 + offset_x;
      context->pos_y[kept] = feature->y * 0x10000 + offset_y;
      set->features[kept++] = *feature;
    }
  set->count = kept;
  return 0;
}

/* The DLL's signed rounding idiom: add +-0x1000, then shift with the low
 * 13 bits of the sign mask folded in. */
static inline int32_t
div8192 (int32_t value)
{
  int32_t biased = value >= 0 ? value + 0x1000 : value - 0x1000;

  return (biased + (biased >> 31 & 0x1fff)) >> 13;
}

/* RVA 0x15430: dominant orientation of a point. The weighted gradients of an
 * 11x11 lattice of stride 2 accumulate per 8 degree bin (45 bins); the first
 * eight bins are repeated after the last, and an 8-bin sliding window over 53
 * slots takes the vector sum of largest magnitude (46 windows, each covering
 * slots n - 7 .. n). Returns
 * degrees, -1 when every gradient is zero. */
static int16_t
orientation (const Egis0575EContext *context, int x, int y)
{
  enum { BINS = 45, SPAN = 8, SLOTS = BINS + SPAN };
  int width = context->width;
  int32_t hist_x[SLOTS] = { 0 }, hist_y[SLOTS] = { 0 };
  int32_t sum_x = 0, sum_y = 0, best_x = 0, best_y = 0;
  uint32_t best_mag = 0;

  for (int row = 0, oy = y - 10; row < 11; row++, oy += 2)
    for (int col = 0, ox = x - 10; col < 11; col++, ox += 2)
      {
        size_t i = (size_t) oy * width + ox;
        int32_t gx = wrap_mul (context->grad_x.data[i], pyramid[row * 11 + col]);
        int32_t gy = wrap_mul (context->grad_y.data[i], pyramid[row * 11 + col]);
        int bin;

        if (gx == 0 && gy == 0)
          continue;
        bin = angle_degrees (gy, gx) >> 3;
        hist_x[bin] = wrap_add (hist_x[bin], gx);
        hist_y[bin] = wrap_add (hist_y[bin], gy);
      }

  /* wrap the first SPAN bins to the end so the window can cross 0 degrees */
  for (int i = 0; i < SPAN; i++)
    {
      hist_x[BINS + i] = hist_x[i];
      hist_y[BINS + i] = hist_y[i];
    }

  for (int n = 0; n < SLOTS; n++)
    {
      int32_t sx, sy;
      uint32_t magnitude;

      sum_x = wrap_add (sum_x, hist_x[n]);
      sum_y = wrap_add (sum_y, hist_y[n]);
      if (n < SPAN - 1)
        continue;
      sx = div8192 (sum_x);
      sy = div8192 (sum_y);
      magnitude = (uint32_t) wrap_mul (sx, sx) + (uint32_t) wrap_mul (sy, sy);
      if (magnitude > best_mag)
        {
          best_mag = magnitude;
          best_x = sum_x;
          best_y = sum_y;
        }
      sum_x = wrap_sub (sum_x, hist_x[n - (SPAN - 1)]);
      sum_y = wrap_sub (sum_y, hist_y[n - (SPAN - 1)]);
    }

  if (best_x == 0 && best_y == 0)
    return -1;
  return (int16_t) angle_degrees (best_y, best_x);
}

int
egis0575_e_orientation_for_test (const Egis0575EContext *context, int x, int y)
{
  return orientation (context, x, y);
}

static inline int
q16_round (int32_t value)
{
  return (value + 0x7fff + (value > 0)) >> 16;
}

/* RVA 0x15770: means over the cells of a rotated grid centred on (x0, y0):
 * for each tier a (tier + 2) square lattice of cell x cell pixels with the
 * image value, and the gradient vector rotated into the grid frame. The grid
 * axes are (cos, -sin) and (sin, cos) in Q16. Fails (-1) when a cell has
 * fewer than 12 pixels inside the image. */
static int
sample_cells (int32_t *means, int cell, int32_t x0, int32_t y0, int32_t cos_, int32_t sin_,
              const Egis0575EContext *context)
{
  int width = context->width, height = context->height;
  int columns = 0, rows = 0;

  while (-RADIUS + columns * cell < RADIUS)
    columns++;
  while (-RADIUS + rows * cell < RADIUS)
    rows++;

  for (int row = 0; row < rows; row++)
    {
      int32_t base_y = y0 + (-RADIUS + row * cell) * sin_ - RADIUS * cos_;
      int32_t base_x = x0 + (-RADIUS + row * cell) * cos_ + RADIUS * sin_;

      for (int col = 0; col < columns; col++)
        {
          int32_t *out = means + (row * columns + col) * EGIS0575_E_CHANNELS;
          int32_t cell_x = base_x - col * cell * sin_;
          int32_t cell_y = base_y + col * cell * cos_;
          int32_t sum_image = 0, sum_x = 0, sum_y = 0;
          int valid = 0, mean_x, mean_y;
          int32_t rotated_x, rotated_y;

          for (int j = 0; j < cell; j++)
            {
              int32_t px = cell_x + j * cos_, py = cell_y + j * sin_;

              for (int i = 0; i < cell; i++, px -= sin_, py += cos_)
                {
                  int iy = q16_round (py), ix = q16_round (px);

                  if (ix < 0 || iy < 0 || ix >= width || iy >= height)
                    continue;
                  sum_image += context->image.data[(size_t) iy * width + ix];
                  sum_x += context->grad_x.data[(size_t) iy * width + ix];
                  sum_y += context->grad_y.data[(size_t) iy * width + ix];
                  valid++;
                }
            }

          if (valid < 12)
            return -1;
          mean_x = (sum_x > 0 ? sum_x + 8 : sum_x + 7) >> 4;
          mean_y = (sum_y > 0 ? sum_y + 8 : sum_y + 7) >> 4;
          rotated_x = mean_x * cos_ + mean_y * sin_;
          rotated_y = mean_y * cos_ - mean_x * sin_;
          out[0] = sum_image / valid;
          out[1] = ((rotated_x > 0 ? rotated_x + 0x800 : rotated_x + 0x7ff) >> 12) / valid;
          out[2] = ((rotated_y > 0 ? rotated_y + 0x800 : rotated_y + 0x7ff) >> 12) / valid;
        }
    }
  return 1;
}

int
egis0575_e_cells_for_test (const Egis0575EContext *context, int cell, int32_t x0, int32_t y0,
                           int angle, int32_t *means)
{
  return sample_cells (means, cell, x0, y0, cos_q16[angle], sin_q16[angle], context);
}

/* RVA 0x15b70: descriptor bits. Three tiers of cell grids (2x2, 3x3, 4x4)
 * sampled on the rotated lattice; every ordered pair of cells of the same
 * channel contributes one bit, later cell less than earlier one. 162 bits per
 * channel. Fails (-1) when the grid leaves the image. */
static int
descriptor (Egis0575EFeature *feature, int32_t x0, int32_t y0, const Egis0575EContext *context)
{
  static const int factors[3] = { 0x4000, 0x2aab, 0x2000 };
  int32_t cos_ = cos_q16[feature->angle], sin_ = sin_q16[feature->angle];
  int bit = 0;

  memset (feature->desc, 0, sizeof (feature->desc));
  for (int tier = 0; tier < 3; tier++)
    {
      int scaled = factors[tier] * RADIUS, cell = scaled >> 14, cells = (tier + 2) * (tier + 2);
      int32_t means[16 * EGIS0575_E_CHANNELS];

      if (cell * 0x4000 < scaled)
        cell++;
      if (sample_cells (means, cell, x0, y0, cos_, sin_, context) < 1)
        return -1;

      for (int channel = 0; channel < EGIS0575_E_CHANNELS; channel++)
        for (int a = 0; a < cells; a++)
          for (int b = a + 1; b < cells; b++, bit++)
            feature->desc[bit >> 3] |= (uint8_t) ((means[b * EGIS0575_E_CHANNELS + channel] <
                                                   means[a * EGIS0575_E_CHANNELS + channel]) << (bit & 7));
    }
  return 0;
}

/* RVA 0x15d70: orientation and descriptor of every refined candidate, in the
 * rotated frame of its sub-pixel position. The record coordinates become the
 * rounded sub-pixel pixel (what the serialised record carries). Features
 * without a usable orientation or grid are dropped. */
void
egis0575_e_describe (Egis0575EFeatureSet *set, Egis0575EContext *context)
{
  int kept = 0;

  for (int i = 0; i < set->count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];
      int x = (context->pos_x[i] + 0x7fff) >> 16, y = (context->pos_y[i] + 0x7fff) >> 16;

      feature->x = x;
      feature->y = y;
      feature->angle = orientation (context, x, y);
      if (feature->angle >= 0 && descriptor (feature, context->pos_x[i], context->pos_y[i], context) < 0)
        feature->angle = -1;
    }

  for (int i = 0; i < set->count; i++)
    if (set->features[i].angle >= 0)
      set->features[kept++] = set->features[i];
  set->count = kept;
}

static int
engine_geometry (Egis0575EGeometry geometry, int *input_width, int *input_height,
                 int *work_width, int *work_height)
{
  int rounding;

  switch (geometry)
    {
    case EGIS0575_E_GEOMETRY_LOCAL:
      *input_width = EGIS0575_E_INPUT_WIDTH;
      *input_height = EGIS0575_E_INPUT_HEIGHT;
      rounding = 0x1ff;
      break;
    case EGIS0575_E_GEOMETRY_SENSOR:
      *input_width = EGIS0575_E_RAW_WIDTH;
      *input_height = EGIS0575_E_RAW_HEIGHT;
      rounding = 0x200;
      break;
    default:
      return -1;
    }
  *work_width = (*input_width * EGIS0575_E_SCALE + rounding) >> 10;
  *work_height = (*input_height * EGIS0575_E_SCALE + rounding) >> 10;
  return 0;
}

static int
engine_extract (const uint8_t *raw, Egis0575EFeatureSet *set, int keep_image,
                Egis0575EGeometry geometry)
{
  Egis0575EContext context = { 0 };
  Egis0575EImage input, resampled = { 0, 0, NULL };
  int input_width, input_height, work_width, work_height;

  if (!set)
    return -1;
  memset (set, 0, sizeof (*set));
  if (!raw || keep_image < 0 || keep_image > 1 ||
      engine_geometry (geometry, &input_width, &input_height, &work_width, &work_height) < 0)
    return -1;
  if (egis0575_e_image_alloc (&input, input_width, input_height) < 0)
    return -1;
  memcpy (input.data, raw, (size_t) EGIS0575_E_RAW_WIDTH * EGIS0575_E_RAW_HEIGHT);
  if (geometry == EGIS0575_E_GEOMETRY_LOCAL &&
      egis0575_e_area_resample (input.data, EGIS0575_E_RAW_WIDTH, EGIS0575_E_RAW_HEIGHT,
                                input_width, input_height) < 0)
    {
      egis0575_e_image_free (&input);
      return -1;
    }

  if (egis0575_e_bilinear_resample (&input, work_width, work_height, &resampled) < 0)
    {
      egis0575_e_image_free (&input);
      return -1;
    }
  egis0575_e_image_free (&input);

  if (egis0575_e_context_prepare (&context, &resampled) < 0 ||
      egis0575_e_context_planes (&context) < 0 ||
      egis0575_e_detect (&context, set) < 0)
    goto fail;
  egis0575_e_image_free (&resampled);

  if (egis0575_e_refine (set, &context) < 0)
    goto fail;
  egis0575_e_describe (set, &context);
  if (keep_image)
    {
      /* FUN_180016260 retains a byte reconstruction of the smoothed Q13
       * plane, not raw pixels or the NBIS-enhanced snapshot. */
      if (egis0575_e_image_alloc (&set->match_image, context.width, context.height) < 0)
        goto fail;
      for (int i = 0; i < context.width * context.height; i++)
        set->match_image.data[i] = (uint8_t) (((uint32_t) context.image.data[i] * 0x7f8 + 0x8000) >> 16);
    }
  egis0575_e_context_clear (&context);
  return 0;

fail:
  egis0575_e_image_free (&resampled);
  egis0575_e_image_free (&set->match_image);
  free (set->features);
  memset (set, 0, sizeof (*set));
  egis0575_e_context_clear (&context);
  return -1;
}

int
egis0575_e_extract (const uint8_t *raw, Egis0575EFeatureSet *set)
{
  return engine_extract (raw, set, 0, EGIS0575_E_GEOMETRY_LOCAL);
}

int
egis0575_e_extract_live (const uint8_t *raw, Egis0575EFeatureSet *set)
{
  return engine_extract (raw, set, 1, EGIS0575_E_GEOMETRY_LOCAL);
}

int
egis0575_e_extract_geometry (const uint8_t *raw, Egis0575EFeatureSet *set,
                              Egis0575EGeometry geometry, int keep_image)
{
  return engine_extract (raw, set, keep_image, geometry);
}

/* RVA 0xeb20 + 0xebb0 + 0x4ec0. */
int
egis0575_e_serialize (const Egis0575EFeatureSet *set, uint8_t *buffer, int capacity)
{
  int valid = 0, offset = 16, record = 8 + (EGIS0575_E_CHANNELS * 0xa2 + 7) / 8;

  for (int i = 0; i < set->count; i++)
    valid += set->features[i].angle >= 0;
  if (capacity < 5 + 11 + valid * record)
    return -1;

  for (int i = 0; i < set->count; i++)
    {
      const Egis0575EFeature *feature = &set->features[i];
      uint32_t packed;

      if (feature->angle < 0)
        continue;
      buffer[offset] = (uint8_t) feature->x;
      buffer[offset + 1] = (uint8_t) feature->y;
      buffer[offset + 2] = (uint8_t) feature->angle;
      packed = ((uint32_t) (feature->flag & 1) << 22) | ((uint32_t) (feature->x >> 8 & 7) << 18) |
               ((uint32_t) (feature->y >> 8 & 7) << 14) | ((uint32_t) (feature->angle >> 8 & 1) << 13) |
               ((uint32_t) (feature->x < 0) << 21) | ((uint32_t) (feature->y < 0) << 17) |
               ((uint32_t) feature->value & 0x1fff);
      for (int k = 0; k < 4; k++)
        buffer[offset + 3 + k] = (uint8_t) (packed >> (8 * k));
      buffer[offset + 7] = (uint8_t) feature->priority;
      memcpy (buffer + offset + 8, feature->desc, EGIS0575_E_DESC_BYTES);
      offset += record;
    }

  /* header of FUN_18000eb20: type 0x47, 0x01, count, width, height, channels,
   * the binarisation status and one trailing flag byte */
  buffer[5] = 0x47;
  buffer[6] = 0x01;
  buffer[7] = (uint8_t) valid;
  buffer[8] = (uint8_t) (valid >> 8);
  buffer[9] = (uint8_t) set->width;
  buffer[10] = (uint8_t) (set->width >> 8);
  buffer[11] = (uint8_t) set->height;
  buffer[12] = (uint8_t) (set->height >> 8);
  buffer[13] = EGIS0575_E_CHANNELS;
  buffer[14] = set->binarize_status;
  buffer[15] = 0;

  buffer[0] = 0x44;
  buffer[1] = (uint8_t) ((offset - 4) >> 16);
  buffer[2] = (uint8_t) ((offset - 4) >> 8);
  buffer[3] = (uint8_t) (offset - 4);
  buffer[4] = 0x45;
  return offset;
}

/* ---- Model 5 MatchMinutia (FUN_18000ab80 and its geometry/rescue helpers) ----
 * The persisted gallery contains records only. Image-assisted re-description
 * uses an optional live probe image, never an invented gallery image. */
#define ENGINE_MATCH_HAMMING 115
#define ENGINE_MATCH_RATIO_NUM 700
#define ENGINE_MATCH_RATIO_DEN 1024
#define ENGINE_MATCH_ANGLE_TOL 7
#define ENGINE_MATCH_MIN 5
#define ENGINE_MATCH_POSITION_TOL 8

typedef struct
{
  int probe_index;
  int hamming;
  int angle_delta;
  int dx, dy;
  int good;
  int gallery_index;
} Egis0575EMatchPair;

static int
engine_hamming (const uint8_t *a, const uint8_t *b)
{
  int distance = 0;

  /* The DLL compares descriptor qwords.  The serialized descriptor has 61
   * meaningful bytes and three zero padding bytes in the 0x50-byte record. */
  for (int i = 0; i < EGIS0575_E_DESC_BYTES; i += 8)
    {
      uint64_t x = 0, y = 0;
      size_t n = (size_t) (EGIS0575_E_DESC_BYTES - i > 8 ? 8 : EGIS0575_E_DESC_BYTES - i);

      memcpy (&x, a + i, n);
      memcpy (&y, b + i, n);
      /* Keep the complete distance: the DLL's ratio gate compares the
       * second-nearest record against the best one, so truncating at the
       * acceptance budget would turn a valid best/second pair into a false
       * ambiguity. The caller applies the 115 budget to the best distance. */
      distance += __builtin_popcountll (x ^ y);
    }
  return distance;
}

static int
engine_circ_angle (int degrees)
{
  degrees %= 360;
  if (degrees < 0)
    degrees += 360;
  return degrees > 180 ? 360 - degrees : degrees;
}

static int
engine_match_weight (int hamming)
{
  int quality = 128 - hamming;

  return quality > 0 ? (quality >> 4) + 1 : 1;
}

/* FUN_180009b20: choose the weighted mean of the strongest seven-degree
 * circular window.  The DLL stores angle deltas in [0, 359] before this
 * routine, so retain that convention here. */
static int
engine_angle_mode (const Egis0575EMatchPair *pairs, int n)
{
  int histogram[360] = { 0 };
  int best_sum = 0, best_weighted = 0, sum = 0, weighted = 0;
  const int half = ENGINE_MATCH_ANGLE_TOL / 2;

  for (int i = 0; i < n; i++)
    histogram[pairs[i].angle_delta] += engine_match_weight (pairs[i].hamming);

  /* Match the DLL's padded histogram scan and first-winning-window ties.
   * Its signed division adds +sum/2 even for a negative weighted sum. */
  for (int i = 0; i < 360 + ENGINE_MATCH_ANGLE_TOL; i++)
    {
      int angle = i - half;
      int weight = histogram[(angle + 360) % 360];

      if (i >= ENGINE_MATCH_ANGLE_TOL)
        {
          int removed = angle - ENGINE_MATCH_ANGLE_TOL;
          int old = histogram[(removed + 360) % 360];

          sum -= old;
          weighted -= old * removed;
        }
      sum += weight;
      weighted += angle * weight;
      if (sum > best_sum)
        {
          best_sum = sum;
          best_weighted = weighted;
        }
    }
  return best_sum ? ((best_weighted + best_sum / 2) / best_sum + 360) % 360 : 0;
}

/* FUN_180009cd0: weighted mode of one coordinate difference over a window of
 * cfg[0x14] = 8 pixels. This preserves the DLL's min-relative histogram so
 * large translations do not silently wrap into an unrelated bucket. */
static int
engine_position_mode (const Egis0575EMatchPair *pairs, int n, int use_y, int *position_out)
{
  int min_value = INT_MAX, max_value = INT_MIN;
  int best_sum = 0, best_weighted = 0;
  int histogram_size;
  int *histogram;

  *position_out = 0;
  for (int i = 0; i < n; i++)
    {
      int value = use_y ? pairs[i].dy : pairs[i].dx;

      if (!pairs[i].good)
        continue;
      if (value < min_value)
        min_value = value;
      if (value > max_value)
        max_value = value;
    }
  if (min_value > max_value || max_value - min_value > 4096)
    return 0;

  histogram_size = max_value - min_value + 1;
  histogram = calloc ((size_t) histogram_size, sizeof (*histogram));
  if (!histogram)
    return -1;
  for (int i = 0; i < n; i++)
    {
      int value = use_y ? pairs[i].dy : pairs[i].dx;

      if (pairs[i].good)
        histogram[value - min_value] += engine_match_weight (pairs[i].hamming);
    }

  /* The DLL scans right endpoints, including initial partial windows, and
   * rounds the min-relative mean before adding the signed minimum. */
  {
    int sum = 0, weighted = 0;

    for (int end = 0; end < histogram_size; end++)
      {
        if (end >= ENGINE_MATCH_POSITION_TOL)
          {
            int removed = end - ENGINE_MATCH_POSITION_TOL;

            sum -= histogram[removed];
            weighted -= removed * histogram[removed];
          }
        sum += histogram[end];
        weighted += end * histogram[end];
        if (sum > best_sum)
          {
            best_sum = sum;
            best_weighted = weighted;
          }
      }
  }
  free (histogram);
  *position_out = best_sum ? (best_weighted + best_sum / 2) / best_sum + min_value : 0;
  return 0;
}

static int
engine_round10 (int64_t value)
{
  return (int) ((value + (value > 0) + 0x1ff) >> 10);
}

/* FUN_18000a1b0: rotate the probe into gallery coordinates. */
static void
engine_rotate (Egis0575EFeatureSet *probe, int rotation)
{
  int inverse = (360 - rotation) % 360;
  int c = (cos_q16[inverse] + (cos_q16[inverse] > 0) + 31) >> 6;
  int s = (sin_q16[inverse] + (sin_q16[inverse] > 0) + 31) >> 6;
  int cx = probe->width * 512, cy = probe->height * 512;
  int ax = ((abs (c) - 1024) * probe->width + abs (s) * probe->height) / 2;
  int ay = ((abs (c) - 1024) * probe->height + abs (s) * probe->width) / 2;

  if (!rotation)
    return;
  for (int p = 0; p < probe->count; p++)
    {
      Egis0575EFeature *f = &probe->features[p];
      int x = f->x * 1024 - cx, y = f->y * 1024 - cy;

      f->x = engine_round10 ((int64_t) engine_round10 ((int64_t) x * c - (int64_t) y * s) + cx + ax);
      f->y = engine_round10 ((int64_t) engine_round10 ((int64_t) x * s + (int64_t) y * c) + cy + ay);
      f->angle = (f->angle - rotation + 360) % 360;
    }
}

static void
engine_inverse_point (int x, int y, int rotation, int dx, int dy,
                      int width, int height, int *out_x, int *out_y)
{
  int inverse = (360 - rotation) % 360;
  int c = (cos_q16[inverse] + (cos_q16[inverse] > 0) + 31) >> 6;
  int s = (sin_q16[inverse] + (sin_q16[inverse] > 0) + 31) >> 6;
  int ax = (abs (s) * height + (abs (c) - 1024) * width) / 2;
  int ay = (abs (s) * width + (abs (c) - 1024) * height) / 2;
  int px = (x + dx) * 1024 - ax - width * 512;
  int py = (y + dy) * 1024 - ay - height * 512;

  *out_x = engine_round10 ((int64_t) engine_round10 ((int64_t) px * c + (int64_t) py * s) + width * 512);
  *out_y = engine_round10 ((int64_t) engine_round10 ((int64_t) py * c - (int64_t) px * s) + height * 512);
}

/* FUN_18000a0b0: the distance is squared; ties prefer the smaller angular
 * difference and then the later record, not the descriptor nearest neighbour. */
static int
engine_near_record (const Egis0575EFeatureSet *probe, const Egis0575EFeature *f,
                    int limit, int *distance_out)
{
  int best = -1, angle = 360;

  for (int p = 0; p < probe->count; p++)
    {
      const Egis0575EFeature *candidate = &probe->features[p];
      int dy = candidate->y - f->y, dx = candidate->x - f->x;
      int distance = dy * dy;
      int delta;

      if (candidate->angle < 0 || distance >= limit)
        continue;
      distance += dx * dx;
      if (distance > limit)
        continue;
      delta = engine_circ_angle (candidate->angle - f->angle);
      if (distance != limit || delta <= angle)
        {
          best = p;
          limit = distance;
          angle = delta;
        }
    }
  if (distance_out)
    *distance_out = limit;
  return best;
}

static int
engine_pair_has_probe (const Egis0575EMatchPair *pairs, int n, int probe)
{
  for (int i = 0; i < n; i++)
    if (pairs[i].probe_index == probe)
      return 1;
  return 0;
}

static int
engine_rescue (const Egis0575EFeatureSet *gallery, Egis0575EFeatureSet *probe,
               Egis0575EMatchPair *pairs, int *count, Egis0575EMatchResult *result)
{
  Egis0575EContext context = { 0 };
  int maximum_priority = 0, status = 0;
  const int margin = (RADIUS * 0x16a0a + 0x8000) >> 16;

  if (egis0575_e_plane_alloc (&context.image, probe->width, probe->height) < 0 ||
      egis0575_e_plane_alloc (&context.grad_x, probe->width, probe->height) < 0 ||
      egis0575_e_plane_alloc (&context.grad_y, probe->width, probe->height) < 0)
    {
      status = -1;
      goto done;
    }
  context.width = probe->width;
  context.height = probe->height;
  egis0575_e_plane_from_image (&context.image, &probe->match_image);
  gradient (&context.image, &context.grad_x, &context.grad_y);
  for (int g = 0; g < gallery->count; g++)
    if (gallery->features[g].priority > maximum_priority)
      maximum_priority = gallery->features[g].priority;

  for (int priority = maximum_priority; priority >= 0; priority--)
    for (int g = 0; g < gallery->count; g++)
      {
        const Egis0575EFeature *f = &gallery->features[g];
        int near, distance, hamming, already = 0;

        if (f->angle < 0 || f->priority != priority)
          continue;
        for (int i = 0; i < *count; i++)
          {
            const Egis0575EFeature *used = &gallery->features[pairs[i].gallery_index];

            if (abs (used->x - f->x) < 10 && abs (used->y - f->y) < 10)
              already = 1;
          }
        if (already)
          continue;
        near = engine_near_record (probe, f, 36, &distance);
        if (near >= 0 && engine_pair_has_probe (pairs, *count, near))
          continue;
        hamming = near >= 0 ? engine_hamming (f->desc, probe->features[near].desc) : INT_MAX;
        if (distance >= 10 || hamming > ENGINE_MATCH_HAMMING)
          {
            int x, y, spare = -1, response = 8192;
            Egis0575EFeature replacement;

            engine_inverse_point (f->x, f->y, result->rotation, result->dx, result->dy,
                                  probe->width, probe->height, &x, &y);
            if (x < margin || y < margin || x > probe->width - margin || y > probe->height - margin)
              continue;
            for (int p = 0; p < probe->count; p++)
              if (probe->features[p].angle >= 0 && probe->features[p].value < response &&
                  !engine_pair_has_probe (pairs, *count, p))
                {
                  spare = p;
                  response = probe->features[p].value;
                }
            if (spare < 0)
              goto done;
            replacement = probe->features[spare];
            memset (replacement.desc, 0, sizeof (replacement.desc));
            replacement.angle = (f->angle + result->rotation) % 360;
            if (descriptor (&replacement, x * 65536, y * 65536, &context) < 0)
              continue;
            hamming = engine_hamming (f->desc, replacement.desc);
            if (hamming > ENGINE_MATCH_HAMMING)
              continue;
            replacement.x = f->x;
            replacement.y = f->y;
            replacement.value = f->value;
            probe->features[spare] = replacement;
            near = spare;
            result->rescued++;
          }
        pairs[*count] = (Egis0575EMatchPair) { .probe_index = near, .hamming = hamming,
                                            .good = 1, .gallery_index = g };
        (*count)++;
        if (*count >= probe->count)
          goto done;
      }

done:
  egis0575_e_context_clear (&context);
  return status;
}

static int
engine_match_input_valid (const Egis0575EFeatureSet *set)
{
  if (!set || set->count < 0 || set->count > 4096 ||
      (set->count && !set->features) || set->width < 1 || set->width > 4096 ||
      set->height < 1 || set->height > 4096)
    return 0;
  for (int i = 0; i < set->count; i++)
    if (set->features[i].angle >= 360 || set->features[i].x < -4096 ||
        set->features[i].x > 4096 || set->features[i].y < -4096 || set->features[i].y > 4096)
      return 0;
  return !set->match_image.data || (set->match_image.width >= 2 && set->match_image.height >= 2 &&
                                   set->match_image.width == set->width &&
                                   set->match_image.height == set->height);
}

static int
engine_match (const Egis0575EFeatureSet *gallery,
              const Egis0575EFeatureSet *probe,
              Egis0575EMatchResult *result,
              Egis0575EMatchPair **pairs_out)
{
  Egis0575EMatchResult output = { 0 };
  Egis0575EMatchPair *pairs = NULL;
  Egis0575EFeatureSet working = { 0 };
  int n = 0, status = 0;

  if (!engine_match_input_valid (gallery) || !engine_match_input_valid (probe) ||
      gallery->width != probe->width || gallery->height != probe->height)
    {
      status = -1;
      goto done;
    }
  if (!gallery->count || !probe->count)
    goto done;
  pairs = calloc ((size_t) gallery->count + probe->count, sizeof (*pairs));
  working = *probe;
  working.features = malloc ((size_t) probe->count * sizeof (*working.features));
  if (!pairs || !working.features)
    {
      status = -1;
      goto done;
    }
  memcpy (working.features, probe->features, (size_t) probe->count * sizeof (*working.features));

  /* FUN_180009ff0 replaces a previous correspondence only when this gallery
   * record has a strictly better distance. Used probes remain in NN searches. */
  for (int g = 0; g < gallery->count; g++)
    {
      const Egis0575EFeature *f = &gallery->features[g];
      int best = 488, second = 488, selected = -1, slot = -1;

      if (f->angle < 0)
        continue;
      for (int p = 0; p < probe->count; p++)
        {
          const Egis0575EFeature *candidate = &probe->features[p];
          int h;

          if (candidate->angle < 0 || candidate->flag != f->flag)
            continue;
          h = engine_hamming (f->desc, candidate->desc);
          if (h < best)
            {
              second = best;
              best = h;
              selected = p;
            }
          else if (h < second)
            second = h;
        }
      if (selected < 0 || best > ENGINE_MATCH_HAMMING ||
          best * ENGINE_MATCH_RATIO_DEN >= second * ENGINE_MATCH_RATIO_NUM)
        continue;
      for (int i = 0; i < n; i++)
        if (pairs[i].probe_index == selected)
          slot = i;
      if (slot >= 0 && pairs[slot].hamming <= best)
        continue;
      if (slot < 0)
        slot = n++;
      pairs[slot] = (Egis0575EMatchPair) {
        .probe_index = selected, .hamming = best,
        .angle_delta = (probe->features[selected].angle - f->angle + 360) % 360,
        .good = 1, .gallery_index = g,
      };
    }

  if (n > 0)
    {
      int kept = 0, angle_kept = 0;

      output.rotation = engine_angle_mode (pairs, n);
      for (int i = 0; i < n; i++)
        {
          pairs[i].good = engine_circ_angle (pairs[i].angle_delta - output.rotation) <= ENGINE_MATCH_ANGLE_TOL;
          angle_kept += pairs[i].good;
        }
      if (angle_kept >= 2)
        {
          engine_rotate (&working, output.rotation);
          for (int i = 0; i < n; i++)
            {
              const Egis0575EFeature *f = &gallery->features[pairs[i].gallery_index];
              const Egis0575EFeature *p = &working.features[pairs[i].probe_index];

              pairs[i].dx = p->x - f->x;
              pairs[i].dy = p->y - f->y;
            }
          status = engine_position_mode (pairs, n, 0, &output.dx);
          if (status < 0)
            goto done;
          for (int i = 0; i < n; i++)
            if (abs (pairs[i].dx - output.dx) > ENGINE_MATCH_POSITION_TOL)
              pairs[i].good = 0;
          status = engine_position_mode (pairs, n, 1, &output.dy);
          if (status < 0)
            goto done;
          for (int i = 0; i < n; i++)
            if (abs (pairs[i].dy - output.dy) > ENGINE_MATCH_POSITION_TOL)
              pairs[i].good = 0;
          for (int p = 0; p < working.count; p++)
            {
              working.features[p].x -= output.dx;
              working.features[p].y -= output.dy;
            }
        }
      for (int i = 0; i < n; i++)
        if (pairs[i].good)
          pairs[kept++] = pairs[i];
      n = kept;
    }

  if (n >= ENGINE_MATCH_MIN)
    {
      if (probe->match_image.data)
        {
          if (engine_rescue (gallery, &working, pairs, &n, &output) < 0)
            {
              status = -1;
              goto done;
            }
        }
      else
        {
          /* ab80's no-image branch can add an unmatched nearby record. Its
           * curvature/angle/strict distance gates differ from a6c0. */
          for (int g = 0; g < gallery->count; g++)
            {
              const Egis0575EFeature *f = &gallery->features[g];
              int used = 0, near, h;

              if (f->angle < 0)
                continue;
              for (int i = 0; i < n; i++)
                used |= pairs[i].gallery_index == g;
              if (used)
                continue;
              near = engine_near_record (&working, f, 9, NULL);
              if (near < 0)
                continue;
              if (working.features[near].flag != f->flag)
                {
                  output.score -= 2;
                  continue;
                }
              if (engine_circ_angle (f->angle - working.features[near].angle) > ENGINE_MATCH_ANGLE_TOL)
                continue;
              h = engine_hamming (f->desc, working.features[near].desc);
              if (h < ENGINE_MATCH_HAMMING && !engine_pair_has_probe (pairs, n, near))
                pairs[n++] = (Egis0575EMatchPair) { .probe_index = near, .hamming = h,
                                                   .good = 1, .gallery_index = g };
              else if (h > 256)
                output.score -= h / (f->priority == -5 ? 4 : 2);
            }
        }
    }
  output.votes = n;
  for (int i = 0; i < n; i++)
    output.score += 128 - pairs[i].hamming;
  if (output.score < 0)
    output.score = 0;

done:
  if (pairs_out)
    {
      *pairs_out = status < 0 ? NULL : pairs;
      if (status >= 0)
        pairs = NULL;
    }
  free (pairs);
  free (working.features);
  if (status < 0)
    memset (&output, 0, sizeof output);
  if (result)
    *result = output;
  return status < 0 ? status : output.score;
}

int
egis0575_e_match_full (const Egis0575EFeatureSet *gallery,
                        const Egis0575EFeatureSet *probe,
                        Egis0575EMatchResult *result)
{
  return engine_match (gallery, probe, result, NULL);
}

int
egis0575_e_match (const Egis0575EFeatureSet *gallery,
                   const Egis0575EFeatureSet *probe,
                   int *votes_out)
{
  Egis0575EMatchResult result;
  int status = egis0575_e_match_full (gallery, probe, &result);

  if (votes_out)
    *votes_out = status < 0 ? 0 : result.votes;
  return status < 0 ? 0 : result.score;
}

int
egis0575_e_enroll_same_placement (const Egis0575EFeatureSet *gallery,
                                     const Egis0575EFeatureSet *candidate,
                                     Egis0575EMatchResult *match_out)
{
  Egis0575EMatchResult match = { 0 };
  int status = egis0575_e_match_full (gallery, candidate, &match);

  if (match_out)
    *match_out = match;
  if (status < 0)
    return -1;

  /* FUN_18000d110: cfg[0x1e] is inclusive for score, while cfg[0x1d]
   * produces strict translation and angle bounds: 4*5=20 px and 2*5+10=20°. */
  return match.votes >= EGIS0575_E_ENROLL_SAME_MIN_VOTES &&
         match.score >= EGIS0575_E_ENROLL_SAME_SCORE &&
         abs (match.dx) < EGIS0575_E_ENROLL_SAME_SHIFT &&
         abs (match.dy) < EGIS0575_E_ENROLL_SAME_SHIFT &&
         (match.rotation < EGIS0575_E_ENROLL_SAME_ROTATION ||
          match.rotation > 360 - EGIS0575_E_ENROLL_SAME_ROTATION);
}

Egis0575EEnrollDecision
egis0575_e_enroll_decide (const Egis0575EFeatureSet *gallery,
                         int gallery_count,
                         const Egis0575EFeatureSet *candidate,
                         Egis0575EMatchResult *best_match_out)
{
  return egis0575_e_enroll_decide_indexed (gallery, gallery_count, candidate, best_match_out, NULL);
}

Egis0575EEnrollDecision
egis0575_e_enroll_decide_indexed (const Egis0575EFeatureSet *gallery,
                                 int gallery_count,
                                 const Egis0575EFeatureSet *candidate,
                                 Egis0575EMatchResult *best_match_out,
                                 unsigned *same_stage_out)
{
  Egis0575EMatchResult best = { 0 }, best_similar = { 0 };
  unsigned same_stage = 0;

  if (same_stage_out)
    *same_stage_out = 0;
  if (best_match_out)
    memset (best_match_out, 0, sizeof (*best_match_out));
  if (gallery_count < 0 || (gallery_count > 0 && !gallery) || !candidate)
    return EGIS0575_E_ENROLL_MATCH_FAILED;

  for (int i = 0; i < gallery_count; i++)
    {
      Egis0575EMatchResult match = { 0 };
      int same = egis0575_e_enroll_same_placement (&gallery[i], candidate, &match);

      if (same < 0)
        return EGIS0575_E_ENROLL_MATCH_FAILED;
      if (!i || match.score > best.score)
        best = match;
      if (same && (!same_stage || match.score > best_similar.score))
        {
          best_similar = match;
          same_stage = i + 1;
        }
    }
  if (same_stage_out)
    *same_stage_out = same_stage;
  if (best_match_out)
    *best_match_out = same_stage ? best_similar : best;
  return same_stage ? EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED : EGIS0575_E_ENROLL_ACCEPT;
}

/* Directed enrollment edges retain correspondences and the probe priority
 * snapshot made by cee0. Reversing the edge changes both of these. */
typedef struct
{
  Egis0575EMatchResult match;
  Egis0575EMatchPair *pairs;
  int8_t *priorities;
} Egis0575EEnrollEdge;

typedef struct
{
  int count;
  Egis0575EFeatureSet *frames;
  Egis0575EEnrollEdge *edges;
  uint8_t *graph;
  uint8_t *used;
} Egis0575EEnrollContext;

static void
enroll_set_clear (Egis0575EFeatureSet *set)
{
  free (set->features);
  memset (set, 0, sizeof (*set));
}

static int
enroll_set_copy (Egis0575EFeatureSet *out, const Egis0575EFeatureSet *in)
{
  *out = *in;
  memset (&out->match_image, 0, sizeof out->match_image);
  out->features = malloc ((size_t) in->count * sizeof (*out->features));
  if (!out->features)
    {
      memset (out, 0, sizeof (*out));
      return -1;
    }
  memcpy (out->features, in->features, (size_t) in->count * sizeof (*out->features));
  return 0;
}

/* FUN_18000cee0: only a qualifying directed match increments source
 * priorities. The probe starts as the caller's frame, not necessarily the
 * already-updated copy in the pool. */
static int
enroll_edge (Egis0575EEnrollContext *context, int gallery_index, int probe_index,
             const Egis0575EFeatureSet *probe)
{
  Egis0575EFeatureSet *gallery = &context->frames[gallery_index];
  Egis0575EEnrollEdge *edge = &context->edges[gallery_index * context->count + probe_index];
  Egis0575EMatchPair *pairs = NULL;
  Egis0575EMatchResult match;

  if (engine_match (gallery, probe, &match, &pairs) < 0)
    return -1;
  if (match.votes < 2 || match.score < EGIS0575_E_ENROLL_SAME_SCORE)
    {
      free (pairs);
      return 0;
    }
  edge->priorities = malloc ((size_t) probe->count);
  if (!edge->priorities)
    {
      free (pairs);
      return -1;
    }
  for (int i = 0; i < probe->count; i++)
    edge->priorities[i] = probe->features[i].priority;
  for (int i = 0; i < match.votes; i++)
    {
      int8_t *priority = &gallery->features[pairs[i].gallery_index].priority;

      if (*priority < INT8_MAX)
        (*priority)++;
      priority = &edge->priorities[pairs[i].probe_index];
      if (*priority < INT8_MAX)
        (*priority)++;
    }
  edge->pairs = pairs;
  edge->match = match;
  context->graph[gallery_index * context->count + probe_index] =
    (uint8_t) (match.votes < 255 ? match.votes : 255);
  return 0;
}

static int
enroll_round16 (int64_t value)
{
  return (int) ((value + (value > 0) + 0x7fff) >> 16);
}

/* FUN_18000bd40 uses Q16 coefficients. The matcher's a1b0 uses Q10, so its
 * already-rounded coordinates cannot be substituted during final merging. */
static void
enroll_transform (Egis0575EFeatureSet *set, int rotation, int dx, int dy)
{
  int inverse = (360 - rotation + 360) % 360;
  int c = cos_q16[inverse], s = sin_q16[inverse];
  int ox = (enroll_round16 ((int64_t) abs (c) * set->width +
                            (int64_t) abs (s) * set->height) - set->width) / 2;
  int oy = (enroll_round16 ((int64_t) abs (c) * set->height +
                            (int64_t) abs (s) * set->width) - set->height) / 2;

  for (int i = 0; i < set->count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];

      if (rotation)
        {
          int x = feature->x - set->width / 2;
          int y = feature->y - set->height / 2;

          feature->x = enroll_round16 ((int64_t) x * c - (int64_t) y * s) +
                       ox + set->width / 2;
          feature->y = enroll_round16 ((int64_t) x * s + (int64_t) y * c) +
                       oy + set->height / 2;
          feature->angle = (feature->angle - rotation + 360) % 360;
        }
      feature->x -= dx;
      feature->y -= dy;
    }
}

/* FUN_18000c730: first row with the most neighbors in the requested state.
 * Votes are used as nonzero adjacency, not as weights in this selection. */
static int
enroll_root (const Egis0575EEnrollContext *context, int state)
{
  int best = -1, best_count = 0;

  for (int i = 0; i < context->count; i++)
    {
      int neighbors = 0;

      for (int j = 0; j < context->count; j++)
        neighbors += context->used[j] == state && context->graph[i * context->count + j] != 0;
      if (neighbors > best_count)
        {
          best = i;
          best_count = neighbors;
        }
    }
  return best_count >= 2 + (context->count > 5) ? best : -1;
}

/* The default c7e0 call has replacement mode 0 and cfg[0x17] == -1:
 * paired source records are dropped; unpaired records within squared distance
 * 9 of the accumulated group are also dropped. Paired priority replacement
 * writes to the original gallery record, not the copied output group. */
static int
enroll_merge (Egis0575EFeatureSet *target, Egis0575EFeatureSet *source,
              Egis0575EFeatureSet *gallery, const Egis0575EEnrollEdge *edge)
{
  int kept = 0;

  for (int i = 0; i < source->count; i++)
    {
      const Egis0575EFeature *feature = &source->features[i];
      Egis0575EFeature *paired = NULL;

      for (int p = 0; p < edge->match.votes; p++)
        if (edge->pairs[p].probe_index == i)
          {
            paired = &gallery->features[edge->pairs[p].gallery_index];
            break;
          }
      if (paired)
        {
          if (feature->priority > paired->priority ||
              (feature->priority == paired->priority && (uint32_t) feature->value > (uint32_t) paired->value))
            *paired = *feature;
        }
      else if (engine_near_record (target, feature, 9, NULL) < 0)
        source->features[kept++] = *feature;
    }
  if (kept > EGIS0575_E_ENROLL_MAX_FEATURES - target->count)
    kept = EGIS0575_E_ENROLL_MAX_FEATURES - target->count;
  if (kept)
    {
      int count = target->count + kept;
      Egis0575EFeature *features = malloc ((size_t) count * sizeof (*features));

      if (!features)
        return -1;
      memcpy (features, target->features, (size_t) target->count * sizeof (*features));
      memcpy (features + target->count, source->features, (size_t) kept * sizeof (*features));
      free (target->features);
      target->features = features;
      target->count = count;
    }
  return 0;
}

/* FUN_18000cab0, including ordered neighbors and clearing both directions of
 * each consumed column. The default graph normally finishes in its first star. */
static int
enroll_merge_group (Egis0575EEnrollContext *context, Egis0575EFeatureSet *target,
                    int root, int rotation, int dx, int dy, int depth)
{
  if (depth > context->count)
    return -1;
  for (int i = 0; i < context->count; i++)
    {
      Egis0575EEnrollEdge *edge = &context->edges[root * context->count + i];
      Egis0575EFeatureSet *source = &context->frames[i];

      if (context->used[i] || !context->graph[root * context->count + i])
        continue;
      enroll_transform (source, edge->match.rotation, edge->match.dx, edge->match.dy);
      for (int p = 0; p < source->count; p++)
        source->features[p].priority = edge->priorities[p];
      enroll_transform (source, rotation, dx, dy);
      if (enroll_merge (target, source, &context->frames[root], edge) < 0)
        return -1;
      context->used[i] = (uint8_t) (depth + 1);
      for (int j = 0; j < context->count; j++)
        {
          context->graph[j * context->count + i] = 0;
          context->graph[i * context->count + j] = 0;
        }
    }
  for (;;)
    {
      int next = enroll_root (context, depth + 1);
      Egis0575EEnrollEdge *edge;

      if (next < 0)
        break;
      edge = &context->edges[root * context->count + next];
      if (!edge->pairs ||
          enroll_merge_group (context, target, next, edge->match.rotation,
                               edge->match.dx, edge->match.dy, depth + 1) < 0)
        return -1;
    }
  return 0;
}

static int
enroll_valid_count (const Egis0575EFeatureSet *set)
{
  int count = 0;

  for (int i = 0; i < set->count; i++)
    count += set->features[i].angle >= 0;
  return count;
}

static int
enroll_payload_size (const Egis0575EFeatureSet *groups, int n)
{
  int size = 32;

  for (int i = 0; i < n; i++)
    {
      int count = enroll_valid_count (&groups[i]);

      if (count >= ENGINE_MATCH_MIN)
        size += 11 + count * 69;
    }
  return size;
}

/* FUN_18000c0f0: remove low-response records in priority order, scanning groups
 * backwards. The byte count is the inner 32-byte template plus feature groups,
 * before the separate local GVariant wrapper. */
static int
enroll_trim (Egis0575EFeatureSet *groups, int n)
{
  int size = enroll_payload_size (groups, n);

  for (int priority = 0; priority < 127 && size > EGIS0575_E_ENROLL_MAX_BYTES; priority++)
    {
      int threshold = 8192;

      for (int i = 0; i < n; i++)
        for (int p = 0; p < groups[i].count; p++)
          if (groups[i].features[p].angle >= 0 && groups[i].features[p].value < threshold)
            threshold = groups[i].features[p].value;
      while (size > EGIS0575_E_ENROLL_MAX_BYTES)
        {
          threshold += 10;
          if (threshold > 8190)
            break;
          for (int i = n - 1; i >= 0; i--)
            for (int p = 0; p < groups[i].count; p++)
              {
                Egis0575EFeature *feature = &groups[i].features[p];

                if (feature->angle >= 0 && feature->value < threshold && feature->priority <= priority)
                  {
                    feature->angle = -1;
                    size -= 69;
                    if (size <= EGIS0575_E_ENROLL_MAX_BYTES)
                      return 0;
                  }
              }
        }
    }
  return enroll_payload_size (groups, n) <= EGIS0575_E_ENROLL_MAX_BYTES ? 0 : -1;
}

int
egis0575_e_enroll_finalize_geometry (const Egis0575EFeatureSet *frames, int n_frames,
                                    Egis0575EGeometry geometry,
                                    Egis0575EFeatureSet **groups_out, int *n_groups_out)
{
  Egis0575EEnrollContext context = { .count = n_frames };
  Egis0575EFeatureSet *groups = NULL;
  int n_groups = 0, status = -1;
  int input_width, input_height, work_width, work_height;

  if (!groups_out || !n_groups_out)
    return -1;
  *groups_out = NULL;
  *n_groups_out = 0;
  if (!frames || n_frames < EGIS0575_E_ENROLL_MIN_SAMPLES ||
      n_frames > EGIS0575_E_ENROLL_MAX_SAMPLES ||
      engine_geometry (geometry, &input_width, &input_height, &work_width, &work_height) < 0)
    return -1;
  for (int i = 0; i < n_frames; i++)
    if (!engine_match_input_valid (&frames[i]) || frames[i].count < 1 ||
        frames[i].width != work_width || frames[i].height != work_height || frames[i].match_image.data)
      return -1;
  context.frames = calloc ((size_t) n_frames, sizeof (*context.frames));
  context.edges = calloc ((size_t) n_frames * n_frames, sizeof (*context.edges));
  context.graph = calloc ((size_t) n_frames * n_frames, 1);
  context.used = calloc ((size_t) n_frames, 1);
  groups = calloc ((size_t) n_frames, sizeof (*groups));
  if (!context.frames || !context.edges || !context.graph || !context.used || !groups)
    goto done;
  for (int i = 0; i < n_frames; i++)
    {
      if (enroll_set_copy (&context.frames[i], &frames[i]) < 0)
        goto done;
      for (int j = 0; j < i; j++)
        if (enroll_edge (&context, j, i, &frames[i]) < 0 ||
            enroll_edge (&context, i, j, &context.frames[j]) < 0)
          goto done;
    }
  for (;;)
    {
      int root = enroll_root (&context, 0);
      int original_count;

      if (root < 0)
        break;
      if (enroll_set_copy (&groups[n_groups], &context.frames[root]) < 0)
        goto done;
      original_count = groups[n_groups].count;
      context.used[root] = 1;
      if (enroll_merge_group (&context, &groups[n_groups], root, 0, 0, 0, 1) < 0)
        goto done;
      n_groups++;
      if (groups[n_groups - 1].count <= original_count)
        break;
    }
  for (int i = 0; i < n_frames; i++)
    if (!context.used[i])
      {
        if (enroll_set_copy (&groups[n_groups], &context.frames[i]) < 0)
          goto done;
        n_groups++;
      }
  for (int i = 0; i < n_groups; i++)
    for (int p = 0; p < groups[i].count; p++)
      groups[i].features[p].priority = (int8_t) ((uint8_t) groups[i].features[p].priority << 2);
  if (enroll_trim (groups, n_groups) < 0)
    goto done;
  {
    int kept_groups = 0;

    for (int i = 0; i < n_groups; i++)
      {
        int kept = 0;

        for (int p = 0; p < groups[i].count; p++)
          if (groups[i].features[p].angle >= 0)
            groups[i].features[kept++] = groups[i].features[p];
        groups[i].count = kept;
        if (kept < ENGINE_MATCH_MIN)
          enroll_set_clear (&groups[i]);
        else
          {
            if (kept_groups != i)
              {
                groups[kept_groups] = groups[i];
                memset (&groups[i], 0, sizeof groups[i]);
              }
            kept_groups++;
          }
      }
    n_groups = kept_groups;
  }
  if (!n_groups)
    goto done;
  *groups_out = groups;
  *n_groups_out = n_groups;
  groups = NULL;
  status = 0;

done:
  for (int i = 0; i < n_frames; i++)
    {
      if (context.frames)
        enroll_set_clear (&context.frames[i]);
      if (groups)
        enroll_set_clear (&groups[i]);
    }
  if (context.edges)
    for (int i = 0; i < n_frames * n_frames; i++)
      {
        free (context.edges[i].pairs);
        free (context.edges[i].priorities);
      }
  free (groups);
  free (context.frames);
  free (context.edges);
  free (context.graph);
  free (context.used);
  return status;
}

int
egis0575_e_enroll_finalize (const Egis0575EFeatureSet *frames, int n_frames,
                           Egis0575EFeatureSet **groups_out, int *n_groups_out)
{
  return egis0575_e_enroll_finalize_geometry (frames, n_frames, EGIS0575_E_GEOMETRY_LOCAL,
                                             groups_out, n_groups_out);
}
