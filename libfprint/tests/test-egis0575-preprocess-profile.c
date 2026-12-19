/*
 * Synthetic offline profile regressions. These tests execute no DLL, sensor,
 * TLS, quality classifier or capture-selection state machine. Independent
 * prefix/contrast/flip arithmetic and low-level repair composition are C-only
 * controls. Separately marked hybrid goldens include pure DLL observations;
 * neither kind is a full Windows wrapper oracle or a parity claim.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-preprocess.h"

#define W EGIS0575_P_WIDTH
#define H EGIS0575_P_HEIGHT
#define N EGIS0575_P_PIXELS
#define GUARD 16

static guint allocation_count, allocation_fail_at, live_allocations;
static guint owned_wipes;
static gboolean track_profile;
static void *owned_pixels;

void *__real_malloc (size_t size);
void *__real_calloc (size_t count, size_t size);
void __real_free (void *pointer);
void *__wrap_malloc (size_t size);
void *__wrap_calloc (size_t count, size_t size);
void __wrap_free (void *pointer);

void *
__wrap_malloc (size_t size)
{
  void *pointer;

  if (++allocation_count == allocation_fail_at)
    return NULL;
  pointer = __real_malloc (size);
  if (pointer)
    {
      live_allocations++;
      if (track_profile && allocation_count == 1)
        {
          g_assert_cmpuint (size, ==, N);
          g_assert_null (owned_pixels);
          owned_pixels = pointer;
        }
    }
  return pointer;
}

void *
__wrap_calloc (size_t count, size_t size)
{
  void *pointer;

  if (++allocation_count == allocation_fail_at)
    return NULL;
  pointer = __real_calloc (count, size);
  if (pointer)
    live_allocations++;
  return pointer;
}

void
__wrap_free (void *pointer)
{
  if (pointer)
    {
      if (pointer == owned_pixels)
        {
          const volatile guint8 *bytes = pointer;

          /* This assertion is limited to the new profile-owned frame, not
           * allocations owned by unchanged corner/engine helpers. */
          for (size_t i = 0; i < N; i++)
            g_assert_cmpuint (bytes[i], ==, 0);
          owned_pixels = NULL;
          owned_wipes++;
        }
      g_assert_cmpuint (live_allocations, >, 0);
      live_allocations--;
    }
  __real_free (pointer);
}

static int
apply_profile (Egis0575EImage *image, const Egis0575PProfileInputs *inputs,
               Egis0575PProfileResult *result)
{
  int status;

  g_assert_null (owned_pixels);
  allocation_count = 0;
  track_profile = TRUE;
  status = egis0575_p_profile_apply (image, inputs, result);
  track_profile = FALSE;
  g_assert_null (owned_pixels);
  return status;
}

/* C99-compatible alignment for descriptor aliases. On the supported native
 * x64 layout this union is exactly GUARD bytes: its byte view is the adjacent
 * leading canary, while pointer/long-double members align the following data.
 * No project-wide C11 language mode is required. */
typedef union
{
  long double alignment;
  void *pointer_alignment;
  guint8 bytes[GUARD];
} LeadingGuard;

typedef struct
{
  LeadingGuard before;
  guint8 data[N];
  guint8 after[GUARD];
} GuardedFrame;

typedef struct
{
  GuardedFrame pixels;
  GuardedFrame calibration;
  Egis0575EImage image;
  Egis0575PProfileInputs inputs;
} Fixture;

static void
fixture_init (Fixture *fixture, Egis0575PProfile profile, int32_t quality,
              int32_t background_control)
{
  uint32_t state = 0x13579bdf;

  g_assert_cmpuint (sizeof (LeadingGuard), ==, GUARD);
  g_assert_cmpuint (offsetof (GuardedFrame, data), ==, GUARD);
  memset (fixture, 0, sizeof *fixture);
  memset (fixture->pixels.before.bytes, 0xb4, GUARD);
  memset (fixture->pixels.after, 0xa3, GUARD);
  memset (fixture->calibration.before.bytes, 0xc6, GUARD);
  memset (fixture->calibration.after, 0xe7, GUARD);
  for (int i = 0; i < N; i++)
    {
      state ^= state << 13;
      state ^= state >> 17;
      state ^= state << 5;
      fixture->pixels.data[i] = 20 + state % 221;
    }
  fixture->calibration.data[10 * W + 23] = 1;
  fixture->calibration.data[10 * W + 24] = 1;
  fixture->calibration.data[20 * W + 76] = 1;
  fixture->calibration.data[W - 1] = 1;
  fixture->calibration.data[N - 1] = 1;
  fixture->image.width = W;
  fixture->image.height = H;
  fixture->image.data = fixture->pixels.data;
  fixture->inputs.profile = profile;
  fixture->inputs.cal_mask = fixture->calibration.data;
  fixture->inputs.cal_length = N;
  fixture->inputs.fill_mean = 10;
  fixture->inputs.repair_padding = 0;
  fixture->inputs.background_control = background_control;
  fixture->inputs.quality = quality;
}

static void
fixture_copy (Fixture *destination, const Fixture *source)
{
  memcpy (destination, source, sizeof *destination);
  destination->image.data = destination->pixels.data;
  destination->inputs.cal_mask = destination->calibration.data;
}

static void
assert_guards (const Fixture *fixture)
{
  for (int i = 0; i < GUARD; i++)
    {
      g_assert_cmpuint (fixture->pixels.before.bytes[i], ==, 0xb4);
      g_assert_cmpuint (fixture->pixels.after[i], ==, 0xa3);
      g_assert_cmpuint (fixture->calibration.before.bytes[i], ==, 0xc6);
      g_assert_cmpuint (fixture->calibration.after[i], ==, 0xe7);
    }
}

/* An independent byte prefix, rather than calling the production profile or
 * its statistics/minimum/invert entry points. Only exact mask byte 1 is bad. */
static void
reference_prefix (const guint8 *raw, const Egis0575PProfileInputs *inputs,
                  guint8 *pixels, Egis0575PProfileResult *result)
{
  guint8 minimum = 255, maximum = 0;
  guint32 sum = 0, valid = 0;
  gboolean normal = inputs->profile == EGIS0575_P_PROFILE_CAPTURE_SELECTED;

  memset (result, 0, sizeof *result);
  for (int i = 0; i < N; i++)
    if (!normal || inputs->cal_mask[i] != 1)
      {
        minimum = MIN (minimum, raw[i]);
        maximum = MAX (maximum, raw[i]);
        sum += raw[i];
        valid++;
      }
  g_assert_cmpuint (valid, >, 0);
  result->minimum = minimum;
  result->completed_stages = EGIS0575_P_STAGE_MINIMUM | EGIS0575_P_STAGE_INVERT;
  if (normal)
    {
      result->statistics.minimum = minimum;
      result->statistics.maximum = maximum;
      result->statistics.mean = sum / valid;
      result->statistics.valid_pixels = valid;
      result->completed_stages |= EGIS0575_P_STAGE_MASK_STATISTICS;
    }
  for (int i = 0; i < N; i++)
    {
      guint8 value = normal && inputs->cal_mask[i] == 1 ?
                     (guint8) (inputs->fill_mean + 1u) : raw[i];
      guint8 shifted = (guint8) (value - minimum);

      pixels[i] = 255 - shifted;
    }
}

static void
reference_contrast (guint8 *pixels, Egis0575PProfileResult *result)
{
  Egis0575EImage image = { W, H, pixels };
  guint8 threshold;

  g_assert_cmpint (egis0575_p_otsu (&image, &threshold), ==, 0);
  result->otsu = threshold;
  result->gain16 = 1840 / (255 - threshold);
  for (int i = 0; i < N; i++)
    {
      int value = (result->gain16 * (255 - pixels[i]) + 8) / 16;

      pixels[i] = 255 - CLAMP (value, 0, 255);
    }
  result->completed_stages |= EGIS0575_P_STAGE_CONTRAST;
}

/* Independent explicit padded-mask composition checks forwarding and rounds.
 * It is deliberately not an execution/comparison of uninitialized B848. */
static void
reference_repair (guint8 *pixels, const Egis0575PProfileInputs *inputs,
                  Egis0575PProfileResult *result)
{
  guint8 mask[N + 1];
  Egis0575EImage image = { W, H, pixels };

  memcpy (mask, inputs->cal_mask, N);
  mask[N] = inputs->repair_padding;
  for (int i = 0; i < N; i++)
    if (mask[i] == 1)
      {
        i++;
        if (mask[i] != 1)
          mask[i] = 1;
      }
  g_assert_cmpint (egis0575_p_repair_pixels (&image, mask, N + 1, 2,
                                            &result->repair_remaining), ==, 0);
  result->completed_stages |= EGIS0575_P_STAGE_REPAIR;
}

static void
reference_flip (const guint8 *pixels, guint8 *output)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      output[y * W + x] = pixels[(H - 1 - y) * W + x];
}

static void
reference_profile (const guint8 *raw, const Egis0575PProfileInputs *inputs,
                   guint8 *output, Egis0575PProfileResult *result)
{
  guint8 pixels[N];
  Egis0575EImage image = { W, H, pixels };

  reference_prefix (raw, inputs, pixels, result);
  if (inputs->background_control == 0)
    {
      g_assert_cmpint (egis0575_p_normalize_corners (&image, 0,
                                                   &result->corner_offset), ==, 0);
      result->completed_stages |= EGIS0575_P_STAGE_CORNERS;
    }
  result->quality = inputs->quality;
  result->quality_gate_passed = inputs->quality >= 60;
  result->completed_stages |= EGIS0575_P_STAGE_QUALITY_INPUT;
  if (inputs->profile == EGIS0575_P_PROFILE_BOOT && inputs->quality < 60)
    result->native_status = EGIS0575_P_BOOT_LOW_QUALITY;
  else
    {
      reference_contrast (pixels, result);
      reference_repair (pixels, inputs, result);
    }
  reference_flip (pixels, output);
  result->completed_stages |= EGIS0575_P_STAGE_FLIP;
}

static void
assert_composition (Fixture *fixture)
{
  Fixture snapshot;
  guint8 expected[N];
  Egis0575PProfileResult expected_result, result;
  guint wipes = owned_wipes;

  memcpy (&snapshot, fixture, sizeof snapshot);
  reference_profile (fixture->pixels.data, &fixture->inputs, expected, &expected_result);
  g_assert_cmpuint (live_allocations, ==, 0);
  memset (&result, 0xa5, sizeof result);
  g_assert_cmpint (apply_profile (&fixture->image, &fixture->inputs, &result), ==, 0);
  g_assert_cmpmem (fixture->pixels.data, N, expected, N);
  g_assert_cmpmem (&result, sizeof result, &expected_result, sizeof expected_result);
  g_assert_cmpmem (&fixture->inputs, sizeof fixture->inputs,
                   &snapshot.inputs, sizeof snapshot.inputs);
  g_assert_cmpmem (&fixture->image, sizeof fixture->image,
                   &snapshot.image, sizeof snapshot.image);
  g_assert_cmpmem (&fixture->calibration, sizeof fixture->calibration,
                   &snapshot.calibration, sizeof snapshot.calibration);
  g_assert_cmpuint (allocation_count, ==, fixture->inputs.background_control ? 1 : 3);
  g_assert_cmpuint (owned_wipes, ==, wipes + 1);
  g_assert_cmpuint (live_allocations, ==, 0);
  assert_guards (fixture);
}

/* This was the real initial red test: the first failure-only implementation
 * returned -1, and this success assertion failed at runtime (exit 134). */
static void
test_boot_low_quality (void)
{
  guint8 raw[N], original[N], mask[N], mask_copy[N], expected[N];
  Egis0575EImage image = { W, H, raw };
  Egis0575PProfileInputs inputs = {
    .profile = EGIS0575_P_PROFILE_BOOT,
    .cal_mask = mask,
    .cal_length = N,
    .fill_mean = 255,
    .repair_padding = 255,
    .background_control = 1,
    .quality = 59,
  };
  Egis0575PProfileInputs saved_inputs;
  Egis0575PProfileResult result;
  Egis0575PStatistics zero_statistics;
  guint8 minimum = 255;

  for (int i = 0; i < N; i++)
    {
      raw[i] = 17 + (i * 29 + i / W * 7) % 211;
      minimum = MIN (minimum, raw[i]);
    }
  memset (mask, 1, sizeof mask);
  memcpy (original, raw, N);
  memcpy (mask_copy, mask, N);
  memcpy (&saved_inputs, &inputs, sizeof inputs);
  memset (&result, 0xa5, sizeof result);
  memset (&zero_statistics, 0, sizeof zero_statistics);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      expected[y * W + x] = 255 - (original[(H - 1 - y) * W + x] - minimum);

  g_assert_cmpint (apply_profile (&image, &inputs, &result), ==, EGIS0575_P_OK);
  g_assert_cmpmem (raw, N, expected, N);
  g_assert_cmpmem (mask, N, mask_copy, N);
  g_assert_cmpmem (&inputs, sizeof inputs, &saved_inputs, sizeof saved_inputs);
  g_assert_cmpuint (result.completed_stages, ==,
                    EGIS0575_P_STAGE_MINIMUM | EGIS0575_P_STAGE_INVERT |
                    EGIS0575_P_STAGE_QUALITY_INPUT | EGIS0575_P_STAGE_FLIP);
  g_assert_cmpuint (result.minimum, ==, minimum);
  g_assert_cmpmem (&result.statistics, sizeof result.statistics,
                   &zero_statistics, sizeof zero_statistics);
  g_assert_cmpuint (result.corner_offset, ==, 0);
  g_assert_cmpint (result.quality, ==, 59);
  g_assert_cmpuint (result.quality_gate_passed, ==, 0);
  g_assert_cmpuint (result.otsu, ==, 0);
  g_assert_cmpint (result.gain16, ==, 0);
  g_assert_cmpuint (result.repair_remaining, ==, 0);
  g_assert_cmpint (result.native_status, ==, EGIS0575_P_BOOT_LOW_QUALITY);
  g_assert_cmpuint (live_allocations, ==, 0);
}

typedef struct
{
  const char *name;
  Egis0575PProfile profile;
  int32_t quality;
  int32_t background_control;
} CompositionCase;

static const CompositionCase compositions[] = {
  { "capture-quality0", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 0, 1 },
  { "capture-quality59", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 59, 1 },
  { "capture-quality60", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 1 },
  { "capture-quality256", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 256, 1 },
  { "boot-quality0", EGIS0575_P_PROFILE_BOOT, 0, 1 },
  { "boot-quality59", EGIS0575_P_PROFILE_BOOT, 59, 1 },
  { "boot-quality60", EGIS0575_P_PROFILE_BOOT, 60, 1 },
  { "boot-quality256", EGIS0575_P_PROFILE_BOOT, 256, 1 },
  { "capture-corners", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 59, 0 },
  { "boot-reject-corners", EGIS0575_P_PROFILE_BOOT, 59, 0 },
  { "boot-pass-corners", EGIS0575_P_PROFILE_BOOT, 60, 0 },
  { "gate-negative", EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, -1 },
  { "gate-int32-min", EGIS0575_P_PROFILE_BOOT, 60, INT32_MIN },
  { "gate-int32-max", EGIS0575_P_PROFILE_BOOT, 59, INT32_MAX },
};

static void
test_composition (gconstpointer data)
{
  const CompositionCase *test = data;
  Fixture fixture;

  fixture_init (&fixture, test->profile, test->quality, test->background_control);
  assert_composition (&fixture);
}

static void
test_native_order (void)
{
  Fixture normal, boot;
  Egis0575PProfileResult result, scratch;
  guint8 prefix[N], wrong[N], good[N];

  fixture_init (&normal, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 1);
  normal.pixels.data[10 * W + 23] = 0;
  normal.calibration.data[21 * W + 76] = 3;
  fixture_copy (&boot, &normal);
  boot.inputs.profile = EGIS0575_P_PROFILE_BOOT;
  reference_profile (normal.pixels.data, &normal.inputs, good, &result);
  g_assert_cmpuint (result.minimum, ==, 20);
  reference_prefix (normal.pixels.data, &normal.inputs, prefix, &scratch);
  g_assert_cmpuint (prefix[10 * W + 23], ==, 8); /* (11-20) mod256, then NOT */
  g_assert_cmpuint (scratch.statistics.valid_pixels, ==, N - 5);
  assert_composition (&normal);
  assert_composition (&boot);
  g_assert_cmpint (memcmp (normal.pixels.data, boot.pixels.data, N), !=, 0);

  /* Contrast before repair, and repair before the final flip. These two
   * intentionally wrong compositions must be observably different. */
  reference_repair (prefix, &normal.inputs, &scratch);
  reference_contrast (prefix, &scratch);
  reference_flip (prefix, wrong);
  g_assert_cmpint (memcmp (good, wrong, N), !=, 0);

  fixture_init (&normal, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 1);
  reference_profile (normal.pixels.data, &normal.inputs, good, &result);
  reference_prefix (normal.pixels.data, &normal.inputs, prefix, &scratch);
  reference_contrast (prefix, &scratch);
  reference_flip (prefix, wrong);
  reference_repair (wrong, &normal.inputs, &scratch);
  g_assert_cmpint (memcmp (good, wrong, N), !=, 0);
}

static void
test_fill_wrap (gconstpointer data)
{
  guint fill = GPOINTER_TO_UINT (data);
  Fixture fixture;
  guint8 prefix[N];
  Egis0575PProfileResult result;

  fixture_init (&fixture, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 0, 1);
  memset (fixture.calibration.data, 0, N);
  fixture.calibration.data[0] = 1;
  fixture.inputs.fill_mean = fill;
  fixture.pixels.data[0] = 0;
  fixture.pixels.data[1] = 3;
  fixture.calibration.data[1] = 2;
  fixture.pixels.data[2] = 4;
  fixture.calibration.data[2] = 3;
  fixture.pixels.data[3] = 5;
  fixture.calibration.data[3] = 255;
  reference_prefix (fixture.pixels.data, &fixture.inputs, prefix, &result);
  g_assert_cmpuint (result.minimum, ==, 3);
  g_assert_cmpuint (result.statistics.valid_pixels, ==, N - 1);
  g_assert_cmpuint (prefix[0], ==, 255 - (guint8) ((guint8) (fill + 1u) - 3));
  g_assert_cmpuint (prefix[1], ==, 255);
  assert_composition (&fixture);
}

static void
test_statistics_failure (void)
{
  Fixture fixture, snapshot;
  Egis0575PProfileResult result, saved;
  guint wipes = owned_wipes;

  fixture_init (&fixture, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 256, 0);
  memset (fixture.calibration.data, 1, N);
  memcpy (&snapshot, &fixture, sizeof snapshot);
  memset (&result, 0xa5, sizeof result);
  memcpy (&saved, &result, sizeof saved);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==,
                   EGIS0575_P_ERROR_STATISTICS);
  g_assert_cmpmem (&fixture, sizeof fixture, &snapshot, sizeof snapshot);
  g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
  g_assert_cmpuint (allocation_count, ==, 1);
  g_assert_cmpuint (owned_wipes, ==, wipes + 1);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_unrepairable_success (gconstpointer data)
{
  Egis0575PProfile profile = GPOINTER_TO_INT (data);
  Fixture fixture;
  Egis0575PProfileResult result;
  guint8 mask[N];

  fixture_init (&fixture, profile, 60, 1);
  memset (fixture.calibration.data,
          profile == EGIS0575_P_PROFILE_CAPTURE_SELECTED ? 3 : 1, N);
  memcpy (mask, fixture.calibration.data, N);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
  g_assert_cmpint (result.native_status, ==, 0);
  g_assert_cmpuint (result.repair_remaining, ==, N);
  g_assert_cmpuint (result.completed_stages & EGIS0575_P_STAGE_REPAIR, !=, 0);
  g_assert_cmpmem (mask, N, fixture.calibration.data, N);
  g_assert_cmpuint (live_allocations, ==, 0);
  assert_guards (&fixture);
}

static void
test_padding (void)
{
  Fixture original, zero, nonzero;
  Egis0575PProfileResult result_zero, result_nonzero;

  fixture_init (&original, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 1);
  memset (original.calibration.data, 3, N);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      original.pixels.data[y * W + x] = x;
  for (int y = H - 3; y < H; y++)
    for (int x = W - 2; x <= W; x++)
      if (y * W + x < N)
        original.calibration.data[y * W + x] = 0;
  original.calibration.data[(H - 3) * W + W - 3] = 0;
  /* No byte ==1: pair prepass cannot replace the independent padding input.
   * Calibration's first AFTER sentinel is nonzero and is not mask[N]. */
  fixture_copy (&zero, &original);
  fixture_copy (&nonzero, &original);
  zero.inputs.repair_padding = 0;
  nonzero.inputs.repair_padding = 255;
  g_assert_cmpint (apply_profile (&zero.image, &zero.inputs, &result_zero), ==, 0);
  g_assert_cmpint (apply_profile (&nonzero.image, &nonzero.inputs, &result_nonzero), ==, 0);
  g_assert_cmpuint (result_zero.repair_remaining, <, result_nonzero.repair_remaining);
  /* The horizontal ramp interpolates to its existing byte value. Padding is
   * observable in repair bookkeeping even though these image bytes coincide. */
  g_assert_cmpmem (zero.pixels.data, N, nonzero.pixels.data, N);
  g_assert_cmpmem (&zero.calibration, sizeof zero.calibration,
                   &original.calibration, sizeof original.calibration);
  g_assert_cmpmem (&nonzero.calibration, sizeof nonzero.calibration,
                   &original.calibration, sizeof original.calibration);
  for (guint padding = 0; padding < 4; padding++)
    {
      fixture_copy (&zero, &original);
      zero.inputs.repair_padding = padding == 3 ? 255 : padding;
      assert_composition (&zero);
    }
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
assert_invalid (Fixture *fixture, Egis0575EImage *image,
                const Egis0575PProfileInputs *inputs, Egis0575PProfileResult *output,
                Egis0575PProfileResult *real_result)
{
  Fixture snapshot;
  Egis0575PProfileResult saved;
  guint wipes = owned_wipes;

  memcpy (&snapshot, fixture, sizeof snapshot);
  memcpy (&saved, real_result, sizeof saved);
  g_assert_cmpint (apply_profile (image, inputs, output), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpmem (fixture, sizeof *fixture, &snapshot, sizeof snapshot);
  g_assert_cmpmem (real_result, sizeof *real_result, &saved, sizeof saved);
  g_assert_cmpuint (allocation_count, ==, 0);
  g_assert_cmpuint (owned_wipes, ==, wipes);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static const char *invalid_names[] = {
  "null-image", "null-inputs", "null-result", "null-pixels", "null-mask",
  "length-zero", "length-short", "length-long", "length-size-max",
  "profile-default-zero", "profile-negative", "profile-unknown",
  "quality-negative", "quality-257", "quality-int32-min", "quality-int32-max",
  "image-span-wrap", "inputs-span-wrap", "result-span-wrap", "pixels-span-wrap",
  "mask-span-wrap",
};

static void
test_invalid_argument (gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  Fixture fixture;
  Egis0575PProfileResult result;
  Egis0575EImage *image;
  const Egis0575PProfileInputs *inputs;
  Egis0575PProfileResult *output = &result;

  fixture_init (&fixture, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 1);
  image = &fixture.image;
  inputs = &fixture.inputs;
  memset (&result, 0xa5, sizeof result);
  switch (kind)
    {
    case 0: image = NULL; break;
    case 1: inputs = NULL; break;
    case 2: output = NULL; break;
    case 3: fixture.image.data = NULL; break;
    case 4: fixture.inputs.cal_mask = NULL; break;
    case 5: fixture.inputs.cal_length = 0; break;
    case 6: fixture.inputs.cal_length = N - 1; break;
    case 7: fixture.inputs.cal_length = N + 1; break;
    case 8: fixture.inputs.cal_length = SIZE_MAX; break;
    case 9: fixture.inputs.profile = 0; break;
    case 10: fixture.inputs.profile = (Egis0575PProfile) -1; break;
    case 11: fixture.inputs.profile = (Egis0575PProfile) 3; break;
    case 12: fixture.inputs.quality = -1; break;
    case 13: fixture.inputs.quality = 257; break;
    case 14: fixture.inputs.quality = INT32_MIN; break;
    case 15: fixture.inputs.quality = INT32_MAX; break;
    case 16: image = (void *) (UINTPTR_MAX & ~(uintptr_t) 7); break;
    case 17: inputs = (void *) (UINTPTR_MAX & ~(uintptr_t) 7); break;
    case 18: output = (void *) (UINTPTR_MAX & ~(uintptr_t) 7); break;
    case 19: fixture.image.data = (void *) (UINTPTR_MAX - N + 2); break;
    case 20: fixture.inputs.cal_mask = (void *) (UINTPTR_MAX - N + 2); break;
    default: g_assert_not_reached ();
    }
  assert_invalid (&fixture, image, inputs, output, &result);
}

typedef struct
{
  int width, height;
  const char *name;
} DimensionsCase;

static const DimensionsCase dimensions[] = {
  { 0, H, "zero-width" }, { W, 0, "zero-height" },
  { -1, H, "negative-width" }, { W, -1, "negative-height" },
  { W - 1, H, "short-width" }, { W, H - 1, "short-height" },
  { W + 1, H, "long-width" }, { W, H + 1, "long-height" },
  { H, W, "transposed" }, { 176, 88, "old-local-input" },
  { 180, 91, "extractor-working" }, { INT_MAX, H, "overflow-width" },
  { W, INT_MAX, "overflow-height" },
};

static void
test_dimensions (gconstpointer data)
{
  const DimensionsCase *test = data;
  Fixture fixture;
  Egis0575PProfileResult result;

  fixture_init (&fixture, EGIS0575_P_PROFILE_BOOT, 59, 1);
  fixture.image.width = test->width;
  fixture.image.height = test->height;
  memset (&result, 0xa5, sizeof result);
  assert_invalid (&fixture, &fixture.image, &fixture.inputs, &result, &result);
}

static void
test_aliases (void)
{
  for (guint kind = 0; kind < 12; kind++)
    {
      Fixture fixture;
      Egis0575PProfileResult result;
      Egis0575EImage *image;
      const Egis0575PProfileInputs *inputs;
      Egis0575PProfileResult *output = &result;

      fixture_init (&fixture, EGIS0575_P_PROFILE_BOOT, 59, 1);
      image = &fixture.image;
      inputs = &fixture.inputs;
      memset (&result, 0xa5, sizeof result);
      switch (kind)
        {
        case 0: output = (void *) &fixture.image; break;
        case 1: output = (void *) &fixture.inputs; break;
        case 2: output = (void *) fixture.pixels.data; break;
        case 3: output = (void *) fixture.calibration.data; break;
        case 4: fixture.image.data = (void *) &fixture.image; break;
        case 5: fixture.image.data = (void *) &fixture.inputs; break;
        case 6: fixture.inputs.cal_mask = (void *) &fixture.image; break;
        case 7: fixture.inputs.cal_mask = (void *) &fixture.inputs; break;
        case 8: fixture.inputs.cal_mask = fixture.pixels.data; break;
        case 9: output = (void *) (fixture.pixels.data + N - 4); break;
        case 10: fixture.inputs.cal_mask = fixture.pixels.data + N - 4; break;
        case 11: inputs = (void *) &fixture.image; break;
        default: g_assert_not_reached ();
        }
      g_test_message ("descriptor/data/mask/result alias %u", kind);
      assert_invalid (&fixture, image, inputs, output, &result);
    }
}

static void
test_allocation_failures (void)
{
  for (guint path = 0; path < 5; path++)
    {
      Fixture original, fixture, snapshot;
      Egis0575PProfileResult expected, result, saved;
      guint allocations;

      fixture_init (&original,
                    path < 2 ? EGIS0575_P_PROFILE_CAPTURE_SELECTED : EGIS0575_P_PROFILE_BOOT,
                    path == 2 ? 59 : 60, path == 4 ? 1 : 0);
      if (path == 1)
        memset (original.pixels.data, 42, N); /* bright post-NOT early corner return */
      fixture_copy (&fixture, &original);
      g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &expected), ==, 0);
      allocations = allocation_count;
      g_test_message ("profile path %u: %u actual allocations", path, allocations);
      g_assert_cmpuint (allocations, >, 0);
      g_assert_cmpuint (live_allocations, ==, 0);
      for (guint fail_at = 1; fail_at <= allocations; fail_at++)
        {
          guint wipes = owned_wipes;

          fixture_copy (&fixture, &original);
          memcpy (&snapshot, &fixture, sizeof snapshot);
          memset (&result, 0xa5, sizeof result);
          memcpy (&saved, &result, sizeof saved);
          g_test_message ("profile path %u: fail allocation %u/%u", path, fail_at, allocations);
          allocation_fail_at = fail_at;
          g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==,
                           EGIS0575_P_ERROR_ALLOCATION);
          allocation_fail_at = 0;
          g_assert_cmpuint (allocation_count, ==, fail_at);
          g_assert_cmpuint (owned_wipes, ==, wipes + (fail_at > 1));
          g_assert_cmpuint (live_allocations, ==, 0);
          g_assert_cmpmem (&fixture, sizeof fixture, &snapshot, sizeof snapshot);
          g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
          /* A failed call cannot contaminate the immediately following call. */
          g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
          g_assert_cmpmem (&result, sizeof result, &expected, sizeof expected);
          assert_guards (&fixture);
        }
    }
}

static void
test_repeated_calls (void)
{
  Fixture original, fixture;
  Egis0575PProfileResult result, expected;
  guint8 pixels[N];

  fixture_init (&original, EGIS0575_P_PROFILE_CAPTURE_SELECTED, 60, 0);
  for (guint call = 0; call < 12; call++)
    {
      fixture_copy (&fixture, &original);
      fixture.inputs.profile = call % 3 == 0 ?
                               EGIS0575_P_PROFILE_BOOT : EGIS0575_P_PROFILE_CAPTURE_SELECTED;
      fixture.inputs.quality = call % 2 ? 60 : 59;
      fixture.inputs.background_control = call % 4 ? 1 : 0;
      fixture.inputs.fill_mean = call * 23;
      fixture.inputs.repair_padding = call;
      reference_profile (fixture.pixels.data, &fixture.inputs, pixels, &expected);
      memset (&result, 0xa5, sizeof result);
      g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
      g_assert_cmpmem (&result, sizeof result, &expected, sizeof expected);
      g_assert_cmpmem (fixture.pixels.data, N, pixels, N);
      g_assert_cmpmem (&fixture.calibration, sizeof fixture.calibration,
                       &original.calibration, sizeof original.calibration);
      g_assert_cmpuint (live_allocations, ==, 0);
    }
  /* Reusing an already transformed caller image is not claimed idempotent.
   * It is still a deterministic new call on the bytes the caller supplies. */
  fixture.inputs.profile = EGIS0575_P_PROFILE_BOOT;
  fixture.inputs.quality = 59;
  fixture.inputs.background_control = 1;
  reference_profile (fixture.pixels.data, &fixture.inputs, pixels, &expected);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
  g_assert_cmpmem (&result, sizeof result, &expected, sizeof expected);
  g_assert_cmpmem (fixture.pixels.data, N, pixels, N);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
feature_set_clear (Egis0575EFeatureSet *set)
{
  free (set->features);
  egis0575_e_image_free (&set->match_image);
}

static void
test_sensor_downstream (gconstpointer data)
{
  guint path = GPOINTER_TO_UINT (data);
  Fixture fixture;
  Egis0575PProfileResult result;
  Egis0575EFeatureSet set = { 0 };
  guint8 original[N];
  int status;

  fixture_init (&fixture, path < 2 ? EGIS0575_P_PROFILE_CAPTURE_SELECTED : EGIS0575_P_PROFILE_BOOT,
                path >= 4 ? 59 : 60, 1);
  memset (fixture.calibration.data, 0, N);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
  g_assert_cmpint (result.native_status, ==, path >= 4 ? EGIS0575_P_BOOT_LOW_QUALITY : 0);
  memcpy (original, fixture.pixels.data, N);
  status = egis0575_e_extract_geometry (fixture.pixels.data, &set,
                                       EGIS0575_E_GEOMETRY_SENSOR, path % 2);
  /* A boot native-quality rejection is not silently forced into an accepted
   * profile. The independent extractor keeps its own success/error contract. */
  if (status == 0)
    {
      g_assert_cmpint (set.width, ==, 180);
      g_assert_cmpint (set.height, ==, 91);
      g_assert_cmpint (set.count, >=, 0);
      if (path % 2)
        {
          g_assert_nonnull (set.match_image.data);
          g_assert_cmpint (set.match_image.width, ==, 180);
          g_assert_cmpint (set.match_image.height, ==, 91);
        }
      else
        g_assert_null (set.match_image.data);
    }
  else
    {
      g_assert_cmpint (status, ==, -1);
      g_assert_cmpint (set.count, ==, 0);
      g_assert_null (set.features);
      g_assert_null (set.match_image.data);
    }
  /* Deterministic nonconstant accepted fixtures must reach SENSOR geometry;
   * rejected native boot frames never get a manufactured acceptance status. */
  if (path < 4)
    g_assert_cmpint (status, ==, 0);
  g_assert_cmpmem (fixture.pixels.data, N, original, N);
  feature_set_clear (&set);
  g_assert_cmpuint (live_allocations, ==, 0);
  assert_guards (&fixture);
}

static void
test_sensor_failure_boundary (void)
{
  Fixture fixture;
  Egis0575PProfileResult result, saved;
  Egis0575EFeatureSet set;
  guint8 original[N];

  fixture_init (&fixture, EGIS0575_P_PROFILE_BOOT, 59, 1);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
  g_assert_cmpint (result.native_status, ==, EGIS0575_P_BOOT_LOW_QUALITY);
  memcpy (original, fixture.pixels.data, N);
  memcpy (&saved, &result, sizeof saved);
  memset (&set, 0xa5, sizeof set);
  allocation_count = 0;
  allocation_fail_at = 1;
  g_assert_cmpint (egis0575_e_extract_geometry (fixture.pixels.data, &set,
                                              EGIS0575_E_GEOMETRY_SENSOR, 1), ==, -1);
  allocation_fail_at = 0;
  g_assert_cmpuint (allocation_count, ==, 1);
  g_assert_cmpint (set.count, ==, 0);
  g_assert_null (set.features);
  g_assert_null (set.match_image.data);
  g_assert_cmpmem (fixture.pixels.data, N, original, N);
  g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
  g_assert_cmpuint (live_allocations, ==, 0);
}

/* Exact noise goldens from the completed hybrid reference: pure DLL stages,
 * D-extracted statistics and host flip. AD80's observed quality 0 is supplied
 * explicitly; these tests do not compute its model or call a Windows wrapper.
 * Reference DLL SHA: 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b. */
static void
test_hybrid_noise_golden (gconstpointer data)
{
  Egis0575PProfile profile = GPOINTER_TO_INT (data);
  gboolean capture = profile == EGIS0575_P_PROFILE_CAPTURE_SELECTED;
  Fixture fixture;
  Egis0575PProfileInputs inputs_before;
  Egis0575PProfileResult result;
  guint8 calibration_before[N];
  guint32 state = 0x0575c0de, sum = 0;
  gchar *hash;

  fixture_init (&fixture, profile, 0, 0);
  memset (fixture.calibration.data, 0, N);
  fixture.inputs.fill_mean = 0;
  fixture.inputs.repair_padding = 0;
  for (int i = 0; i < N; i++)
    {
      state = 1664525u * state + 1013904223u;
      fixture.pixels.data[i] = state >> 24;
    }
  memcpy (&inputs_before, &fixture.inputs, sizeof inputs_before);
  memcpy (calibration_before, fixture.calibration.data, N);
  allocation_fail_at = 0;
  memset (&result, 0x5a, sizeof result);
  g_assert_cmpint (apply_profile (&fixture.image, &fixture.inputs, &result), ==, 0);
  g_assert_cmpuint (result.completed_stages, ==, capture ? 255 : 157);
  g_assert_cmpuint (result.minimum, ==, 0);
  g_assert_cmpuint (result.corner_offset, ==, 123);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpuint (result.quality_gate_passed, ==, 0);
  g_assert_cmpuint (result.repair_remaining, ==, 0);
  g_assert_cmpuint (result.otsu, ==, capture ? 180 : 0);
  g_assert_cmpint (result.gain16, ==, capture ? 24 : 0);
  g_assert_cmpint (result.native_status, ==, capture ? 0 : EGIS0575_P_BOOT_LOW_QUALITY);
  g_assert_cmpuint (result.statistics.minimum, ==, 0);
  g_assert_cmpuint (result.statistics.maximum, ==, capture ? 255 : 0);
  g_assert_cmpuint (result.statistics.mean, ==, capture ? 128 : 0);
  g_assert_cmpuint (result.statistics.valid_pixels, ==, capture ? N : 0);
  for (int i = 0; i < N; i++)
    sum += fixture.pixels.data[i];
  g_assert_cmpuint (sum, ==, capture ? 1082866 : 1177654);
  hash = g_compute_checksum_for_data (G_CHECKSUM_SHA256, fixture.pixels.data, N);
  g_assert_cmpstr (hash, ==, capture ?
                   "58323c17e751c4a3aedc85dad866c96bb1d3187aecacb205663f37ff3c9b92c1" :
                   "5bb3e94fb4491e6de981fbc43799e416dd9bb57c1cd692cd82c8cac15d3f8bd2");
  g_free (hash);
  g_assert_cmpmem (fixture.calibration.data, N, calibration_before, N);
  g_assert_cmpmem (&fixture.inputs, sizeof fixture.inputs, &inputs_before, sizeof inputs_before);
  g_assert_true (fixture.image.data == fixture.pixels.data);
  g_assert_cmpint (fixture.image.width, ==, W);
  g_assert_cmpint (fixture.image.height, ==, H);
  assert_guards (&fixture);
  g_assert_cmpuint (live_allocations, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/egis0575/preprocess/profile/boot/low-quality", test_boot_low_quality);
  for (guint i = 0; i < G_N_ELEMENTS (compositions); i++)
    {
      gchar *path = g_strdup_printf ("/egis0575/preprocess/profile/composition/%s", compositions[i].name);

      g_test_add_data_func (path, &compositions[i], test_composition);
      g_free (path);
    }
  g_test_add_func ("/egis0575/preprocess/profile/order/native-stages", test_native_order);
  g_test_add_data_func ("/egis0575/preprocess/profile/statistics/fill0", GUINT_TO_POINTER (0), test_fill_wrap);
  g_test_add_data_func ("/egis0575/preprocess/profile/statistics/fill254", GUINT_TO_POINTER (254), test_fill_wrap);
  g_test_add_data_func ("/egis0575/preprocess/profile/statistics/fill255", GUINT_TO_POINTER (255), test_fill_wrap);
  g_test_add_func ("/egis0575/preprocess/profile/statistics/all-exact-one", test_statistics_failure);
  g_test_add_data_func ("/egis0575/preprocess/profile/repair/all-three-capture",
                        GINT_TO_POINTER (EGIS0575_P_PROFILE_CAPTURE_SELECTED), test_unrepairable_success);
  g_test_add_data_func ("/egis0575/preprocess/profile/repair/all-one-boot",
                        GINT_TO_POINTER (EGIS0575_P_PROFILE_BOOT), test_unrepairable_success);
  g_test_add_func ("/egis0575/preprocess/profile/repair/explicit-padding", test_padding);
  for (guint i = 0; i < G_N_ELEMENTS (invalid_names); i++)
    {
      gchar *path = g_strdup_printf ("/egis0575/preprocess/profile/arguments/%s", invalid_names[i]);

      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_invalid_argument);
      g_free (path);
    }
  for (guint i = 0; i < G_N_ELEMENTS (dimensions); i++)
    {
      gchar *path = g_strdup_printf ("/egis0575/preprocess/profile/dimensions/%s", dimensions[i].name);

      g_test_add_data_func (path, &dimensions[i], test_dimensions);
      g_free (path);
    }
  g_test_add_func ("/egis0575/preprocess/profile/arguments/aliases", test_aliases);
  g_test_add_func ("/egis0575/preprocess/profile/allocation/every-site", test_allocation_failures);
  g_test_add_func ("/egis0575/preprocess/profile/repeated-calls", test_repeated_calls);
  g_test_add_data_func ("/egis0575/preprocess/profile/hybrid-golden/capture-noise",
                        GINT_TO_POINTER (EGIS0575_P_PROFILE_CAPTURE_SELECTED), test_hybrid_noise_golden);
  g_test_add_data_func ("/egis0575/preprocess/profile/hybrid-golden/boot-noise",
                        GINT_TO_POINTER (EGIS0575_P_PROFILE_BOOT), test_hybrid_noise_golden);
  for (guint i = 0; i < 6; i++)
    {
      gchar *path = g_strdup_printf ("/egis0575/preprocess/profile/downstream/sensor%u", i);

      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_sensor_downstream);
      g_free (path);
    }
  g_test_add_func ("/egis0575/preprocess/profile/downstream/allocation-failure", test_sensor_failure_boundary);
  return g_test_run ();
}
