/*
 * Offline preprocessing regressions: deterministic mathematical inputs only.
 * No sensor frames, calibration blocks or user templates are used here.
 * DLL agreement applies to the explicitly identified pure stages, not WinBio.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <limits.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-preprocess.h"

static void
init_frames (Egis0575EImage frames[3], guint8 pixels[3][EGIS0575_P_PIXELS])
{
  for (int t = 0; t < 3; t++)
    {
      memset (pixels[t], 100, EGIS0575_P_PIXELS);
      frames[t] = (Egis0575EImage) { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels[t] };
    }
}

static void
test_mask_flat (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad = 123;

  init_frames (frames, pixels);
  memset (mask, 0x55, sizeof mask);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, 0);
  g_assert_cmpuint (bad, ==, 0);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, 0);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, NULL), ==, 0);
}

static void
test_mask_linear (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad;

  init_frames (frames, pixels);
  pixels[0][5] = pixels[1][102] = pixels[2][5355] = 133;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, 0);
  g_assert_cmpuint (bad, ==, 5);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, i == 5 || i == 6 || i == 102 || i == 103 || i == 5355);
  g_assert_cmpuint (pixels[0][5], ==, 133);
  g_assert_cmpuint (pixels[1][103], ==, 100);
}

static void
test_mask_threshold (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad;

  init_frames (frames, pixels);
  pixels[0][10] = 132;
  pixels[1][20] = 133;
  pixels[2][30] = 68;
  for (int i = 100; i < 132; i++)
    pixels[2][i] = 101;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, 0);
  g_assert_cmpuint (bad, ==, 2);
  g_assert_cmpuint (mask[10], ==, 0);
  g_assert_cmpuint (mask[20], ==, 1);
  g_assert_cmpuint (mask[21], ==, 1);
  g_assert_cmpuint (mask[30], ==, 0);

  pixels[2][30] = 67;
  pixels[2][132] = 101;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, 0);
  g_assert_cmpuint (bad, ==, 4);
  g_assert_cmpuint (mask[30], ==, 1);
  g_assert_cmpuint (mask[31], ==, 1);
}

static void
test_mask_reject_center (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad;

  init_frames (frames, pixels);
  pixels[0][EGIS0575_P_BAD_CENTER - 1] = 133;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==,
                   EGIS0575_P_REJECT_MASK);
  g_assert_cmpuint (mask[EGIS0575_P_BAD_CENTER], ==, 1);
  g_assert_cmpuint (bad, ==, 2);
}

static void
test_mask_count_boundary (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad;

  init_frames (frames, pixels);
  for (int i = 0; i < 1250; i++)
    pixels[0][2 * i] = 200;
  for (int i = 0; i < 89; i++)
    pixels[0][3000 + 2 * i] = 200;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, 0);
  g_assert_cmpuint (bad, ==, 2678);
  g_assert_cmpuint (mask[EGIS0575_P_BAD_CENTER], ==, 0);

  pixels[0][5355] = 200;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==,
                   EGIS0575_P_REJECT_MASK);
  g_assert_cmpuint (bad, ==, 2679);
  g_assert_cmpuint (mask[5355], ==, 1);
}

static void
test_mask_all_bad (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad;

  init_frames (frames, pixels);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    pixels[0][i] = i % 2 ? 255 : 0;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==,
                   EGIS0575_P_REJECT_MASK);
  g_assert_cmpuint (bad, ==, EGIS0575_P_PIXELS);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, 1);
}

static void
test_mask_arguments (void)
{
  guint8 pixels[3][EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  guint32 bad = 123;

  init_frames (frames, pixels);
  memset (mask, 0x55, sizeof mask);
  g_assert_cmpint (egis0575_p_build_bad_mask (NULL, mask, sizeof mask, &bad), ==, -1);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, NULL, sizeof mask, &bad), ==, -1);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask - 1, &bad), ==, -1);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask + 1, &bad), ==, -1);
  frames[2].width--;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, -1);
  frames[2].width++;
  frames[2].data = NULL;
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, mask, sizeof mask, &bad), ==, -1);
  g_assert_cmpuint (bad, ==, 123);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, 0x55);
}

static void
test_statistics (gconstpointer data)
{
  gboolean subtract = GPOINTER_TO_INT (data) != 0;
  guint8 pixels[EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS] = { 0 };
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };
  Egis0575PStatistics stats;
  int status;

  memset (pixels, 10, sizeof pixels);
  pixels[0] = 6;
  pixels[1] = 200;
  pixels[2] = 20;
  mask[1] = 1;
  mask[2] = 2;
  status = subtract ? egis0575_p_subtract_minimum (&image, mask, sizeof mask, 40, &stats) :
                     egis0575_p_statistics (&image, mask, sizeof mask, 40, &stats);
  g_assert_cmpint (status, ==, 0);
  g_assert_cmpuint (stats.minimum, ==, 6);
  g_assert_cmpuint (stats.maximum, ==, 20);
  g_assert_cmpuint (stats.mean, ==, 10);
  g_assert_cmpuint (stats.valid_pixels, ==, EGIS0575_P_PIXELS - 1);
  g_assert_cmpuint (pixels[0], ==, subtract ? 0 : 6);
  g_assert_cmpuint (pixels[1], ==, subtract ? 35 : 41);
  g_assert_cmpuint (pixels[2], ==, subtract ? 14 : 20);
  g_assert_cmpuint (pixels[3], ==, subtract ? 4 : 10);
  g_assert_cmpuint (mask[1], ==, 1);
  g_assert_cmpuint (mask[2], ==, 2);
}

static void
test_statistics_wrap (void)
{
  guint8 pixels[EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS] = { 0 };
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };
  Egis0575PStatistics stats;

  memset (pixels, 10, sizeof pixels);
  mask[0] = 1;
  g_assert_cmpint (egis0575_p_subtract_minimum (&image, mask, sizeof mask, 255, &stats), ==, 0);
  g_assert_cmpuint (stats.minimum, ==, 10);
  g_assert_cmpuint (pixels[0], ==, 246);
  g_assert_cmpuint (pixels[1], ==, 0);
}

static void
test_statistics_all_bad (void)
{
  guint8 pixels[EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };
  Egis0575PStatistics stats, before;

  memset (pixels, 77, sizeof pixels);
  memset (mask, 1, sizeof mask);
  memset (&stats, 0x55, sizeof stats);
  memcpy (&before, &stats, sizeof before);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask, 30, &stats), ==,
                   EGIS0575_P_ERROR_STATISTICS);
  g_assert_cmpint (egis0575_p_subtract_minimum (&image, mask, sizeof mask, 255, &stats), ==,
                   EGIS0575_P_ERROR_STATISTICS);
  g_assert_cmpmem (&stats, sizeof stats, &before, sizeof before);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (pixels[i], ==, 77);
}

/* Independent wide-integer reference, avoiding signed-overflow conversions. */
static gint32
reference_i32 (gint64 value)
{
  value %= G_GINT64_CONSTANT (4294967296);
  if (value < 0)
    value += G_GINT64_CONSTANT (4294967296);
  if (value >= G_GINT64_CONSTANT (2147483648))
    value -= G_GINT64_CONSTANT (4294967296);
  return value;
}

static void
test_offset (gconstpointer data)
{
  gint32 offset = *(const gint32 *) data;
  guint8 pixels[] = { 0, 1, 84, 127, 128, 254, 255 };
  guint8 original[sizeof pixels];
  Egis0575EImage image = { sizeof pixels, 1, pixels };

  memcpy (original, pixels, sizeof pixels);
  g_assert_cmpint (egis0575_p_add_offset (&image, offset), ==, 0);
  for (guint i = 0; i < sizeof pixels; i++)
    {
      gint32 value = reference_i32 ((gint64) original[i] + offset);

      g_assert_cmpuint (pixels[i], ==, CLAMP (value, 0, 255));
    }
}

static void
test_gain_pixels (gconstpointer data)
{
  gint32 gain = *(const gint32 *) data;
  guint8 pixels[] = { 0, 1, 84, 127, 128, 254, 255 };
  guint8 original[sizeof pixels];
  Egis0575EImage image = { sizeof pixels, 1, pixels };

  memcpy (original, pixels, sizeof pixels);
  g_assert_cmpint (egis0575_p_contrast_gain (&image, gain), ==, 0);
  for (guint i = 0; i < sizeof pixels; i++)
    {
      gint32 value = reference_i32 ((gint64) gain * (255 - original[i]) + 8) / 16;

      g_assert_cmpuint (pixels[i], ==, 255 - CLAMP (value, 0, 255));
    }
}

static void
test_otsu (gconstpointer data)
{
  int kind = GPOINTER_TO_INT (data);
  static const guint8 bands[] = { 0, 64, 128, 239, 240, 255 };
  /* Four equally populated eligible bands peak at 128, not at 64. */
  static const guint8 expected[] = { 0, 0, 0, 40, 30, 128, 0, 0 };
  guint8 pixels[EGIS0575_P_PIXELS], threshold = 255;
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };

  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    switch (kind)
      {
      case 0: pixels[i] = 0; break;
      case 1: pixels[i] = 128; break;
      case 2: pixels[i] = 255; break;
      case 3: pixels[i] = i % 2 ? 40 : 180; break;
      case 4: pixels[i] = i % 2 ? 30 : 220; break;
      case 5: pixels[i] = bands[i % G_N_ELEMENTS (bands)]; break;
      case 6: pixels[i] = i % 2 ? 239 : 240; break;
      case 7: pixels[i] = i == 0 ? 255 : 128; break;
      default: g_assert_not_reached ();
      }
  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, 0);
  g_assert_cmpuint (threshold, ==, expected[kind]);
  guint8 repeated = 255;
  g_assert_cmpint (egis0575_p_otsu (&image, &repeated), ==, 0);
  g_assert_cmpuint (repeated, ==, threshold);
}

static void
test_otsu_tie (void)
{
  guint8 pixels[] = { 0, 100, 200 }, threshold = 255;
  Egis0575EImage image = { 3, 1, pixels };

  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, 0);
  g_assert_cmpuint (threshold, ==, 0);
}

static void
test_gain_target (gconstpointer data)
{
  gint32 target = *(const gint32 *) data, gain = -999;
  guint8 pixels[] = { 40, 180 }, output[sizeof pixels];
  Egis0575EImage image = { 2, 1, pixels }, contrasted = { 2, 1, output };
  gint32 expected = reference_i32 ((G_GINT64_CONSTANT (255) - target) * 16) / 215;

  g_assert_cmpint (egis0575_p_gain (&image, target, &gain), ==, 0);
  g_assert_cmpint (gain, ==, expected);
  memcpy (output, pixels, sizeof pixels);
  g_assert_cmpint (egis0575_p_contrast (&contrasted, target), ==, 0);
  g_assert_cmpint (egis0575_p_contrast_gain (&image, gain), ==, 0);
  g_assert_cmpmem (pixels, sizeof pixels, output, sizeof output);
}

static void
test_invert (gconstpointer data)
{
  gint32 flag = *(const gint32 *) data;
  guint8 pixels[EGIS0575_P_PIXELS];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };

  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    pixels[i] = i % 256;
  g_assert_cmpint (egis0575_p_invert (&image, flag), ==, 0);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (pixels[i], ==, flag ? 255 - MIN (255, 3 * (i % 256)) : 255 - i % 256);
}

static void
test_arguments (gconstpointer data)
{
  guint8 pixels[EGIS0575_P_PIXELS] = { 77 }, mask[EGIS0575_P_PIXELS] = { 0 };
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };
  Egis0575EImage *input = &image;
  Egis0575PStatistics stats;
  guint8 threshold = 123;
  gint32 gain = 456;

  switch (GPOINTER_TO_INT (data))
    {
    case 0: input = NULL; break;
    case 1: image.data = NULL; break;
    case 2: image.width = 0; break;
    case 3: image.width = -1; break;
    case 4: image.height = 0; break;
    case 5: image.height = -1; break;
    case 6: image.width = INT_MAX; image.height = 2; break;
    default: g_assert_not_reached ();
    }
  g_assert_cmpint (egis0575_p_add_offset (input, 100), ==, -1);
  g_assert_cmpint (egis0575_p_contrast_gain (input, 16), ==, -1);
  g_assert_cmpint (egis0575_p_otsu (input, &threshold), ==, -1);
  g_assert_cmpint (egis0575_p_gain (input, 140, &gain), ==, -1);
  g_assert_cmpint (egis0575_p_contrast (input, 140), ==, -1);
  g_assert_cmpint (egis0575_p_invert (input, 0), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (input, mask, sizeof mask, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_subtract_minimum (input, mask, sizeof mask, 40, &stats), ==, -1);
  g_assert_cmpuint (pixels[0], ==, 77);
  g_assert_cmpuint (threshold, ==, 123);
  g_assert_cmpint (gain, ==, 456);
}

static void
test_output_arguments (void)
{
  guint8 pixels[EGIS0575_P_PIXELS], mask[EGIS0575_P_PIXELS] = { 0 };
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };
  Egis0575PStatistics stats;

  memset (pixels, 77, sizeof pixels);
  g_assert_cmpint (egis0575_p_otsu (&image, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_gain (&image, 140, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, NULL, sizeof mask, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask - 1, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask + 1, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_subtract_minimum (&image, mask, sizeof mask, 40, NULL), ==, -1);
  image.width = 52;
  image.height = 103;
  g_assert_cmpint (egis0575_p_invert (&image, 0), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask, 40, &stats), ==, -1);
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    g_assert_cmpuint (pixels[i], ==, 77);
}

static void
test_aliases (void)
{
  union
  {
    Egis0575EImage descriptor;
    Egis0575PStatistics statistics;
    guint32 count;
    gint32 gain;
    guint8 bytes[EGIS0575_P_PIXELS];
  } storage;
  guint8 mask[EGIS0575_P_PIXELS] = { 0 }, original[EGIS0575_P_PIXELS];
  guint8 frames_pixels[3][EGIS0575_P_PIXELS];
  Egis0575EImage frames[3];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, storage.bytes };
  Egis0575PStatistics stats, stats_before;
  guint8 threshold = 99;
  gint32 gain = 123;
  guint32 bad = 456;

  memset (storage.bytes, 77, sizeof storage.bytes);
  memcpy (original, storage.bytes, sizeof original);
  memset (&stats, 0x55, sizeof stats);
  memcpy (&stats_before, &stats, sizeof stats_before);
  init_frames (frames, frames_pixels);

  g_assert_cmpint (egis0575_p_statistics (&image, storage.bytes, sizeof storage.bytes, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_subtract_minimum (&image, storage.bytes, sizeof storage.bytes, 40, &stats), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask, 40, &storage.statistics), ==, -1);
  g_assert_cmpint (egis0575_p_subtract_minimum (&image, mask, sizeof mask, 40, &storage.statistics), ==, -1);
  g_assert_cmpint (egis0575_p_otsu (&image, storage.bytes + 10), ==, -1);
  g_assert_cmpint (egis0575_p_gain (&image, 140, &storage.gain), ==, -1);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, frames_pixels[0], sizeof frames_pixels[0], &bad), ==, -1);
  g_assert_cmpint (egis0575_p_build_bad_mask (frames, storage.bytes, sizeof storage.bytes, &storage.count), ==, -1);

  image.data = (guint8 *) &image;
  g_assert_cmpint (egis0575_p_add_offset (&image, 10), ==, -1);
  g_assert_cmpint (egis0575_p_contrast_gain (&image, 16), ==, -1);
  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, -1);
  g_assert_cmpint (egis0575_p_gain (&image, 140, &gain), ==, -1);
  g_assert_cmpint (egis0575_p_contrast (&image, 140), ==, -1);
  g_assert_cmpint (egis0575_p_invert (&image, 0), ==, -1);
  g_assert_cmpint (egis0575_p_statistics (&image, mask, sizeof mask, 40, &stats), ==, -1);

  g_assert_cmpmem (storage.bytes, sizeof storage.bytes, original, sizeof original);
  g_assert_cmpmem (&stats, sizeof stats, &stats_before, sizeof stats_before);
  g_assert_cmpuint (threshold, ==, 99);
  g_assert_cmpint (gain, ==, 123);
  g_assert_cmpuint (bad, ==, 456);
}

/* Pure DLL machine-code goldens use this exact LCG, including its seed. */
static void
test_dll_noise (gconstpointer data)
{
  gboolean large = GPOINTER_TO_INT (data) != 0;
  guint8 pixels[176 * 88], original[sizeof pixels];
  Egis0575EImage image = { large ? 176 : 103, large ? 88 : 52, pixels };
  guint32 state = 0x0575c0de;
  gsize length = image.width * image.height;
  guint8 threshold;
  gint32 gain;
  g_autofree char *hash = NULL;

  for (gsize i = 0; i < length; i++)
    {
      state = 1664525u * state + 1013904223u;
      pixels[i] = state >> 24;
    }
  memcpy (original, pixels, length);
  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, 0);
  g_assert_cmpuint (threshold, ==, large ? 118 : 119);
  g_assert_cmpint (egis0575_p_gain (&image, 96, &gain), ==, 0);
  g_assert_cmpint (gain, ==, 18);
  g_assert_cmpmem (pixels, length, original, length);
  g_assert_cmpint (egis0575_p_contrast (&image, 96), ==, 0);
  hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, pixels, length);
  g_assert_cmpstr (hash, ==, large ?
                   "acadf56764202d9b7474f9fafa8189a51eed96188a4dd2a3f3c0d8df1487ba12" :
                   "0ac195b342c9470c044a47de23db1e59c9e4fd73bdf8d0618f5b521855d7dbbe");

  if (!large)
    {
      static const gint32 targets[] = { 0, 32, 96, 160, 255, INT32_MIN, INT32_MAX };
      static const gint32 expected[] = { 30, 26, 18, 11, 0, 30, 30 };

      memcpy (pixels, original, length);
      for (guint i = 0; i < G_N_ELEMENTS (targets); i++)
        {
          g_assert_cmpint (egis0575_p_gain (&image, targets[i], &gain), ==, 0);
          g_assert_cmpint (gain, ==, expected[i]);
        }
      g_assert_cmpint (egis0575_p_invert (&image, 0), ==, 0);
      g_clear_pointer (&hash, g_free);
      hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, pixels, length);
      g_assert_cmpstr (hash, ==, "dbeee181b21a52de307ea9b260ce7fae54ac35be8546920e6d979a9ce03b7a28");
      memcpy (pixels, original, length);
      g_assert_cmpint (egis0575_p_invert (&image, 1), ==, 0);
      g_clear_pointer (&hash, g_free);
      hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, pixels, length);
      g_assert_cmpstr (hash, ==, "1869f670764ba843c36b30ee4ead659fcdddcc55716b2baf435b915bf066819e");
    }
}

static void
test_dll_bands (void)
{
  static const guint8 bands[] = { 0, 64, 128, 239, 240, 255 };
  guint8 pixels[EGIS0575_P_PIXELS], threshold;
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, pixels };

  for (int y = 0; y < image.height; y++)
    for (int x = 0; x < image.width; x++)
      pixels[y * image.width + x] = bands[x % G_N_ELEMENTS (bands)];
  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, 0);
  g_assert_cmpuint (threshold, ==, 64);
}

static void
test_detect_grid_adjust (void)
{
  static const uint8_t fallback[EGIS0575_P_DETECT_GRID_BYTES] = {
    0x06, 0x60, 0x05, 0x05, 0x2F, 0x06,
  };
  uint8_t mask[EGIS0575_P_PIXELS];
  uint8_t grid[EGIS0575_P_DETECT_GRID_BYTES];
  uint32_t used_fallback = 99;

  /* Clean mask leaves the grid unchanged. */
  memset (mask, 0, sizeof mask);
  memcpy (grid, (uint8_t[]){ 6, 96, 6, 5, 47, 6 }, sizeof grid);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_OK);
  g_assert_cmpuint (used_fallback, ==, 0);
  g_assert_cmpmem (grid, sizeof grid, ((uint8_t[]){ 6, 96, 6, 5, 47, 6 }), sizeof grid);

  /* Single bad pixel at (6, 5) forces y shift +1 -> y=6..48. */
  mask[5 * EGIS0575_P_WIDTH + 6] = 1;
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_OK);
  g_assert_cmpuint (used_fallback, ==, 0);
  g_assert_cmpmem (grid, sizeof grid, ((uint8_t[]){ 6, 96, 6, 6, 48, 6 }), sizeof grid);

  /* Blocking y=5 and y=6 at x=6 forces alternating y shift -1 -> y=4..46. */
  mask[6 * EGIS0575_P_WIDTH + 6] = 1;
  memcpy (grid, (uint8_t[]){ 6, 96, 6, 5, 47, 6 }, sizeof grid);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_OK);
  g_assert_cmpuint (used_fallback, ==, 0);
  g_assert_cmpmem (grid, sizeof grid, ((uint8_t[]){ 6, 96, 6, 4, 46, 6 }), sizeof grid);

  /* Blocking all rows at x=6 forces outer x shift +1 -> x=7..97, y=5..47. */
  for (int y = 0; y < EGIS0575_P_HEIGHT; y++)
    mask[y * EGIS0575_P_WIDTH + 6] = 1;
  memcpy (grid, (uint8_t[]){ 6, 96, 6, 5, 47, 6 }, sizeof grid);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_OK);
  g_assert_cmpuint (used_fallback, ==, 0);
  g_assert_cmpmem (grid, sizeof grid, ((uint8_t[]){ 7, 97, 6, 5, 47, 6 }), sizeof grid);

  /* Zero x_step or y_step triggers DLL fallback {6, 96, 5, 5, 47, 6}. */
  memset (mask, 0, sizeof mask);
  memcpy (grid, (uint8_t[]){ 10, 80, 0, 5, 47, 6 }, sizeof grid);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_OK);
  g_assert_cmpuint (used_fallback, ==, 1);
  g_assert_cmpmem (grid, sizeof grid, fallback, sizeof fallback);

  /* All-bad mask exhausts search and writes fallback; used_fallback==NULL is allowed. */
  memset (mask, 1, sizeof mask);
  memcpy (grid, (uint8_t[]){ 6, 96, 6, 5, 47, 6 }, sizeof grid);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, NULL), ==, EGIS0575_P_OK);
  g_assert_cmpmem (grid, sizeof grid, fallback, sizeof fallback);

  /* Invalid arguments / overlap leave caller storage untouched. */
  memcpy (grid, (uint8_t[]){ 1, 2, 3, 4, 5, 6 }, sizeof grid);
  used_fallback = 77;
  g_assert_cmpint (egis0575_p_adjust_detect_grid (NULL, sizeof mask, grid, &used_fallback), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask - 1, grid, &used_fallback), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, NULL, &used_fallback), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, mask, &used_fallback), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_adjust_detect_grid (mask, sizeof mask, grid, (uint32_t *) grid), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpmem (grid, sizeof grid, ((uint8_t[]){ 1, 2, 3, 4, 5, 6 }), sizeof grid);
  g_assert_cmpuint (used_fallback, ==, 77);
}

int
main (int argc, char **argv)
{
  static const gint32 offsets[] = { 0, 1, -1, 300, -300, INT32_MIN, INT32_MAX };
  static const gint32 gains[] = { -16, 0, 1, 16, 32, INT32_MIN, INT32_MAX };
  static const gint32 targets[] = { 0, 32, 96, 140, 160, 255, INT32_MIN, INT32_MAX };
  static const gint32 flags[] = { 0, 1, -1, INT32_MIN };

  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/egis0575/preprocess/mask/flat", test_mask_flat);
  g_test_add_func ("/egis0575/preprocess/mask/linear", test_mask_linear);
  g_test_add_func ("/egis0575/preprocess/mask/threshold", test_mask_threshold);
  g_test_add_func ("/egis0575/preprocess/mask/reject-center", test_mask_reject_center);
  g_test_add_func ("/egis0575/preprocess/mask/count-boundary", test_mask_count_boundary);
  g_test_add_func ("/egis0575/preprocess/mask/all-bad", test_mask_all_bad);
  g_test_add_func ("/egis0575/preprocess/mask/arguments", test_mask_arguments);
  g_test_add_func ("/egis0575/preprocess/mask/detect-grid", test_detect_grid_adjust);
  g_test_add_data_func ("/egis0575/preprocess/statistics/fill", GINT_TO_POINTER (0), test_statistics);
  g_test_add_data_func ("/egis0575/preprocess/statistics/subtract", GINT_TO_POINTER (1), test_statistics);
  g_test_add_func ("/egis0575/preprocess/statistics/wrap", test_statistics_wrap);
  g_test_add_func ("/egis0575/preprocess/statistics/all-bad-safe", test_statistics_all_bad);
  g_test_add_func ("/egis0575/preprocess/otsu/tie", test_otsu_tie);
  g_test_add_func ("/egis0575/preprocess/arguments/outputs", test_output_arguments);
  g_test_add_func ("/egis0575/preprocess/arguments/aliases", test_aliases);
  g_test_add_data_func ("/egis0575/preprocess/dll/noise-103x52", GINT_TO_POINTER (0), test_dll_noise);
  g_test_add_data_func ("/egis0575/preprocess/dll/noise-176x88", GINT_TO_POINTER (1), test_dll_noise);
  g_test_add_func ("/egis0575/preprocess/dll/bands-row-reset", test_dll_bands);

  for (guint i = 0; i < G_N_ELEMENTS (offsets); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/offset/%d", offsets[i]);
      g_test_add_data_func (path, &offsets[i], test_offset);
    }
  for (guint i = 0; i < G_N_ELEMENTS (gains); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/gain-pixels/%d", gains[i]);
      g_test_add_data_func (path, &gains[i], test_gain_pixels);
    }
  for (guint i = 0; i < G_N_ELEMENTS (targets); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/gain-target/%d", targets[i]);
      g_test_add_data_func (path, &targets[i], test_gain_target);
    }
  for (guint i = 0; i < G_N_ELEMENTS (flags); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/invert/%d", flags[i]);
      g_test_add_data_func (path, &flags[i], test_invert);
    }
  for (int i = 0; i < 8; i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/otsu/fixture-%d", i);
      g_test_add_data_func (path, GINT_TO_POINTER (i), test_otsu);
    }
  for (int i = 0; i < 7; i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/arguments/image-%d", i);
      g_test_add_data_func (path, GINT_TO_POINTER (i), test_arguments);
    }
  return g_test_run ();
}
