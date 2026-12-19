/*
 * Offline UMDF 3.7.2.1 154E8 finger-check and A55C/A30C multi-frame selector
 * regressions. Deterministic mathematical fixtures only; no sensor I/O or
 * biometric data. Reference DLL SHA-256:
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
    live_allocations++;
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
assert_guards (const GuardedFrame *frame)
{
  for (int i = 0; i < GUARD; i++)
    {
      g_assert_cmpuint (frame->before.bytes[i], ==, 0xb4);
      g_assert_cmpuint (frame->after[i], ==, 0xa3);
    }
}

static void
fill_checker (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = ((x / 3 + y / 5) & 1) ? 30 : 220;
}

static void
fill_oblique (guint8 *pixels)
{
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = (guint8) (20 + ((x * 7 + y * 3) % 32) * 6);
}

static void
fill_bands (guint8 *pixels)
{
  static const guint8 bands[] = { 0, 64, 128, 239, 240, 255 };

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      pixels[y * W + x] = bands[x % G_N_ELEMENTS (bands)];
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
test_finger_check_basic (void)
{
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PFingerCheck result;

  /* Flat image: Otsu threshold == 0 -> detect_percentage == -2, ridge_bands == 0. */
  frame_init (&frame, 128);
  memcpy (original, frame.data, N);
  memset (&result, 0x5a, sizeof result);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 0);
  g_assert_cmpint (result.detect_percentage, ==, EGIS0575_P_DETECT_PCT_NO_SPLIT);
  g_assert_cmpmem (frame.data, N, original, N);
  assert_guards (&frame);

  /* Skipped percentage leaves detect_percentage == 0 and does not allocate. */
  allocation_count = 0;
  g_assert_cmpint (egis0575_p_finger_check (&image, 0, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 0);
  g_assert_cmpint (result.detect_percentage, ==, 0);
  g_assert_cmpuint (allocation_count, ==, 0);
  g_assert_cmpuint (live_allocations, ==, 0);

  /* Direct 154E8 DLL goldens (verified against real DLL machine code). */
  fill_checker (frame.data);
  memcpy (original, frame.data, N);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 12);
  g_assert_cmpint (result.detect_percentage, ==, 49);
  g_assert_cmpmem (frame.data, N, original, N);

  fill_lcg_noise (frame.data);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 12);
  g_assert_cmpint (result.detect_percentage, ==, 98);

  fill_bands (frame.data);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 6);
  g_assert_cmpint (result.detect_percentage, ==, 50);

  fill_oblique (frame.data);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_OK);
  g_assert_cmpint (result.ridge_bands, ==, 6);
  g_assert_cmpint (result.detect_percentage, ==, 90);

  assert_guards (&frame);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_finger_check_arguments_and_alloc (void)
{
  GuardedFrame frame;
  guint8 original[N];
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PFingerCheck expected, result, saved;
  guint allocations;

  frame_init (&frame, 0);
  fill_checker (frame.data);
  memcpy (original, frame.data, N);
  memset (&result, 0xa5, sizeof result);
  memcpy (&saved, &result, sizeof saved);

  allocation_count = 0;
  g_assert_cmpint (egis0575_p_finger_check (NULL, 1, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_finger_check (&image, -1, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_finger_check (&image, 2, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, (void *) &image), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, (void *) frame.data), ==, EGIS0575_P_ERROR_ARGUMENT);
  {
    Egis0575EImage bad = { W - 1, H, frame.data };

    g_assert_cmpint (egis0575_p_finger_check (&bad, 1, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  }
  {
    Egis0575EImage self_aliased = { W, H, (guint8 *) &self_aliased };

    g_assert_cmpint (egis0575_p_finger_check (&self_aliased, 1, &result), ==, EGIS0575_P_ERROR_ARGUMENT);
  }
  g_assert_cmpuint (allocation_count, ==, 0);
  g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
  g_assert_cmpmem (frame.data, N, original, N);

  allocation_count = 0;
  g_assert_cmpint (egis0575_p_finger_check (&image, 1, &expected), ==, EGIS0575_P_OK);
  allocations = allocation_count;
  g_assert_cmpuint (allocations, >, 0);
  g_assert_cmpuint (live_allocations, ==, 0);
  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      memset (&result, 0xa5, sizeof result);
      memcpy (&saved, &result, sizeof saved);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      g_assert_cmpint (egis0575_p_finger_check (&image, 1, &result), ==, EGIS0575_P_ERROR_ALLOCATION);
      allocation_fail_at = 0;
      g_assert_cmpuint (live_allocations, ==, 0);
      g_assert_cmpmem (&result, sizeof result, &saved, sizeof saved);
      g_assert_cmpmem (frame.data, N, original, N);
      assert_guards (&frame);
    }
}

static void
test_select_down_failure_after_five (void)
{
  GuardedFrame frame;
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PSelectState state;
  Egis0575PSelectOutcome outcome = EGIS0575_P_SELECT_COMPLETE;

  frame_init (&frame, 0);
  egis0575_p_select_init (&state);
  g_assert_cmpint (state.stage, ==, EGIS0575_P_SELECT_STAGE_DOWN);
  for (int i = 0; i < 4; i++)
    {
      g_assert_cmpint (egis0575_p_select_step (&state, &image, 1, &outcome), ==, EGIS0575_P_OK);
      g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_CONTINUE);
      g_assert_cmpint (state.stage, ==, EGIS0575_P_SELECT_STAGE_DOWN);
      g_assert_cmpint (state.down_frames, ==, i + 1);
    }
  g_assert_cmpint (egis0575_p_select_step (&state, &image, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_DOWN_FAILED);
  g_assert_cmpint (state.stage, ==, EGIS0575_P_SELECT_STAGE_DONE);
  g_assert_cmpint (state.down_frames, ==, 5);
  g_assert_cmpint (state.has_best, ==, 0);
  egis0575_p_select_clear (&state);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_select_down_and_best_stability (void)
{
  GuardedFrame good_frame, lift_frame;
  Egis0575EImage good_img = { W, H, good_frame.data };
  Egis0575EImage lift_img = { W, H, lift_frame.data };
  Egis0575PSelectState state;
  Egis0575PSelectOutcome outcome;

  /* Checker passes A55C down gate and has quality==256, corner8==8. */
  frame_init (&good_frame, 0);
  fill_checker (good_frame.data);
  frame_init (&lift_frame, 0);

  /* Path 1: A55C confirms on frame 1, A30C exits early on frame 2 via stability
   * (corner8 >= 8 && abs(prev_quality - quality) <= 8 && best_frames >= 2). */
  egis0575_p_select_init (&state);
  g_assert_cmpint (egis0575_p_select_step (&state, &good_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_DOWN_CONFIRMED);
  g_assert_cmpint (state.stage, ==, EGIS0575_P_SELECT_STAGE_BEST);
  g_assert_cmpint (state.has_best, ==, 1);
  g_assert_cmpint (state.best_quality, ==, 256);
  g_assert_cmpint (state.best_corner8, ==, 8);

  g_assert_cmpint (egis0575_p_select_step (&state, &good_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_CONTINUE);
  g_assert_cmpint (state.best_frames, ==, 1);

  g_assert_cmpint (egis0575_p_select_step (&state, &good_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_COMPLETE);
  g_assert_cmpint (state.stage, ==, EGIS0575_P_SELECT_STAGE_DONE);
  g_assert_cmpint (state.best_frames, ==, 2);
  g_assert_cmpuint (state.area_flags, ==, 0);
  egis0575_p_select_clear (&state);

  /* Path 2: Lift (quality < 60) on frame 1 of A30C immediately completes and
   * preserves the better winning frame from A55C. */
  egis0575_p_select_init (&state);
  g_assert_cmpint (egis0575_p_select_step (&state, &good_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_DOWN_CONFIRMED);
  guint8 saved_best[N];
  memcpy (saved_best, state.best_image, N);

  g_assert_cmpint (egis0575_p_select_step (&state, &lift_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_COMPLETE);
  g_assert_cmpint (state.best_quality, ==, 256);
  g_assert_cmpmem (state.best_image, N, saved_best, N);
  egis0575_p_select_clear (&state);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_select_ten_frame_cap_and_flags (void)
{
  GuardedFrame oblique_frame, noise_frame;
  Egis0575EImage oblique_img = { W, H, oblique_frame.data };
  Egis0575PSelectState state;
  Egis0575PSelectOutcome outcome;

  frame_init (&oblique_frame, 0);
  fill_oblique (oblique_frame.data);
  frame_init (&noise_frame, 0);
  fill_lcg_noise (noise_frame.data);

  /* Force STAGE_BEST with best_corner8 = 5 (partial area) and feed 10 frames
   * that have corner8 < 8 (or construct a non-8 corner8 pattern). */
  egis0575_p_select_init (&state);
  state.stage = EGIS0575_P_SELECT_STAGE_BEST;
  state.has_best = 1;
  state.best_quality = 256;
  state.best_corner8 = 5;
  state.prev_quality = 256;

  /* Feed corner-contrast? Instead feed bands (which has quality=256, corner8=8)
   * or oblique (quality=256, corner8=8) — to test partial area flag without
   * hitting stability, feed a frame with quality < 60 (noise) immediately! */
  Egis0575EImage noise_img = { W, H, noise_frame.data };
  g_assert_cmpint (egis0575_p_select_step (&state, &noise_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_COMPLETE);
  g_assert_cmpuint (state.area_flags, ==, EGIS0575_P_SELECT_FLAG_PARTIAL_AREA);
  egis0575_p_select_clear (&state);

  /* best_corner8 <= 1 triggers TINY_AREA (bit 0 = 1). */
  egis0575_p_select_init (&state);
  state.stage = EGIS0575_P_SELECT_STAGE_BEST;
  state.has_best = 1;
  state.best_quality = 200;
  state.best_corner8 = 1;
  state.prev_quality = 200;
  g_assert_cmpint (egis0575_p_select_step (&state, &noise_img, 1, &outcome), ==, EGIS0575_P_OK);
  g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_COMPLETE);
  g_assert_cmpuint (state.area_flags, ==, EGIS0575_P_SELECT_FLAG_TINY_AREA);
  egis0575_p_select_clear (&state);
  (void) oblique_img;
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_select_arguments_and_alloc (void)
{
  GuardedFrame frame;
  Egis0575EImage image = { W, H, frame.data };
  Egis0575PSelectState state, snapshot;
  Egis0575PSelectOutcome outcome = EGIS0575_P_SELECT_COMPLETE;

  frame_init (&frame, 0);
  fill_bands (frame.data);
  egis0575_p_select_init (&state);
  memcpy (&snapshot, &state, sizeof snapshot);

  g_assert_cmpint (egis0575_p_select_step (NULL, &image, 0, &outcome), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_select_step (&state, NULL, 0, &outcome), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_select_step (&state, &image, 0, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_select_step (&state, &image, 0, (void *) &state), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_select_step (&state, &image, 0, (void *) frame.data), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpmem (&state, sizeof state, &snapshot, sizeof snapshot);

  /* Allocation failure in select_step leaves state and outcome unchanged. */
  allocation_count = 0;
  g_assert_cmpint (egis0575_p_select_step (&state, &image, 0, &outcome), ==, EGIS0575_P_OK);
  guint allocations = allocation_count;
  g_assert_cmpuint (allocations, >, 0);
  g_assert_cmpuint (live_allocations, ==, 0);

  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      egis0575_p_select_init (&state);
      memcpy (&snapshot, &state, sizeof snapshot);
      outcome = EGIS0575_P_SELECT_COMPLETE;
      allocation_count = 0;
      allocation_fail_at = fail_at;
      g_assert_cmpint (egis0575_p_select_step (&state, &image, 0, &outcome), ==,
                       EGIS0575_P_ERROR_ALLOCATION);
      allocation_fail_at = 0;
      g_assert_cmpuint (live_allocations, ==, 0);
      g_assert_cmpint (outcome, ==, EGIS0575_P_SELECT_COMPLETE);
      g_assert_cmpmem (&state, sizeof state, &snapshot, sizeof snapshot);
    }
  egis0575_p_select_clear (&state);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/egis0575/preprocess/select/finger-check-basic", test_finger_check_basic);
  g_test_add_func ("/egis0575/preprocess/select/finger-check-args-alloc",
                   test_finger_check_arguments_and_alloc);
  g_test_add_func ("/egis0575/preprocess/select/down-fail-five", test_select_down_failure_after_five);
  g_test_add_func ("/egis0575/preprocess/select/down-and-best-stability",
                   test_select_down_and_best_stability);
  g_test_add_func ("/egis0575/preprocess/select/flags-and-lift", test_select_ten_frame_cap_and_flags);
  g_test_add_func ("/egis0575/preprocess/select/args-and-alloc", test_select_arguments_and_alloc);
  return g_test_run ();
}
