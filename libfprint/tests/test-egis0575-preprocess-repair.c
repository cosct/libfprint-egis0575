/*
 * Bounded C mathematical fixtures for the offline Windows 3.7.2.1 repair
 * stages. These are not executed-DLL goldens or hardware interoperability tests.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <limits.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-preprocess.h"

#define W EGIS0575_P_WIDTH
#define H EGIS0575_P_HEIGHT
#define N EGIS0575_P_PIXELS
#define M EGIS0575_P_REPAIR_MASK_BYTES

/* Separate sentinels also catch writes by an otherwise successful call. */
typedef struct
{
  uint8_t before[8];
  uint8_t data[N];
  uint8_t after[8];
} PixelStorage;

typedef struct
{
  uint8_t before[8];
  uint8_t data[M];
  uint8_t after[8];
} MaskStorage;

typedef struct
{
  PixelStorage pixels;
  MaskStorage mask;
  Egis0575EImage image;
} Fixture;

static void
fixture_init (Fixture *fixture, uint8_t pixel, uint8_t mask)
{
  memset (fixture, 0, sizeof *fixture);
  memset (fixture->pixels.before, 0xa5, sizeof fixture->pixels.before);
  memset (fixture->pixels.after, 0x5a, sizeof fixture->pixels.after);
  memset (fixture->mask.before, 0xc3, sizeof fixture->mask.before);
  memset (fixture->mask.after, 0x3c, sizeof fixture->mask.after);
  memset (fixture->pixels.data, pixel, N);
  memset (fixture->mask.data, mask, M);
  fixture->image = (Egis0575EImage) { W, H, fixture->pixels.data };
}

static void
assert_sentinels (const Fixture *fixture)
{
  for (size_t i = 0; i < 8; i++)
    {
      g_assert_cmpuint (fixture->pixels.before[i], ==, 0xa5);
      g_assert_cmpuint (fixture->pixels.after[i], ==, 0x5a);
      g_assert_cmpuint (fixture->mask.before[i], ==, 0xc3);
      g_assert_cmpuint (fixture->mask.after[i], ==, 0x3c);
    }
}

static uint32_t
count_bad (const uint8_t *mask)
{
  uint32_t count = 0;

  for (int i = 0; i < N; i++)
    count += mask[i] & 1u;
  return count;
}

static void
horizontal_ramp (Fixture *fixture)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      fixture->pixels.data[y * W + x] = x;
}

/* A nonzero left column is deliberately outside the mask gate. Clearing the
 * three columns x..x+2 admits exactly this one Prewitt sample. x+2 may be W. */
static void
isolate_gradient (uint8_t *mask, int x, int y)
{
  for (int row = y - 1; row <= y + 1; row++)
    for (int column = x; column <= x + 2; column++)
      mask[row * W + column] = 0;
}

static void
test_direction_ramp (gconstpointer data)
{
  static const uint32_t expected[] = { 30, 60, 0, 90, 30, 78, 102, 42, 18 };
  int kind = GPOINTER_TO_INT (data);
  Fixture fixture;
  Fixture original;
  struct { uint32_t before, code, after; } output = { 111, 999, 222 };

  fixture_init (&fixture, 77, 0);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        int value = 77;

        switch (kind)
          {
          case 0: break;
          case 1: value = x; break;
          case 2: value = y; break;
          case 3: value = x + y; break;
          case 4: value = 128 + x - y; break;
          case 5: value = 2 * x + y; break;
          case 6: value = x + 2 * y; break;
          case 7: value = 50 + 2 * x - y; break;
          case 8: value = 110 - x + 2 * y; break;
          default: g_assert_not_reached ();
          }
        fixture.pixels.data[y * W + x] = (uint8_t) value;
      }
  memcpy (&original, &fixture, sizeof original);
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &output.code), ==, 0);
  g_assert_cmpuint (output.code, ==, expected[kind]);
  g_assert_cmpuint (output.before, ==, 111);
  g_assert_cmpuint (output.after, ==, 222);
  g_assert_cmpmem (&fixture, sizeof fixture, &original, sizeof original);
}

static void
test_direction_no_samples (gconstpointer data)
{
  uint8_t mask = GPOINTER_TO_UINT (data);
  Fixture fixture;
  uint32_t code = 999;

  fixture_init (&fixture, 77, mask);
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &code), ==, 0);
  g_assert_cmpuint (code, ==, EGIS0575_P_NO_DIRECTION);
  assert_sentinels (&fixture);
}

static void
test_direction_gate_wrap (void)
{
  Fixture fixture;
  uint32_t code = 999;

  fixture_init (&fixture, 0, 1);
  horizontal_ramp (&fixture);
  isolate_gradient (fixture.mask.data, 50, 25);
  fixture.mask.data[25 * W + 49] = 255;
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &code), ==, 0);
  g_assert_cmpuint (code, ==, 60);

  /* Two 0x80000000 contributions sum to zero modulo 2^32. */
  fixture.mask.data[24 * W + 52] = 128;
  fixture.mask.data[26 * W + 52] = 128;
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &code), ==, 0);
  g_assert_cmpuint (code, ==, 60);
  fixture.mask.data[26 * W + 52] = 127;
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &code), ==, 0);
  g_assert_cmpuint (code, ==, EGIS0575_P_NO_DIRECTION);
  assert_sentinels (&fixture);
}

static void
test_direction_negative_average (void)
{
  Fixture fixture;
  uint32_t code = 999;

  fixture_init (&fixture, 0, 1);
  isolate_gradient (fixture.mask.data, 48, 25);
  isolate_gradient (fixture.mask.data, 52, 25);
  fixture.pixels.data[24 * W + 48] = 1;
  fixture.pixels.data[25 * W + 49] = 2;
  /* Two samples: (gx,gy)=(2,-1),(0,0). The separate averages are
   * (4+1)/2=2, (1+1)/2=1, (-2+1)/2=0, not -1. delta=1,cross=0. */
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, &code), ==, 0);
  g_assert_cmpuint (code, ==, 60);
  assert_sentinels (&fixture);
}

static void
test_padding (gconstpointer data)
{
  uint8_t padding = GPOINTER_TO_UINT (data);
  Fixture fixture;
  uint32_t code = 999, remaining = 999;
  int32_t value = 999;

  fixture_init (&fixture, 0, 1);
  horizontal_ramp (&fixture);
  isolate_gradient (fixture.mask.data, W - 2, H - 2);
  fixture.mask.data[N] = padding;
  /* Only the bottom-right Prewitt sample is available, and its last gate
   * byte is exactly mask[N]. Nonzero padding therefore removes that sample. */
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, W - 1, H - 1, &code), ==, 0);
  g_assert_cmpuint (code, ==, padding ? 255 : 60);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, W - 1, H - 1, 0, &value), ==, 0);
  g_assert_cmpint (value, ==, W - 2);
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                            M, 0, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, 0);
  g_assert_cmpuint (fixture.mask.data[N], ==, padding);
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                            M, 2, &remaining), ==, 0);
  g_assert_cmpuint (fixture.mask.data[N], ==, padding);
  g_assert_cmpuint (remaining, ==, count_bad (fixture.mask.data));
  assert_sentinels (&fixture);
}

static void
set_neighborhood (Fixture *fixture, uint8_t mask)
{
  static const uint8_t values[8] = { 1, 4, 9, 16, 25, 36, 49, 64 };
  int index = 0;

  for (int dy = -1; dy <= 1; dy++)
    for (int dx = -1; dx <= 1; dx++)
      if (dx || dy)
        {
          fixture->pixels.data[(25 + dy) * W + 50 + dx] = values[index++];
          fixture->mask.data[(25 + dy) * W + 50 + dx] = mask;
        }
  fixture->pixels.data[25 * W + 50] = 255;
}

static void
test_interpolation_bins (gconstpointer data)
{
  static const int32_t expected[8] = { 20, 26, 32, 29, 26, 24, 22, 21 };
  uint32_t bin = GPOINTER_TO_UINT (data);
  Fixture fixture, original;
  struct { int32_t before, value, after; } output = { 111, 999, 222 };

  fixture_init (&fixture, 0, 1);
  set_neighborhood (&fixture, 0);
  memcpy (&original, &fixture, sizeof original);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, bin, &output.value), ==, 0);
  g_assert_cmpint (output.value, ==, expected[bin]);
  g_assert_cmpint (output.before, ==, 111);
  g_assert_cmpint (output.after, ==, 222);
  g_assert_cmpmem (&fixture, sizeof fixture, &original, sizeof original);
}

static void
test_interpolation_mask (gconstpointer data)
{
  uint8_t mask = GPOINTER_TO_UINT (data);
  Fixture fixture;
  int32_t value = 999;

  fixture_init (&fixture, 0, 1);
  set_neighborhood (&fixture, mask);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, 1, &value), ==, 0);
  g_assert_cmpint (value, ==, mask & 1u ? -1 : 26);
  assert_sentinels (&fixture);
}

static void
test_interpolation_top (gconstpointer data)
{
  static const int32_t expected[8] = { 60, 43, 10, 15, 20, 25, 30, 50 };
  uint32_t bin = GPOINTER_TO_UINT (data);
  Fixture fixture;
  int32_t value = 999;

  fixture_init (&fixture, 255, 0);
  fixture.pixels.data[49] = 10;
  fixture.pixels.data[51] = 20;
  fixture.pixels.data[W + 49] = 30;
  fixture.pixels.data[W + 50] = 40;
  fixture.pixels.data[W + 51] = 80;
  /* The missing top row consumes no weights. The valid middle row still
   * skips the center, so the five source slots use weights 0..4. */
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 0, bin, &value), ==, 0);
  g_assert_cmpint (value, ==, expected[bin]);
  assert_sentinels (&fixture);
}

static void
test_interpolation_left (gconstpointer data)
{
  static const int32_t expected[8] = { 40, 100, 160, 83, 45, 36, 20, 30 };
  uint32_t bin = GPOINTER_TO_UINT (data);
  Fixture fixture;
  int32_t value = 999;

  fixture_init (&fixture, 255, 0);
  fixture.pixels.data[24 * W] = 10;
  fixture.pixels.data[24 * W + 1] = 20;
  fixture.pixels.data[25 * W + 1] = 40;
  fixture.pixels.data[26 * W] = 80;
  fixture.pixels.data[26 * W + 1] = 160;
  /* Invalid columns, unlike invalid rows, do consume their weight slots. */
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 0, 25, bin, &value), ==, 0);
  g_assert_cmpint (value, ==, expected[bin]);
  assert_sentinels (&fixture);
}

static void
test_interpolation_last_column (void)
{
  Fixture fixture;
  int32_t value = 999;

  fixture_init (&fixture, 255, 1);
  fixture.mask.data[25 * W + W - 3] = 0;
  fixture.pixels.data[25 * W + W - 3] = 10;
  fixture.mask.data[25 * W + W - 1] = 0;
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, W - 2, 25, 0, &value), ==, 0);
  g_assert_cmpint (value, ==, 10);
  fixture.mask.data[24 * W + W - 1] = 0;
  fixture.mask.data[26 * W + W - 1] = 0;
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, W - 1, 25, 4, &value), ==, 0);
  g_assert_cmpint (value, ==, -1);
  assert_sentinels (&fixture);
}

static void
test_interpolation_zero_weights (void)
{
  Fixture fixture;
  int32_t value = 999;

  fixture_init (&fixture, 77, 1);
  fixture.mask.data[24 * W + 50] = 0;
  fixture.mask.data[26 * W + 50] = 0;
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, 0, &value), ==, 0);
  g_assert_cmpint (value, ==, EGIS0575_P_NO_PIXEL);
}

static void
test_repair_immediate (gconstpointer data)
{
  uint8_t bad = GPOINTER_TO_UINT (data);
  Fixture fixture, original;
  uint32_t remaining = 999;
  int first = 25 * W + 20, second = 26 * W + 20;

  fixture_init (&fixture, 0, 0);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      fixture.pixels.data[y * W + x] = (uint8_t) (6 * x + y);
  fixture.mask.data[first] = bad;
  fixture.mask.data[second] = bad;
  fixture.mask.data[0] = 2;
  fixture.mask.data[N - 1] = 254;
  fixture.mask.data[N] = 255;
  memcpy (&original, &fixture, sizeof original);
  /* Encoded direction 66 maps to bin 4, not a degree-derived bin. The first
   * pixel uses only its north source (144); the second immediately consumes
   * that repaired pixel with mask 2, averaging (144+147)/2 toward zero. */
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                            M, 1, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, 0);
  g_assert_cmpuint (fixture.pixels.data[first], ==, 144);
  g_assert_cmpuint (fixture.pixels.data[second], ==, 145);
  g_assert_cmpuint (fixture.mask.data[first], ==, 2);
  g_assert_cmpuint (fixture.mask.data[second], ==, 2);
  for (int i = 0; i < N; i++)
    if (i != first && i != second)
      {
        g_assert_cmpuint (fixture.pixels.data[i], ==, original.pixels.data[i]);
        g_assert_cmpuint (fixture.mask.data[i], ==, original.mask.data[i]);
      }
  g_assert_cmpuint (fixture.mask.data[N], ==, 255);
  assert_sentinels (&fixture);
}

static void
test_repair_rounds (gconstpointer data)
{
  int32_t rounds = GPOINTER_TO_INT (data);
  Fixture fixture, original;
  uint32_t remaining = 999;

  fixture_init (&fixture, 77, 255);
  fixture.mask.data[N] = 2;
  memcpy (&original, &fixture, sizeof original);
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                            M, rounds, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, rounds ? N : 0);
  g_assert_cmpmem (&fixture, sizeof fixture, &original, sizeof original);
}

static void
test_repair_second_round (void)
{
  Fixture once, twice;
  uint32_t left_once = 999, left_twice = 999;
  int first = 25 * W + 20, second = 26 * W + 20;

  fixture_init (&once, 0, 1);
  horizontal_ramp (&once);
  isolate_gradient (once.mask.data, 20, 32);
  once.mask.data[27 * W + 20] = 0;
  once.mask.data[N] = 0;
  twice = once;
  twice.image.data = twice.pixels.data;
  /* y=24 cannot see the isolated y=32 gradient. y=25 sees it but has no
   * vertical source until y=26 is repaired later in the first scan. */
  g_assert_cmpint (egis0575_p_repair_pixels (&once.image, once.mask.data,
                                            M, 1, &left_once), ==, 0);
  g_assert_cmpuint (once.mask.data[first], ==, 1);
  g_assert_cmpuint (once.mask.data[second], ==, 2);
  g_assert_cmpint (egis0575_p_repair_pixels (&twice.image, twice.mask.data,
                                            M, 2, &left_twice), ==, 0);
  g_assert_cmpuint (twice.mask.data[first], ==, 2);
  g_assert_cmpuint (twice.pixels.data[first], ==, 20);
  g_assert_cmpuint (left_twice, <, left_once);
  g_assert_cmpuint (left_once, ==, count_bad (once.mask.data));
  g_assert_cmpuint (left_twice, ==, count_bad (twice.mask.data));
  assert_sentinels (&once);
  assert_sentinels (&twice);
}

static void
test_calibrated_pairs (gconstpointer data)
{
  uint8_t padding = GPOINTER_TO_UINT (data);
  Fixture fixture, original;
  uint8_t calibration[N], snapshot[N];
  uint32_t remaining = 999;

  fixture_init (&fixture, 77, 0);
  memset (calibration, 2, sizeof calibration);
  calibration[10] = 1;
  calibration[20] = calibration[21] = 1;
  calibration[30] = calibration[31] = calibration[32] = 1;
  calibration[40] = 3;
  calibration[50] = 255;
  calibration[W - 1] = 1;
  calibration[N - 1] = 1;
  memcpy (snapshot, calibration, sizeof calibration);
  memcpy (&original, &fixture, sizeof original);
  /* Isolated 1 expands one successor; a pair skips its second 1; an odd run
   * of three expands its final successor. 3/255 do not expand. The row-end 1
   * crosses to the next row. The final 1 changes only the owned padding. */
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, calibration,
                                                N, padding, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, 13);
  g_assert_cmpmem (calibration, sizeof calibration, snapshot, sizeof snapshot);
  g_assert_cmpmem (&fixture, sizeof fixture, &original, sizeof original);
}

static void
test_calibrated_composition (gconstpointer data)
{
  uint8_t padding = GPOINTER_TO_UINT (data);
  Fixture wrapped, direct;
  uint8_t calibration[N], snapshot[N];
  uint32_t left_wrapped = 999, left_direct = 999;

  fixture_init (&wrapped, 0, 3);
  horizontal_ramp (&wrapped);
  isolate_gradient (wrapped.mask.data, W - 2, H - 2);
  wrapped.mask.data[(H - 3) * W + W - 3] = 0;
  /* No exact-1 input exists here, so the pair scan is the identity and cannot
   * override padding. This compares only the defined host composition. */
  memcpy (calibration, wrapped.mask.data, N);
  memcpy (snapshot, calibration, N);
  direct = wrapped;
  direct.image.data = direct.pixels.data;
  direct.mask.data[N] = padding;
  g_assert_cmpint (egis0575_p_repair_pixels (&direct.image, direct.mask.data,
                                            M, 2, &left_direct), ==, 0);
  g_assert_cmpint (egis0575_p_repair_calibrated (&wrapped.image, calibration,
                                                N, padding, &left_wrapped), ==, 0);
  g_assert_cmpuint (left_wrapped, ==, left_direct);
  g_assert_cmpmem (wrapped.pixels.data, N, direct.pixels.data, N);
  g_assert_cmpmem (calibration, N, snapshot, N);
  if (!padding)
    g_assert_cmpuint (left_wrapped, <, count_bad (calibration));
  else
    g_assert_cmpuint (left_wrapped, ==, count_bad (calibration));
  assert_sentinels (&wrapped);
  assert_sentinels (&direct);
}

static void
assert_invalid_images (Fixture *fixture, Egis0575EImage *image)
{
  uint32_t code = 111, remaining = 222;
  int32_t value = 333;
  Fixture snapshot;
  memcpy (&snapshot, fixture, sizeof snapshot);

  g_assert_cmpint (egis0575_p_repair_direction (image, fixture->mask.data,
                                               M, 50, 25, &code), ==, -1);
  g_assert_cmpint (egis0575_p_repair_interpolate (image, fixture->mask.data,
                                                 M, 50, 25, 0, &value), ==, -1);
  g_assert_cmpint (egis0575_p_repair_pixels (image, fixture->mask.data,
                                            M, 2, &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (image, fixture->mask.data,
                                                N, 2, &remaining), ==, -1);
  g_assert_cmpuint (code, ==, 111);
  g_assert_cmpuint (remaining, ==, 222);
  g_assert_cmpint (value, ==, 333);
  g_assert_cmpmem (fixture, sizeof *fixture, &snapshot, sizeof snapshot);
}

static void
test_invalid_image (gconstpointer data)
{
  int kind = GPOINTER_TO_INT (data);
  Fixture fixture;
  Egis0575EImage *image;

  fixture_init (&fixture, 77, 1);
  image = &fixture.image;
  switch (kind)
    {
    case 0: image = NULL; break;
    case 1: image->data = NULL; break;
    case 2: image->width = 0; break;
    case 3: image->height = 0; break;
    case 4: image->width = W - 1; break;
    case 5: image->height = H + 1; break;
    case 6: image->width = H; image->height = W; break;
    case 7: image->width = INT_MAX; image->height = INT_MAX; break;
    case 8: image->width = INT_MIN; image->height = INT_MIN; break;
    default: g_assert_not_reached ();
    }
  assert_invalid_images (&fixture, image);
}

static void
test_invalid_arguments (void)
{
  static const size_t lengths[] = { 0, N - 1, N, M + 1, SIZE_MAX };
  static const int32_t x_coordinates[] = { -1, W, INT32_MIN, INT32_MAX };
  static const int32_t y_coordinates[] = { -1, H, W, INT32_MIN, INT32_MAX };
  static const int32_t rounds[] = { -1, 3, INT32_MIN, INT32_MAX };
  Fixture fixture, snapshot;
  uint32_t code = 111, remaining = 222;
  int32_t value = 333;

  fixture_init (&fixture, 77, 1);
  memcpy (&snapshot, &fixture, sizeof snapshot);
  for (size_t i = 0; i < G_N_ELEMENTS (lengths); i++)
    {
      g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                                   lengths[i], 50, 25, &code), ==, -1);
      g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                     lengths[i], 50, 25, 0, &value), ==, -1);
      g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                                lengths[i], 2, &remaining), ==, -1);
    }
  for (size_t i = 0; i < G_N_ELEMENTS (x_coordinates); i++)
    {
      g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                                   M, x_coordinates[i], 25, &code), ==, -1);
      g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                     M, x_coordinates[i], 25, 0, &value), ==, -1);
    }
  for (size_t i = 0; i < G_N_ELEMENTS (y_coordinates); i++)
    {
      g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                                   M, 50, y_coordinates[i], &code), ==, -1);
      g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                     M, 50, y_coordinates[i], 0, &value), ==, -1);
    }
  for (size_t i = 0; i < G_N_ELEMENTS (rounds); i++)
    g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                              M, rounds[i], &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, 8, &value), ==, -1);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, UINT32_MAX, &value), ==, -1);
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, NULL,
                                               M, 50, 25, &code), ==, -1);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, NULL,
                                                 M, 50, 25, 0, &value), ==, -1);
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, NULL,
                                            M, 2, &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, NULL,
                                                N, 0, &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                               M, 50, 25, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                 M, 50, 25, 0, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                            M, 2, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, fixture.mask.data,
                                                N, 0, NULL), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, fixture.mask.data,
                                                M, 0, &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, fixture.mask.data,
                                                N - 1, 0, &remaining), ==, -1);
  g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, fixture.mask.data,
                                                SIZE_MAX, 0, &remaining), ==, -1);
  g_assert_cmpuint (code, ==, 111);
  g_assert_cmpuint (remaining, ==, 222);
  g_assert_cmpint (value, ==, 333);
  g_assert_cmpmem (&fixture, sizeof fixture, &snapshot, sizeof snapshot);
}

static void
test_aliases (void)
{
  Fixture fixture, snapshot;
  void *outputs[6];
  uint8_t *masks[4];
  uint32_t code = 111, remaining = 222;
  int32_t value = 333;

  fixture_init (&fixture, 77, 1);
  memcpy (&snapshot, &fixture, sizeof snapshot);
  outputs[0] = fixture.pixels.data;
  outputs[1] = fixture.pixels.data + N - 4;
  outputs[2] = fixture.mask.data;
  outputs[3] = fixture.mask.data + N;
  outputs[4] = &fixture.image.width;
  outputs[5] = &fixture.image.data;
  for (size_t i = 0; i < G_N_ELEMENTS (outputs); i++)
    {
      g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, fixture.mask.data,
                                                   M, 50, 25, outputs[i]), ==, -1);
      g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, fixture.mask.data,
                                                     M, 50, 25, 0, outputs[i]), ==, -1);
      g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, fixture.mask.data,
                                                M, 2, outputs[i]), ==, -1);
      /* For this API the byte after an N-byte calibration is not its padding.
       * Test only aliases intersecting its actual N-byte input or the image. */
      if (i != 3)
        g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, fixture.mask.data,
                                                    N, 0, outputs[i]), ==, -1);
      g_assert_cmpmem (&fixture, sizeof fixture, &snapshot, sizeof snapshot);
    }
  masks[0] = fixture.pixels.data;
  masks[1] = fixture.pixels.before + sizeof fixture.pixels.before - 1;
  masks[2] = (uint8_t *) &fixture.image;
  masks[3] = (uint8_t *) &fixture.image + sizeof fixture.image - 1;
  for (size_t i = 0; i < G_N_ELEMENTS (masks); i++)
    {
      g_assert_cmpint (egis0575_p_repair_direction (&fixture.image, masks[i],
                                                   M, 50, 25, &code), ==, -1);
      g_assert_cmpint (egis0575_p_repair_interpolate (&fixture.image, masks[i],
                                                     M, 50, 25, 0, &value), ==, -1);
      g_assert_cmpint (egis0575_p_repair_pixels (&fixture.image, masks[i],
                                                M, 2, &remaining), ==, -1);
      g_assert_cmpint (egis0575_p_repair_calibrated (&fixture.image, masks[i],
                                                  N, 0, &remaining), ==, -1);
      g_assert_cmpmem (&fixture, sizeof fixture, &snapshot, sizeof snapshot);
    }
  fixture.image.data = (uint8_t *) &fixture.image;
  assert_invalid_images (&fixture, &fixture.image);
  fixture.image.data = fixture.mask.data;
  assert_invalid_images (&fixture, &fixture.image);
  g_assert_cmpuint (code, ==, 111);
  g_assert_cmpuint (remaining, ==, 222);
  g_assert_cmpint (value, ==, 333);
}

static void
test_exact_storage (void)
{
  uint8_t *pixels = g_malloc (N);
  uint8_t *mask = g_malloc (M);
  uint8_t *cal_mask = g_malloc (N);
  Egis0575EImage image = { W, H, pixels };
  uint32_t code = 999, remaining = 999;
  int32_t value = 999;

  /* ASan allocations have no accessible sentinel bytes beyond their lengths. */
  memset (pixels, 255, N);
  memset (mask, 0, M);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      if (x == 0 || x == W - 1 || y == 0 || y == H - 1)
        {
          g_assert_cmpint (egis0575_p_repair_direction (&image, mask, M,
                                                       x, y, &code), ==, 0);
          g_assert_cmpuint (code, ==, 30);
          for (uint32_t bin = 0; bin < 8; bin++)
            {
              g_assert_cmpint (egis0575_p_repair_interpolate (&image, mask, M,
                                                             x, y, bin, &value), ==, 0);
              g_assert_true (value == 255 || value == -1);
            }
        }
  memset (mask, 255, M);
  g_assert_cmpint (egis0575_p_repair_pixels (&image, mask, M, 2, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, N);
  g_assert_cmpuint (mask[N], ==, 255);
  memset (cal_mask, 255, N);
  g_assert_cmpint (egis0575_p_repair_calibrated (&image, cal_mask, N,
                                                255, &remaining), ==, 0);
  g_assert_cmpuint (remaining, ==, N);
  g_free (cal_mask);
  g_free (mask);
  g_free (pixels);
}

static void
add_numbered_tests (const char *prefix, int count, GTestDataFunc function)
{
  for (int i = 0; i < count; i++)
    {
      char *name = g_strdup_printf ("%s/%d", prefix, i);

      g_test_add_data_func (name, GINT_TO_POINTER (i), function);
      g_free (name);
    }
}

int
main (int argc, char **argv)
{
  static const uint8_t pads[] = { 0, 1, 2, 255 };
  static const uint8_t masks[] = { 0, 1, 2, 3, 4, 255 };
  static const uint8_t bads[] = { 1, 3, 255 };

  g_test_init (&argc, &argv, NULL);
  add_numbered_tests ("/egis0575/preprocess/repair/direction/ramp", 9, test_direction_ramp);
  for (size_t i = 1; i < G_N_ELEMENTS (masks); i++)
    {
      char *name = g_strdup_printf ("/egis0575/preprocess/repair/direction/no-samples/%u", masks[i]);

      g_test_add_data_func (name, GUINT_TO_POINTER (masks[i]), test_direction_no_samples);
      g_free (name);
    }
  g_test_add_func ("/egis0575/preprocess/repair/direction/gate-wrap", test_direction_gate_wrap);
  g_test_add_func ("/egis0575/preprocess/repair/direction/negative-average", test_direction_negative_average);
  add_numbered_tests ("/egis0575/preprocess/repair/interpolation/bin", 8, test_interpolation_bins);
  add_numbered_tests ("/egis0575/preprocess/repair/interpolation/top", 8, test_interpolation_top);
  add_numbered_tests ("/egis0575/preprocess/repair/interpolation/left", 8, test_interpolation_left);
  g_test_add_func ("/egis0575/preprocess/repair/interpolation/last-column", test_interpolation_last_column);
  g_test_add_func ("/egis0575/preprocess/repair/interpolation/zero-weights", test_interpolation_zero_weights);
  for (size_t i = 0; i < G_N_ELEMENTS (masks); i++)
    {
      char *name = g_strdup_printf ("/egis0575/preprocess/repair/interpolation/mask/%u", masks[i]);

      g_test_add_data_func (name, GUINT_TO_POINTER (masks[i]), test_interpolation_mask);
      g_free (name);
    }
  for (size_t i = 0; i < G_N_ELEMENTS (pads); i++)
    {
      char *name = g_strdup_printf ("/egis0575/preprocess/repair/padding/%u", pads[i]);
      char *pairs = g_strdup_printf ("/egis0575/preprocess/repair/calibrated/pairs/%u", pads[i]);
      char *composition = g_strdup_printf ("/egis0575/preprocess/repair/calibrated/composition/%u", pads[i]);

      g_test_add_data_func (name, GUINT_TO_POINTER (pads[i]), test_padding);
      g_test_add_data_func (pairs, GUINT_TO_POINTER (pads[i]), test_calibrated_pairs);
      g_test_add_data_func (composition, GUINT_TO_POINTER (pads[i]), test_calibrated_composition);
      g_free (name);
      g_free (pairs);
      g_free (composition);
    }
  for (size_t i = 0; i < G_N_ELEMENTS (bads); i++)
    {
      char *name = g_strdup_printf ("/egis0575/preprocess/repair/immediate/%u", bads[i]);

      g_test_add_data_func (name, GUINT_TO_POINTER (bads[i]), test_repair_immediate);
      g_free (name);
    }
  add_numbered_tests ("/egis0575/preprocess/repair/rounds", 3, test_repair_rounds);
  g_test_add_func ("/egis0575/preprocess/repair/second-round", test_repair_second_round);
  add_numbered_tests ("/egis0575/preprocess/repair/invalid/image", 9, test_invalid_image);
  g_test_add_func ("/egis0575/preprocess/repair/invalid/arguments", test_invalid_arguments);
  g_test_add_func ("/egis0575/preprocess/repair/invalid/aliases", test_aliases);
  g_test_add_func ("/egis0575/preprocess/repair/exact-storage", test_exact_storage);
  return g_test_run ();
}
