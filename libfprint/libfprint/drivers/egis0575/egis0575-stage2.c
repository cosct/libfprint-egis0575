/*
 * EH575 raw-frame statistics and NBIS Stage-2 snapshot quality pipeline.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define FP_COMPONENT "egis0575"

#include <math.h>
#include <string.h>
#include <nbis.h>

#include "egis0575-stage2.h"
#include "egis0575-template.h"

/* Shared by the driver and the optional NBIS-enabled v7 replay. */
FpImage *
egis0575_background_snapshot (const guint8 *pixels, const guint8 *background,
                              guint active_width, guint padded_width)
{
  FpImage *img;

  if (!pixels || !active_width || active_width > EGIS0575_SENSOR_STRIDE_X ||
      padded_width < active_width || padded_width > EGIS0575_SENSOR_STRIDE_X + 3)
    return NULL;

  img = fp_image_new (padded_width, EGIS0575_SENSOR_STRIDE_Y);
  img->flags = FPI_IMAGE_COLORS_INVERTED;
  /* Keep ppmm at fp_image_new's 0: the NBIS gate was calibrated at ppmm=0.
   * CAPTURE clients cannot infer physical dimensions from this image. */
  for (guint y = 0; y < EGIS0575_SENSOR_STRIDE_Y; y++)
    {
      guint8 *row = img->data + y * padded_width;

      for (guint x = 0; x < active_width; x++)
        {
          guint i = y * EGIS0575_SENSOR_STRIDE_X + x;

          /* SF314-43 presses can fall on either side of the idle baseline. */
          row[x] = background ? CLAMP (128 + (gint) pixels[i] - background[i], 0, 255) : pixels[i];
        }
      for (guint x = active_width; x < padded_width; x++)
        row[x] = row[active_width - 1];
    }
  return img;
}

gsize
egis0575_count_finger_pixels_raw (FpiUsbTransfer *transfer)
{
  gsize count = 0;

  for (gsize i = 0; i < transfer->actual_length; i++)
    {
      guint8 val = transfer->buffer[i];
      if (val > 15 && val < 150)
        count++;
    }

  return count;
}

gsize
egis0575_count_nonzero_bytes (FpiUsbTransfer *transfer)
{
  gsize nonzero = 0;

  for (size_t i = 0; i < transfer->actual_length; i++)
    if (transfer->buffer[i] != 0)
      nonzero++;

  return nonzero;
}

/* A frame whose every byte is identical (all-0x00 cold, all-0xFF broken
 * imaging) carries no structure. Healthy idle frames have a narrow but
 * non-zero spread, so uniformity is a clean "imaging is broken" signal. */
gboolean
egis0575_frame_is_uniform (FpiUsbTransfer *transfer)
{
  if (transfer->actual_length == 0)
    return TRUE;

  for (size_t i = 1; i < transfer->actual_length; i++)
    if (transfer->buffer[i] != transfer->buffer[0])
      return FALSE;

  return TRUE;
}

/* Population standard deviation for the empirical background heuristic;
 * low spread alone does not prove absence of a finger. */
double
egis0575_frame_pixel_std (FpiUsbTransfer *transfer)
{
  double sum = 0.0, sq = 0.0;
  gsize n = transfer->actual_length;

  if (n == 0)
    return 0.0;

  for (gsize i = 0; i < n; i++)
    {
      double v = transfer->buffer[i];
      sum += v;
      sq += v * v;
    }

  return sqrt (fmax (sq / n - (sum / n) * (sum / n), 0.0));
}

/* Normalize the processed image into the polarity NBIS expects before applying
 * the Stage-2 quality gate. */
void
egis0575_normalize_snapshot_image_for_stage2 (FpImage *img)
{
  if (!(img->flags & FPI_IMAGE_COLORS_INVERTED))
    return;

  for (gsize i = 0; i < (gsize) img->width * img->height; i++)
    img->data[i] = 0xff - img->data[i];

  img->flags &= ~FPI_IMAGE_COLORS_INVERTED;
}

guint
egis0575_histogram_percentile_value (const guint histogram[256],
                                     guint       total,
                                     guint       pct)
{
  guint target;
  guint cumulative = 0;

  if (total == 0)
    return 0;

  target = (guint) (((guint64) (total - 1) * pct) / 100);

  for (guint i = 0; i < 256; i++)
    {
      cumulative += histogram[i];
      if (cumulative > target)
        return i;
    }

  return 255;
}

/* Map the 5th..99th percentile range of the final normalized snapshot into
 * 20..245 and return the post-stretch ridge count using the same histogram. */
guint
egis0575_enhance_snapshot_image_stretch5 (FpImage *img,
                                          guint   *out_p5,
                                          guint   *out_p99)
{
  guint histogram[256] = { 0 };
  guint8 lut[256];
  guint total = img->width * img->height;
  guint ridge = 0;
  guint lo, hi;
  guint in_range;
  guint out_range = EGIS0575_ENHANCE_STRETCH_OUT_HI - EGIS0575_ENHANCE_STRETCH_OUT_LO;

  if (total == 0)
    return 0;

  for (gsize i = 0; i < (gsize) total; i++)
    histogram[img->data[i]]++;

  lo = egis0575_histogram_percentile_value (histogram, total, EGIS0575_ENHANCE_STRETCH_LO_PCT);
  hi = egis0575_histogram_percentile_value (histogram, total, EGIS0575_ENHANCE_STRETCH_HI_PCT);

  if (out_p5)
    *out_p5 = lo;
  if (out_p99)
    *out_p99 = hi;

  if (hi <= lo || g_strcmp0 (g_getenv ("EGIS0575_DISABLE_STRETCH"), "1") == 0)
    {
      if (hi <= lo)
        fp_dbg ("Skipping stretch5 enhancement due to flat histogram (lo=%u hi=%u)", lo, hi);
      else
        fp_dbg ("Skipping stretch5 enhancement because EGIS0575_DISABLE_STRETCH=1");
      for (guint v = 0; v < EGIS0575_STAGE2_RIDGE_PIXEL_THRESHOLD; v++)
        ridge += histogram[v];
      return ridge;
    }

  in_range = hi - lo;
  for (guint v = 0; v < G_N_ELEMENTS (lut); v++)
    {
      guint offset = CLAMP (v, lo, hi) - lo;

      lut[v] = EGIS0575_ENHANCE_STRETCH_OUT_LO +
               (offset * out_range + in_range / 2) / in_range;
      if (lut[v] < EGIS0575_STAGE2_RIDGE_PIXEL_THRESHOLD)
        ridge += histogram[v];
    }
  for (guint i = 0; i < total; i++)
    img->data[i] = lut[img->data[i]];

  fp_dbg ("Applied stretch5 enhancement: p%u=%u p%u=%u -> %u..%u",
          EGIS0575_ENHANCE_STRETCH_LO_PCT,
          lo,
          EGIS0575_ENHANCE_STRETCH_HI_PCT,
          hi,
          EGIS0575_ENHANCE_STRETCH_OUT_LO,
          EGIS0575_ENHANCE_STRETCH_OUT_HI);
  return ridge;
}

typedef struct
{
  guint8 lo, mid, hi;
} MedianTriple;

static inline MedianTriple
sort_three (guint8 a, guint8 b, guint8 c)
{
  guint8 lo = MIN (a, b), hi = MAX (a, b);
  guint8 mid = MIN (hi, c);

  return (MedianTriple) { MIN (lo, mid), MAX (lo, mid), MAX (hi, c) };
}

static inline guint8
median9 (const guint8 *top, const guint8 *center, const guint8 *bottom)
{
  MedianTriple a = sort_three (top[-1], top[0], top[1]);
  MedianTriple b = sort_three (center[-1], center[0], center[1]);
  MedianTriple c = sort_three (bottom[-1], bottom[0], bottom[1]);
  guint8 lo = MAX (a.lo, MAX (b.lo, c.lo));
  guint8 mid = sort_three (a.mid, b.mid, c.mid).mid;
  guint8 hi = MIN (a.hi, MIN (b.hi, c.hi));

  return sort_three (lo, mid, hi).mid;
}

/* In-place 3x3 median denoise on interior pixels using two rolling row copies. */
void
egis0575_denoise_snapshot_median3x3 (FpImage *img)
{
  guint w = img->width;
  guint h = img->height;
  guint8 rows[2][((EGIS0575_SENSOR_STRIDE_X + 3) / 4 * 4) * EGIS0575_RESIZE];

  if (w < 3 || h < 3)
    return;

  g_return_if_fail (w <= sizeof rows[0]);
  memcpy (rows[0], img->data, w);
  for (guint y = 1; y + 1 < h; y++)
    {
      const guint8 *top = rows[(y - 1) % 2];
      guint8 *center = rows[y % 2];
      guint8 *out = img->data + y * w;
      const guint8 *bottom = out + w;

      memcpy (center, out, w);
      for (guint x = 1; x + 1 < w; x++)
        out[x] = median9 (top + x, center + x, bottom + x);
    }
  egis0575_secure_wipe (rows, sizeof rows);
}

guint
egis0575_stage2_grain_pct_x1000 (FpImage *img)
{
  guint w = img->width, h = img->height;
  guint64 noisy_pixels = 0;
  guint64 interior_pixels;

  if (w < 3 || h < 3)
    return G_MAXUINT;

  interior_pixels = (guint64) (w - 2) * (h - 2);
  for (guint y = 1; y + 1 < h; y++)
    {
      const guint8 *row = img->data + y * w;

      for (guint x = 1; x + 1 < w; x++)
        {
          const guint8 *center = row + x;
          guint8 med = median9 (center - w, center, center + w);

          if (ABS ((gint) *center - med) > EGIS0575_STAGE2_GRAIN_DIFF_THRESHOLD)
            noisy_pixels++;
        }
    }

  return (guint) ((noisy_pixels * 100000ULL) / interior_pixels);
}

gboolean
egis0575_stage2_minutiae_count (FpImage *img, guint *out_minutiae)
{
  MINUTIAE *minutiae = NULL;
  g_autofree int *quality_map = NULL;
  g_autofree int *direction_map = NULL;
  g_autofree int *low_contrast_map = NULL;
  g_autofree int *low_flow_map = NULL;
  g_autofree int *high_curve_map = NULL;
  g_autofree unsigned char *binarized = NULL;
  g_autofree LFSPARMS *lfsparms = NULL;
  int map_w = 0, map_h = 0;
  int bw = 0, bh = 0, bd = 0;
  int r;

  lfsparms = g_memdup2 (&g_lfsparms_V2, sizeof (LFSPARMS));
  lfsparms->remove_perimeter_pts = (img->flags & FPI_IMAGE_PARTIAL) ? TRUE : FALSE;

  r = get_minutiae (&minutiae,
                    &quality_map,
                    &direction_map,
                    &low_contrast_map,
                    &low_flow_map,
                    &high_curve_map,
                    &map_w,
                    &map_h,
                    &binarized,
                    &bw,
                    &bh,
                    &bd,
                    img->data,
                    img->width,
                    img->height,
                    8,
                    img->ppmm,
                    lfsparms);
  if (r)
    {
      fp_warn ("Stage-2 minutiae scan failed, code %d", r);
      if (minutiae)
        free_minutiae (minutiae);
      return FALSE;
    }

  *out_minutiae = minutiae ? minutiae->num : 0;
  if (minutiae)
    free_minutiae (minutiae);

  return TRUE;
}

gboolean
egis0575_stage2_snapshot_quality_ok (FpImage *img,
                                     guint   *out_grain_pct_x1000,
                                     guint   *out_ridge_pixels,
                                     guint   *out_minutiae,
                                     guint   *out_stretch_p5,
                                     guint   *out_stretch_p99)
{
  guint grain_pct_x1000;
  guint ridge_pixels;
  guint minutiae = 0;
  guint stretch_p5 = 0;
  guint stretch_p99 = 0;

  egis0575_normalize_snapshot_image_for_stage2 (img);
  egis0575_denoise_snapshot_median3x3 (img);
  ridge_pixels = egis0575_enhance_snapshot_image_stretch5 (img, &stretch_p5, &stretch_p99);
  grain_pct_x1000 = egis0575_stage2_grain_pct_x1000 (img);

  if (!egis0575_stage2_minutiae_count (img, &minutiae))
    {
      if (out_grain_pct_x1000)
        *out_grain_pct_x1000 = grain_pct_x1000;
      if (out_ridge_pixels)
        *out_ridge_pixels = ridge_pixels;
      if (out_minutiae)
        *out_minutiae = 0;
      if (out_stretch_p5)
        *out_stretch_p5 = stretch_p5;
      if (out_stretch_p99)
        *out_stretch_p99 = stretch_p99;
      return FALSE;
    }

  if (out_grain_pct_x1000)
    *out_grain_pct_x1000 = grain_pct_x1000;
  if (out_ridge_pixels)
    *out_ridge_pixels = ridge_pixels;
  if (out_minutiae)
    *out_minutiae = minutiae;
  if (out_stretch_p5)
    *out_stretch_p5 = stretch_p5;
  if (out_stretch_p99)
    *out_stretch_p99 = stretch_p99;

  return grain_pct_x1000 < EGIS0575_STAGE2_GRAIN_PCT_X1000 &&
         minutiae > EGIS0575_STAGE2_MIN_MINUTIAE &&
         minutiae < EGIS0575_STAGE2_MAX_MINUTIAE &&
         ridge_pixels > EGIS0575_STAGE2_MIN_RIDGE_PIXELS;
}

void
egis0575_image_basic_stats (FpImage *img,
                            guint   *out_min,
                            guint   *out_max,
                            guint   *out_mean)
{
  gsize n = (gsize) img->width * img->height;
  guint min = 255;
  guint max = 0;
  guint64 sum = 0;

  for (gsize i = 0; i < n; i++)
    {
      guint v = img->data[i];
      min = MIN (min, v);
      max = MAX (max, v);
      sum += v;
    }

  if (out_min)
    *out_min = min;
  if (out_max)
    *out_max = max;
  if (out_mean)
    *out_mean = n ? (guint) (sum / n) : 0;
}

void
egis0575_image_tone_stats (FpImage *img,
                           guint   *out_mean,
                           guint   *out_low_rail_x1000,
                           guint   *out_high_rail_x1000)
{
  gsize n = (gsize) img->width * img->height;
  guint64 sum = 0;
  gsize low = 0, high = 0;

  for (gsize i = 0; i < n; i++)
    {
      guint v = img->data[i];

      sum += v;
      low += v <= EGIS0575_ENHANCE_STRETCH_OUT_LO;
      high += v >= EGIS0575_ENHANCE_STRETCH_OUT_HI;
    }

  if (out_mean)
    *out_mean = n ? (guint) (sum / n) : 0;
  if (out_low_rail_x1000)
    *out_low_rail_x1000 = n ? (guint) (low * 1000ULL / n) : 0;
  if (out_high_rail_x1000)
    *out_high_rail_x1000 = n ? (guint) (high * 1000ULL / n) : 0;
}
