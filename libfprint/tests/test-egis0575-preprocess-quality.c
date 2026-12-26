/*
 * Offline UMDF 3.7.2.1 AD80 quality stage regressions.
 * All image inputs are deterministic mathematical fixtures, NOT sensor frames
 * or biometric data. Reference DLL SHA-256:
 * 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b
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
static guint workspace_wipes;
static gboolean track_workspace;
static void *workspace_pointer;
static size_t workspace_size;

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
      if (track_workspace && allocation_count == 1)
        {
          g_assert_null (workspace_pointer);
          workspace_pointer = pointer;
          workspace_size = size;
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
      if (pointer == workspace_pointer)
        {
          const volatile guint8 *bytes = pointer;

          for (size_t i = 0; i < workspace_size; i++)
            g_assert_cmpuint (bytes[i], ==, 0);
          workspace_pointer = NULL;
          workspace_size = 0;
          workspace_wipes++;
        }
      g_assert_cmpuint (live_allocations, >, 0);
      live_allocations--;
    }
  __real_free (pointer);
}

typedef union
{
  long double align_ld;
  void *align_ptr;
  guint8 bytes[GUARD];
} LeadingGuard;

typedef struct
{
  LeadingGuard before;
  guint8 data[N];
  guint8 after[GUARD];
} GuardedFrame;

static void
frame_init (GuardedFrame *frame, guint8 fill)
{
  g_assert_cmpuint (sizeof (LeadingGuard), ==, GUARD);
  g_assert_cmpuint (offsetof (GuardedFrame, data), ==, GUARD);
  memset (frame, 0, sizeof *frame);
  memset (frame->before.bytes, 0xb4, GUARD);
  memset (frame->after, 0xa3, GUARD);
  memset (frame->data, fill, N);
}

static void
assert_frame_guards (const GuardedFrame *frame)
{
  for (int i = 0; i < GUARD; i++)
    {
      g_assert_cmpuint (frame->before.bytes[i], ==, 0xb4);
      g_assert_cmpuint (frame->after[i], ==, 0xa3);
    }
}

static void
fill_lcg_noise (guint8 *pixels)
{
  guint32 state = 0x0575c0deu;

  for (int i = 0; i < N; i++)
    {
      state = 1664525u * state + 1013904223u;
      pixels[i] = state >> 24;
    }
}

static void
fill_row_bands (guint8 *pixels)
{
  static const guint8 bands[] = { 0, 64, 128, 239, 240, 255 };

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = bands[x % G_N_ELEMENTS (bands)];
}

static void
fill_oblique (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = 20 + ((x * 7 + y * 3) % 32) * 6;
}

static void
fill_horizontal_stripes (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = (y / 2) % 2 ? 220 : 20;
}

static void
fill_dark_corners (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = ((x < 24 || x >= W - 24) && (y < 14 || y >= H - 14)) ? 40 : 200;
}

static void
fill_modular (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = 30 + (x * x + y * y + x * y * 3) % 180;
}

static void
fill_corner_contrast (guint8 *pixels)
{
  static const int base[4] = { 35, 80, 150, 215 };

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = (guint8) (base[(x >= W / 2) + 2 * (y >= H / 2)] + (3 * x + 5 * y) % 21 - 10);
}

static void
fill_ramp (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = (guint8) ((x * 3 + y * 5) & 255);
}

static int
run_quality (const Egis0575EImage *image, Egis0575PQualityResult *result)
{
  int status;

  g_assert_null (workspace_pointer);
  allocation_count = 0;
  track_workspace = TRUE;
  status = egis0575_p_quality (image, result);
  track_workspace = FALSE;
  g_assert_null (workspace_pointer);
  return status;
}

/* Early AD80 DLL observations from post-boot-min/NOT/7A34(flag 0) images. */
static void
test_dll_early_observations (gconstpointer data)
{
  int kind = GPOINTER_TO_INT (data);
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult result;
  guint32 offset = 0;
  guint8 min_value = 255;

  frame_init (&frame, 128);
  if (kind == 0)
    fill_lcg_noise (frame.data);
  else if (kind == 2)
    fill_row_bands (frame.data);

  for (int i = 0; i < N; i++)
    if (frame.data[i] < min_value)
      min_value = frame.data[i];
  for (int i = 0; i < N; i++)
    frame.data[i] = (guint8) (frame.data[i] - min_value);
  g_assert_cmpint (egis0575_p_invert (&image, 0), ==, 0);
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, &offset), ==, 0);
  memcpy (original, frame.data, N);
  memset (&result, 0x5a, sizeof result);

  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  if (kind == 0)
    {
      g_assert_cmpint (result.quality, ==, 0);
      g_assert_cmpint (result.corner4, ==, 1);
      g_assert_cmpint (result.corner8, ==, 4);
    }
  else if (kind == 1)
    {
      g_assert_cmpint (result.quality, ==, 0);
      g_assert_cmpint (result.corner4, ==, 0);
      g_assert_cmpint (result.corner8, ==, 0);
      g_assert_cmpuint (result.mean, ==, 255);
    }
  else
    {
      g_assert_cmpint (result.quality, ==, 256);
      g_assert_cmpint (result.corner4, ==, 4);
      g_assert_cmpint (result.corner8, ==, 8);
    }
  g_assert_cmpmem (frame.data, N, original, N);
  assert_frame_guards (&frame);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_flat_levels (gconstpointer data)
{
  guint8 level = (guint8) GPOINTER_TO_UINT (data);
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult result;

  frame_init (&frame, level);
  memcpy (original, frame.data, N);
  memset (&result, 0x5a, sizeof result);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpint (result.corner4, ==, 0);
  g_assert_cmpint (result.corner8, ==, 0);
  g_assert_cmpuint (result.mean, ==, level);
  g_assert_cmpmem (frame.data, N, original, N);
  assert_frame_guards (&frame);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_direction_gate_and_oblique (void)
{
  GuardedFrame frame;
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult result;

  /* Horizontal stripes produce direction 0 on every tile: v45 = 45 >= 30 -> quality 0. */
  frame_init (&frame, 0);
  fill_horizontal_stripes (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpint (result.corner4, ==, 4);
  g_assert_cmpint (result.corner8, ==, 8);
  g_assert_cmpuint (result.mean, ==, 119);
  g_assert_cmpuint (live_allocations, ==, 0);

  /* Direct AD80 DLL goldens covering intermediate quality, dark corners, and edges. */
  fill_oblique (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 256);
  g_assert_cmpint (result.corner4, ==, 4);
  g_assert_cmpint (result.corner8, ==, 8);
  g_assert_cmpuint (result.mean, ==, 112);

  fill_modular (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 109);
  g_assert_cmpint (result.corner4, ==, 3);
  g_assert_cmpint (result.corner8, ==, 4);
  g_assert_cmpuint (result.mean, ==, 119);

  fill_dark_corners (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpint (result.corner4, ==, 4);
  g_assert_cmpint (result.corner8, ==, 4);
  g_assert_cmpuint (result.mean, ==, 159);

  fill_corner_contrast (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 256);
  g_assert_cmpint (result.corner4, ==, 3);
  g_assert_cmpint (result.corner8, ==, 7);
  g_assert_cmpuint (result.mean, ==, 120);

  fill_ramp (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpint (result.corner4, ==, 3);
  g_assert_cmpint (result.corner8, ==, 5);
  g_assert_cmpuint (result.mean, ==, 127);

  fill_lcg_noise (frame.data);
  g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.quality, ==, 0);
  g_assert_cmpint (result.corner4, ==, 1);
  g_assert_cmpint (result.corner8, ==, 1);
  g_assert_cmpuint (result.mean, ==, 128);

  assert_frame_guards (&frame);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_arguments_and_aliases (void)
{
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult result, before;

  frame_init (&frame, 111);
  memcpy (original, frame.data, N);
  memset (&result, 0xa5, sizeof result);
  memcpy (&before, &result, sizeof before);

  allocation_count = 0;
  g_assert_cmpint (egis0575_p_quality (NULL, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_quality (&image, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);

  Egis0575EImage bad_images[] = {
    { 0, H, frame.data },
    { W, 0, frame.data },
    { -1, H, frame.data },
    { W, -1, frame.data },
    { W - 1, H, frame.data },
    { W, H - 1, frame.data },
    { W + 1, H, frame.data },
    { H, W, frame.data },
    { W, H, NULL },
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad_images); i++)
    g_assert_cmpint (egis0575_p_quality (&bad_images[i], &result), ==, EGIS0575_P_ERROR_ARGUMENT);

  /* High-address wrap and descriptor/data/result aliases. */
  g_assert_cmpint (egis0575_p_quality ((void *) (UINTPTR_MAX & ~(uintptr_t) 7), &result), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_quality (&image, (void *) (UINTPTR_MAX & ~(uintptr_t) 7)), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_quality (&image, (void *) &image), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_quality (&image, (void *) frame.data), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_quality (&image, (void *) (frame.data + N - 4)), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  {
    Egis0575EImage self_aliased = { W, H, (guint8 *) &self_aliased };

    g_assert_cmpint (egis0575_p_quality (&self_aliased, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  }

  g_assert_cmpuint (allocation_count, ==, 0);
  g_assert_cmpuint (live_allocations, ==, 0);
  g_assert_cmpmem (frame.data, N, original, N);
  g_assert_cmpmem (&result, sizeof result, &before, sizeof before);
  assert_frame_guards (&frame);
}

static void
test_allocation_failures (void)
{
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult expected, result, saved;

  for (int bright = 0; bright < 2; bright++)
    {
      guint allocations;

      frame_init (&frame, 250);
      if (!bright)
        fill_oblique (frame.data);
      memcpy (original, frame.data, N);
      g_assert_cmpint (run_quality (&image, &expected), ==, EGIS0575_P_OK);
      allocations = allocation_count;
      g_assert_cmpuint (allocations, >, 0);
      g_assert_cmpuint (live_allocations, ==, 0);
      for (guint fail_at = 1; fail_at <= allocations; fail_at++)
        {
          guint wipes = workspace_wipes;

          memset (&result, 0xa5, sizeof result);
          memcpy (&saved, &result, sizeof saved);
          allocation_fail_at = fail_at;
          g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_ERROR_ALLOCATION);
          allocation_fail_at = 0;
          g_assert_cmpuint (allocation_count, ==, fail_at);
          g_assert_cmpuint (workspace_wipes, ==, wipes + (fail_at > 1));
          g_assert_cmpuint (live_allocations, ==, 0);
          g_assert_cmpmem (frame.data, N, original, N);
          g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
          assert_frame_guards (&frame);
          /* Clean recovery on immediate retry. */
          g_assert_cmpint (run_quality (&image, &result), ==, EGIS0575_P_OK);
          g_assert_cmpmem (&result, sizeof result, &expected, sizeof expected);
          g_assert_cmpuint (live_allocations, ==, 0);
        }
    }
}

static void
test_profile_measured_composition (void)
{
  static const struct
  {
    Egis0575PProfile profile;
    int kind;
    int32_t background_control;
    guint8 fill_mean;
    guint8 padding;
  } cases[] = {
    { EGIS0575_P_PROFILE_CAPTURE_SELECTED, 0, 0, 0, 0 },
    { EGIS0575_P_PROFILE_CAPTURE_SELECTED, 2, 1, 255, 1 },
    { EGIS0575_P_PROFILE_BOOT, 0, 0, 0, 0 },
    { EGIS0575_P_PROFILE_BOOT, 2, 0, 128, 255 },
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GuardedFrame measured_frame, manual_frame, mid_frame, cal_frame;
      Egis0575EImage measured_img = { W, H, measured_frame.data };
      Egis0575EImage manual_img = { W, H, manual_frame.data };
      Egis0575EImage mid_img = { W, H, mid_frame.data };
      Egis0575PProfileInputs inputs = { 0 };
      Egis0575PQualityResult q_measured, q_manual;
      Egis0575PProfileResult r_measured, r_manual;

      frame_init (&measured_frame, 128);
      if (cases[i].kind == 0)
        fill_lcg_noise (measured_frame.data);
      else if (cases[i].kind == 2)
        fill_row_bands (measured_frame.data);
      frame_init (&manual_frame, 0);
      memcpy (manual_frame.data, measured_frame.data, N);
      frame_init (&mid_frame, 0);
      memcpy (mid_frame.data, measured_frame.data, N);
      frame_init (&cal_frame, 0);
      cal_frame.data[10 * W + 23] = 1;
      cal_frame.data[20 * W + 76] = 2;

      /* Compute midpoint image manually, then AD80 quality. */
      if (cases[i].profile == EGIS0575_P_PROFILE_CAPTURE_SELECTED)
        {
          Egis0575PStatistics stats;

          g_assert_cmpint (egis0575_p_subtract_minimum (&mid_img, cal_frame.data, N,
                                                        cases[i].fill_mean, &stats), ==, 0);
        }
      else
        {
          guint8 minimum = 255;

          for (int k = 0; k < N; k++)
            if (mid_frame.data[k] < minimum)
              minimum = mid_frame.data[k];
          for (int k = 0; k < N; k++)
            mid_frame.data[k] = (guint8) (mid_frame.data[k] - minimum);
        }
      g_assert_cmpint (egis0575_p_invert (&mid_img, 0), ==, 0);
      if (cases[i].background_control == 0)
        {
          guint32 corner_offset;

          g_assert_cmpint (egis0575_p_normalize_corners (&mid_img, 0, &corner_offset), ==, 0);
        }
      g_assert_cmpint (egis0575_p_quality (&mid_img, &q_manual), ==, 0);

      inputs.profile = cases[i].profile;
      inputs.cal_mask = cal_frame.data;
      inputs.cal_length = N;
      inputs.fill_mean = cases[i].fill_mean;
      inputs.repair_padding = cases[i].padding;
      inputs.background_control = cases[i].background_control;
      inputs.quality = q_manual.quality;
      g_assert_cmpint (egis0575_p_profile_apply (&manual_img, &inputs, &r_manual), ==, 0);

      inputs.quality = 0;
      memset (&q_measured, 0xa5, sizeof q_measured);
      memset (&r_measured, 0xa5, sizeof r_measured);
      g_assert_cmpint (egis0575_p_profile_apply_measured (&measured_img, &inputs,
                                                          &q_measured, &r_measured), ==, 0);
      g_assert_cmpmem (&q_measured, sizeof q_measured, &q_manual, sizeof q_manual);
      g_assert_cmpmem (&r_measured, sizeof r_measured, &r_manual, sizeof r_manual);
      g_assert_cmpmem (measured_frame.data, N, manual_frame.data, N);
      assert_frame_guards (&measured_frame);
      assert_frame_guards (&cal_frame);

      /* Also accept quality_out == NULL, and reject nonzero inputs.quality. */
      memcpy (measured_frame.data, manual_frame.data, N);
      inputs.quality = 1;
      g_assert_cmpint (egis0575_p_profile_apply_measured (&measured_img, &inputs,
                                                          NULL, &r_measured), ==,
                       EGIS0575_P_ERROR_ARGUMENT);
      inputs.quality = 0;
      g_assert_cmpint (egis0575_p_profile_apply_measured (&measured_img, &inputs,
                                                          NULL, &r_measured), ==, 0);
      g_assert_cmpuint (live_allocations, ==, 0);
    }
}

static void
test_vdm_finger_check (void)
{
  GuardedFrame frame;
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PQualityResult q, q_before;
  int present = -1;

  /* Clean/flat VDM (quality == 0 <= 185) reports no finger present. */
  frame_init (&frame, 128);
  memset (&q, 0xa5, sizeof q);
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, &q, &present), ==, EGIS0575_P_OK);
  g_assert_cmpint (present, ==, 0);
  g_assert_cmpint (q.quality, <=, EGIS0575_P_VDM_FINGER_THRESHOLD);
  assert_frame_guards (&frame);

  /* High-coherence textured frame (quality == 256 > 185) reports finger present. */
  fill_corner_contrast (frame.data);
  present = -1;
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, &q, &present), ==, EGIS0575_P_OK);
  g_assert_cmpint (present, ==, 1);
  g_assert_cmpint (q.quality, >, EGIS0575_P_VDM_FINGER_THRESHOLD);
  /* quality_out == NULL is accepted. */
  present = -1;
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, NULL, &present), ==, EGIS0575_P_OK);
  g_assert_cmpint (present, ==, 1);
  assert_frame_guards (&frame);

  /* Invalid arguments / aliases leave caller outputs untouched. */
  memset (&q, 0x5a, sizeof q);
  memcpy (&q_before, &q, sizeof q_before);
  present = 77;
  g_assert_cmpint (egis0575_p_vdm_finger_check (NULL, &q, &present), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, &q, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, (void *) &present, &present), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, &q, (int *) frame.data), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpmem (&q, sizeof q, &q_before, sizeof q_before);
  g_assert_cmpint (present, ==, 77);

  /* Allocation failure leaves caller outputs untouched and leaks nothing. */
  allocation_count = 0;
  allocation_fail_at = 1;
  g_assert_cmpint (egis0575_p_vdm_finger_check (&image, &q, &present), ==,
                   EGIS0575_P_ERROR_ALLOCATION);
  allocation_fail_at = 0;
  g_assert_cmpmem (&q, sizeof q, &q_before, sizeof q_before);
  g_assert_cmpint (present, ==, 77);
  g_assert_cmpuint (live_allocations, ==, 0);
}

int
main (int argc, char **argv)
{
  static const guint8 flat_levels[] = { 0, 1, 128, 244, 245, 255 };

  g_test_init (&argc, &argv, NULL);
  g_test_add_data_func ("/egis0575/preprocess/quality/dll-observed/noise", GINT_TO_POINTER (0),
                        test_dll_early_observations);
  g_test_add_data_func ("/egis0575/preprocess/quality/dll-observed/mid", GINT_TO_POINTER (1),
                        test_dll_early_observations);
  g_test_add_data_func ("/egis0575/preprocess/quality/dll-observed/bands", GINT_TO_POINTER (2),
                        test_dll_early_observations);
  for (guint i = 0; i < G_N_ELEMENTS (flat_levels); i++)
    {
      gchar *path = g_strdup_printf ("/egis0575/preprocess/quality/flat/%u", flat_levels[i]);

      g_test_add_data_func (path, GUINT_TO_POINTER (flat_levels[i]), test_flat_levels);
      g_free (path);
    }
  g_test_add_func ("/egis0575/preprocess/quality/direction-gate-and-oblique",
                   test_direction_gate_and_oblique);
  g_test_add_func ("/egis0575/preprocess/quality/arguments-and-aliases",
                   test_arguments_and_aliases);
  g_test_add_func ("/egis0575/preprocess/quality/allocation-failures",
                   test_allocation_failures);
  g_test_add_func ("/egis0575/preprocess/quality/profile-measured-composition",
                   test_profile_measured_composition);
  g_test_add_func ("/egis0575/preprocess/quality/vdm-finger-check",
                   test_vdm_finger_check);
  return g_test_run ();
}
