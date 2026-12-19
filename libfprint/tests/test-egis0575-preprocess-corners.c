/*
 * Offline 7A34 corner-stage regressions use deterministic mathematical images.
 * reference_* helpers are independent C arithmetic, not a native-DLL oracle.
 * The two dll-golden/noise tests use actual synthetic-only Windows 3.7.2.1
 * oracle observations supplied by the coordinator, on EgisTouchFP0575.dll:
 * SHA-256 1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b.
 * Both noise cases pin recorded DLL scalar and full-image SHA-256 goldens.
 * The full-pixel clamp expectations are also checked independently in C.
 * This suite itself runs no DLL, sensor, private data or six-class model.
 * Windows RVAs and the static evidence are recorded in the algorithm source.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-preprocess.h"

#define R_W 160
#define R_H 80
#define R_N (R_W * R_H)
#define R_BW 10
#define R_BH 5
#define R_BN (R_BW * R_BH)

/* Link with --wrap=malloc/calloc/free, as the other pure-engine suites do.
 * GLib's shared-library allocations are not wrapped. Every direct stage
 * allocation is counted, failed in turn, and checked for a matching free. */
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

typedef struct
{
  guint8 plane[4][R_N];
} ReferenceWorkspace;

static int32_t
reference_i32 (uint32_t value)
{
  return value <= INT32_MAX ? (int32_t) value : -1 - (int32_t) (UINT32_MAX - value);
}

/* Compute Q10 interval weights directly, rather than calling the production
 * resampler or building its weight arrays. Native steps are sy=665/sx=659. */
static guint8
reference_sample (const guint8 *src, int stride, int position, int step)
{
  int index = position / 1024;
  int remaining = step;
  int first = 1024 - position % 1024;
  int sum = step / 2;

  while (remaining > 0)
    {
      int weight = MIN (remaining, first);

      sum += src[index * stride] * weight;
      remaining -= weight;
      index++;
      first = 1024;
    }
  return (guint8) (sum / step);
}

static void
reference_resample (const guint8 *raw, guint8 *out)
{
  guint8 vertical[EGIS0575_P_WIDTH * R_H];
  int step_y = (EGIS0575_P_HEIGHT * 1024) / R_H;
  int step_x = (EGIS0575_P_WIDTH * 1024) / R_W;

  g_assert_cmpint (step_y, ==, 665);
  g_assert_cmpint (step_x, ==, 659);
  for (int y = 0; y < R_H; y++)
    for (int x = 0; x < EGIS0575_P_WIDTH; x++)
      vertical[y * EGIS0575_P_WIDTH + x] =
        reference_sample (raw + x, EGIS0575_P_WIDTH, y * step_y, step_y);
  for (int y = 0; y < R_H; y++)
    for (int x = 0; x < R_W; x++)
      out[y * R_W + x] =
        reference_sample (vertical + y * EGIS0575_P_WIDTH, 1, x * step_x, step_x);
}

/* Deliberately use wide, direct vertical column sums followed by horizontal
 * sums, not the production integral image. No intermediate byte division. */
static void
reference_box (const guint8 *src, guint8 *dst, int radius)
{
  uint64_t columns[R_W];

  for (int y = 0; y < R_H; y++)
    {
      int y0 = MAX (0, y - radius);
      int y1 = MIN (R_H, y + radius + 1);

      memset (columns, 0, sizeof columns);
      for (int yy = y0; yy < y1; yy++)
        for (int x = 0; x < R_W; x++)
          columns[x] += src[yy * R_W + x];
      for (int x = 0; x < R_W; x++)
        {
          int x0 = MAX (0, x - radius);
          int x1 = MIN (R_W, x + radius + 1);
          uint64_t sum = 0;

          for (int xx = x0; xx < x1; xx++)
            sum += columns[xx];
          dst[y * R_W + x] = (guint8) (sum / ((x1 - x0) * (y1 - y0)));
        }
    }
}

static int32_t
reference_sar2 (int32_t value)
{
  return value / 4 - (value % 4 < 0);
}

/* Linear search contrasts the production binary search. */
static guint8
reference_root (uint32_t value)
{
  uint32_t root = 0;

  if (value >= 65025)
    return 255;
  while ((root + 1) * (root + 1) <= value)
    root++;
  if ((root + 1) * (root + 1) - value < value - root * root)
    root++;
  return (guint8) root;
}

/* Accumulate signed 64-bit tensors and pool first, then explicitly wrap once
 * to reproduce modulo-32 arithmetic independently of production's uint32
 * tile and pooling accumulators. This includes negative cross-tensor sums. */
static void
reference_coherence (const guint8 *src, guint8 scores[4])
{
  int64_t tensor[3][R_BN] = { { 0 } };
  guint8 coherence[R_BN];

  for (int y = 1; y < R_H - 1; y++)
    for (int x = 1; x < R_W - 1; x++)
      {
        int p = y * R_W + x;
        int block = (y / 16) * R_BW + x / 16;
        int gx = src[p - R_W + 1] - src[p - R_W - 1] +
                 4 * (src[p + 1] - src[p - 1]) +
                 src[p + R_W + 1] - src[p + R_W - 1];
        int gy = src[p + R_W - 1] - src[p - R_W - 1] +
                 4 * (src[p + R_W] - src[p - R_W]) +
                 src[p + R_W + 1] - src[p - R_W + 1];

        tensor[0][block] += (int64_t) gx * gx;
        tensor[1][block] += (int64_t) gy * gy;
        tensor[2][block] += (int64_t) gx * gy;
      }

  for (int y = 0; y < R_BH; y++)
    for (int x = 0; x < R_BW; x++)
      {
        int64_t sum[3] = { 0 };
        int32_t a, b, c, a36, b36, delta, total, cross, denominator;
        uint32_t value = 0;

        for (int yy = MAX (0, y - 1); yy <= MIN (R_BH - 1, y + 1); yy++)
          for (int xx = MAX (0, x - 1); xx <= MIN (R_BW - 1, x + 1); xx++)
            for (int k = 0; k < 3; k++)
              sum[k] += tensor[k][yy * R_BW + xx];
        a = reference_i32 ((uint32_t) sum[0] + 1152u) / 2304;
        b = reference_i32 ((uint32_t) sum[1] + 1152u) / 2304;
        c = reference_i32 ((uint32_t) sum[2] + 1152u) / 2304;
        a36 = a / 36;
        b36 = b / 36;
        delta = reference_sar2 (a36) - reference_sar2 (b36);
        total = reference_sar2 (a36) + reference_sar2 (b36);
        cross = 2 * reference_sar2 (c / 36);
        denominator = (int32_t) ((int64_t) total * total / 65025);
        if (a36 + b36 >= 2500 && denominator)
          value = (uint32_t) (((int64_t) delta * delta + (int64_t) cross * cross) /
                              denominator);
        coherence[y * R_BW + x] = reference_root (value);
      }
  scores[0] = coherence[0];
  scores[1] = coherence[9];
  scores[2] = coherence[40];
  scores[3] = coherence[49];
}

static void
reference_scores (const guint8 raw[EGIS0575_P_PIXELS], guint8 scores[4])
{
  ReferenceWorkspace *work = g_new (ReferenceWorkspace, 1);
  uint32_t sum = 0;

  reference_resample (raw, work->plane[0]);
  for (int i = 0; i < R_N; i++)
    sum += work->plane[0][i];
  if (sum / R_N >= 245)
    {
      scores[0] = work->plane[0][0];
      scores[1] = work->plane[0][9];
      scores[2] = work->plane[0][40];
      scores[3] = work->plane[0][49];
    }
  else
    {
      reference_box (work->plane[0], work->plane[1], 1);
      reference_box (work->plane[1], work->plane[2], 4);
      for (int i = 0; i < R_N; i++)
        work->plane[0][i] = (guint8) ABS ((int) work->plane[1][i] - work->plane[2][i]);
      reference_box (work->plane[0], work->plane[3], 64);
      for (int i = 0; i < R_N; i++)
        {
          int lower = MAX (0, work->plane[2][i] - work->plane[3][i]);
          int upper = MIN (255, work->plane[2][i] + work->plane[3][i]);
          int value = work->plane[1][i];

          if (lower != upper)
            value = value <= lower ? 0 : value >= upper ? 255 :
                    255 * (value - lower) / (upper - lower);
          work->plane[2][i] = (guint8) value;
        }
      reference_box (work->plane[2], work->plane[0], 1);
      reference_coherence (work->plane[0], scores);
    }
  g_free (work);
}

static uint32_t
reference_normalize (const guint8 raw[EGIS0575_P_PIXELS], const guint8 scores[4],
                     int32_t black_flag, guint8 out[EGIS0575_P_PIXELS])
{
  uint32_t low_sum = 0, high_sum = 0, low_count = 0, high_count = 0;
  int adjustment;
  uint32_t magnitude;

  memcpy (out, raw, EGIS0575_P_PIXELS);
  for (int i = 0; i < 4; i++)
    {
      uint32_t sum = 0;
      int start_x = i % 2 ? EGIS0575_P_WIDTH - 8 : 0;
      int start_y = i / 2 ? EGIS0575_P_HEIGHT - 8 : 0;

      for (int y = start_y; y < start_y + 8; y++)
        for (int x = start_x; x < start_x + 8; x++)
          sum += raw[y * EGIS0575_P_WIDTH + x];
      if (scores[i] < 60)
        {
          low_sum += sum;
          low_count += 64;
        }
      else if (scores[i] > 120)
        {
          high_sum += sum;
          high_count += 64;
        }
    }
  if (!low_count)
    return 0;
  int low = (int) (low_sum / low_count);
  int high = high_count ? (int) (high_sum / high_count) : 0;

  if (!black_flag)
    {
      if (low < high)
        return 0;
      adjustment = 255 - low;
      magnitude = (uint32_t) adjustment;
    }
  else
    {
      if (high > 0 && low > high)
        return 0;
      adjustment = -low;
      magnitude = (uint32_t) low;
    }
  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    out[i] = (guint8) CLAMP (raw[i] + adjustment, 0, 255);
  return magnitude;
}

typedef enum
{
  FIXTURE_NOISE,
  FIXTURE_RAMP,
  FIXTURE_MODULAR,
  FIXTURE_OBLIQUE,
  FIXTURE_VERTICAL,
  FIXTURE_CHECKER,
  FIXTURE_STEP,
  FIXTURE_LOW_CONTRAST,
  FIXTURE_ASYMMETRIC,
  FIXTURE_NEAR_WHITE,
} FixtureKind;

typedef struct
{
  const char *name;
  FixtureKind kind;
  guint32     seed;
} Fixture;

static const Fixture fixtures[] = {
  { "noise-1", FIXTURE_NOISE, 1 },
  { "noise-12345", FIXTURE_NOISE, 12345 },
  { "noise-wrapped-seed", FIXTURE_NOISE, 0xdeadbeef },
  { "wrapped-ramp", FIXTURE_RAMP, 1 },
  { "modular", FIXTURE_MODULAR, 1 },
  { "oblique", FIXTURE_OBLIQUE, 1 },
  { "vertical-five", FIXTURE_VERTICAL, 5 },
  { "checker-three", FIXTURE_CHECKER, 3 },
  { "step", FIXTURE_STEP, 1 },
  { "low-contrast", FIXTURE_LOW_CONTRAST, 12345 },
  { "asymmetric", FIXTURE_ASYMMETRIC, 12345 },
  { "near-white-mean-below-245", FIXTURE_NEAR_WHITE, 1 },
};

static void
fill_fixture (guint8 raw[EGIS0575_P_PIXELS], const Fixture *fixture)
{
  guint32 state = fixture->seed;

  for (int y = 0; y < EGIS0575_P_HEIGHT; y++)
    for (int x = 0; x < EGIS0575_P_WIDTH; x++)
      {
        guint8 value = 0;

        state = 1103515245u * state + 12345u;
        switch (fixture->kind)
          {
          case FIXTURE_NOISE:
            value = (state >> 16) & 255;
            break;
          case FIXTURE_RAMP:
            value = (2 * x + 3 * y) & 255;
            break;
          case FIXTURE_MODULAR:
            value = 30 + (x * x + y * y + 3 * x * y) % 180;
            break;
          case FIXTURE_OBLIQUE:
            value = 20 + ((7 * x + 3 * y) % 32) * 6;
            break;
          case FIXTURE_VERTICAL:
            value = 20 + (x % 5) * 42;
            break;
          case FIXTURE_CHECKER:
            value = ((x / 3 + y / 3) & 1) ? 255 : 0;
            break;
          case FIXTURE_STEP:
            value = x < EGIS0575_P_WIDTH / 2 ? 0 : 255;
            break;
          case FIXTURE_LOW_CONTRAST:
            value = 128 + ((state >> 16) & 3);
            break;
          case FIXTURE_ASYMMETRIC:
            value = x < 30 ? 20 + ((x * 7 + y * 3) % 32) * 6 :
                    y < 20 ? (int) ((state >> 16) & 255) : (x * x + y * 11) & 255;
            break;
          case FIXTURE_NEAR_WHITE:
            value = x == EGIS0575_P_WIDTH - 1 && y == EGIS0575_P_HEIGHT - 1 ? 0 : 245;
            break;
          }
        raw[y * EGIS0575_P_WIDTH + x] = value;
      }
}

static void
test_flat_scores (void)
{
  guint8 raw[EGIS0575_P_PIXELS];
  guint8 original[sizeof raw];
  guint8 scores[4];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  for (int value = 0; value < 256; value++)
    {
      guint8 expected[4];

      memset (raw, value, sizeof raw);
      memcpy (original, raw, sizeof raw);
      memset (scores, 0xa5, sizeof scores);
      memset (expected, value < 245 ? 0 : value, sizeof expected);
      g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
      g_assert_cmpmem (scores, sizeof scores, expected, sizeof expected);
      g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
      for (int black_flag = 0; black_flag < 2; black_flag++)
        {
          uint32_t offset = 0xdeadbeef;
          uint32_t expected_offset = value >= 245 ? 0 : black_flag ? value : 255 - value;
          int output_value = value >= 245 ? value : black_flag ? 0 : 255;

          memcpy (raw, original, sizeof raw);
          g_assert_cmpint (egis0575_p_normalize_corners (&image, black_flag, &offset), ==,
                           EGIS0575_P_OK);
          g_assert_cmpuint (offset, ==, expected_offset);
          for (gsize i = 0; i < sizeof raw; i++)
            g_assert_cmpuint (raw[i], ==, output_value);
        }
      g_assert_cmpuint (live_allocations, ==, 0);
    }
}

static void
test_reference (gconstpointer data)
{
  const Fixture *fixture = data;
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected_image[sizeof raw];
  guint8 expected_scores[4], scores[4];
  static const int32_t flags[] = { 0, 1, INT32_MIN };
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  fill_fixture (raw, fixture);
  memcpy (original, raw, sizeof raw);
  reference_scores (raw, expected_scores);
  g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
  g_assert_cmpmem (scores, sizeof scores, expected_scores, sizeof expected_scores);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
  g_test_message ("%s scores %u/%u/%u/%u", fixture->name,
                  scores[0], scores[1], scores[2], scores[3]);
  for (guint i = 0; i < G_N_ELEMENTS (flags); i++)
    {
      uint32_t offset = 0xdeadbeef;
      uint32_t expected_offset = reference_normalize (original, expected_scores, flags[i], expected_image);

      memcpy (raw, original, sizeof raw);
      g_assert_cmpint (egis0575_p_normalize_corners (&image, flags[i], &offset), ==, EGIS0575_P_OK);
      g_assert_cmpuint (offset, ==, expected_offset);
      g_assert_cmpmem (raw, sizeof raw, expected_image, sizeof expected_image);
      g_assert_cmpuint (live_allocations, ==, 0);
    }
}

/* A nearly-white image takes 138A0's no-mode-3-copy branch. Patch both source
 * rows/columns covered by the four exact Q10 samples. The score bytes are then
 * precisely controllable, although the means still come from physical 8x8
 * corners of the raw image, not these four source-column patches. */
static void
fill_bright_scores (guint8 raw[EGIS0575_P_PIXELS], const guint8 scores[4], guint8 bottom_right)
{
  static const int columns[4] = { 0, 5, 25, 31 };

  memset (raw, 255, EGIS0575_P_PIXELS);
  for (int corner = 0; corner < 4; corner++)
    for (int y = 0; y < 2; y++)
      for (int x = columns[corner]; x < columns[corner] + 2; x++)
        raw[y * EGIS0575_P_WIDTH + x] = scores[corner];
  for (int y = EGIS0575_P_HEIGHT - 8; y < EGIS0575_P_HEIGHT; y++)
    for (int x = EGIS0575_P_WIDTH - 8; x < EGIS0575_P_WIDTH; x++)
      raw[y * EGIS0575_P_WIDTH + x] = bottom_right;
}

static void
test_score_order_and_mean_gate (void)
{
  static const guint8 expected_scores[4] = { 0, 59, 120, 121 };
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected_image[sizeof raw];
  guint8 scores[4];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };
  uint32_t offset;

  fill_bright_scores (raw, expected_scores, 100);
  memcpy (original, raw, sizeof raw);
  g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
  g_assert_cmpmem (scores, sizeof scores, expected_scores, sizeof expected_scores);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);

  /* Low mean=(14516+16320)/128=240, high mean=100. White +15 is allowed;
   * black is suppressed because low>high>0. The return is a magnitude. */
  g_assert_cmpuint (reference_normalize (original, scores, 0, expected_image), ==, 15);
  offset = 0xdeadbeef;
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, &offset), ==, EGIS0575_P_OK);
  g_assert_cmpuint (offset, ==, 15);
  g_assert_cmpmem (raw, sizeof raw, expected_image, sizeof expected_image);
  memcpy (raw, original, sizeof raw);
  offset = 0xdeadbeef;
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 1, &offset), ==, EGIS0575_P_OK);
  g_assert_cmpuint (offset, ==, 0);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);

  /* With high mean=255 the white branch is suppressed, black applies -240. */
  fill_bright_scores (raw, expected_scores, 255);
  memcpy (original, raw, sizeof raw);
  offset = 0xdeadbeef;
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, &offset), ==, EGIS0575_P_OK);
  g_assert_cmpuint (offset, ==, 0);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
  g_assert_cmpuint (reference_normalize (original, expected_scores, -7, expected_image), ==, 240);
  offset = 0xdeadbeef;
  g_assert_cmpint (egis0575_p_normalize_corners (&image, -7, &offset), ==, EGIS0575_P_OK);
  g_assert_cmpuint (offset, ==, 240);
  g_assert_cmpmem (raw, sizeof raw, expected_image, sizeof expected_image);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_score_boundaries (void)
{
  static const struct
  {
    guint8 scores[4];
    guint32 white_offset;
    guint32 black_offset;
  } cases[] = {
    { { 59, 60, 120, 121 }, 25, 0 },
    { { 60, 60, 120, 121 }, 0, 0 },
    { { 59, 60, 120, 120 }, 25, 230 },
    { { 59, 59, 120, 121 }, 13, 0 },
  };
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected_image[sizeof raw], scores[4];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      fill_bright_scores (raw, cases[i].scores, 100);
      memcpy (original, raw, sizeof raw);
      g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
      g_assert_cmpmem (scores, sizeof scores, cases[i].scores, sizeof cases[i].scores);
      for (int black_flag = 0; black_flag < 2; black_flag++)
        {
          uint32_t offset = 0xdeadbeef;
          uint32_t expected = black_flag ? cases[i].black_offset : cases[i].white_offset;

          g_assert_cmpuint (reference_normalize (original, scores, black_flag, expected_image), ==, expected);
          memcpy (raw, original, sizeof raw);
          g_assert_cmpint (egis0575_p_normalize_corners (&image, black_flag, &offset), ==, EGIS0575_P_OK);
          g_assert_cmpuint (offset, ==, expected);
          g_assert_cmpmem (raw, sizeof raw, expected_image, sizeof expected_image);
        }
    }
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_argument_errors (void)
{
  union
  {
    Egis0575EImage descriptor;
    uint32_t alignment;
    guint8 raw[EGIS0575_P_PIXELS];
  } storage;
  guint8 original[sizeof storage.raw], scores[4] = { 1, 2, 3, 4 };
  static const guint8 original_scores[4] = { 1, 2, 3, 4 };
  uint32_t offset = 0xdeadbeef;
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, storage.raw };
  Egis0575EImage invalid[] = {
    { 0, EGIS0575_P_HEIGHT, storage.raw },
    { EGIS0575_P_WIDTH, 0, storage.raw },
    { 104, EGIS0575_P_HEIGHT, storage.raw },
    { EGIS0575_P_WIDTH, 53, storage.raw },
    { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, NULL },
  };

  memset (storage.raw, 128, sizeof storage.raw);
  memcpy (original, storage.raw, sizeof original);
  allocation_count = 0;
  g_assert_cmpint (egis0575_p_corner_scores (NULL, scores), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_corner_scores (&image, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_normalize_corners (NULL, 0, &offset), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, NULL), ==, EGIS0575_P_ERROR_ARGUMENT);
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      g_assert_cmpint (egis0575_p_corner_scores (&invalid[i], scores), ==, EGIS0575_P_ERROR_ARGUMENT);
      g_assert_cmpint (egis0575_p_normalize_corners (&invalid[i], 0, &offset), ==, EGIS0575_P_ERROR_ARGUMENT);
    }

  /* Aliases are rejected by the offline API, not attributed to the vendor. */
  g_assert_cmpint (egis0575_p_corner_scores (&image, storage.raw + 100), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_corner_scores (&image, (guint8 *) &image), ==, EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, &storage.alignment), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, (uint32_t *) &image.width), ==,
                   EGIS0575_P_ERROR_ARGUMENT);
  {
    Egis0575EImage self_aliased = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, (guint8 *) &self_aliased };

    g_assert_cmpint (egis0575_p_corner_scores (&self_aliased, scores), ==, EGIS0575_P_ERROR_ARGUMENT);
    g_assert_cmpint (egis0575_p_normalize_corners (&self_aliased, 0, &offset), ==, EGIS0575_P_ERROR_ARGUMENT);
  }
  g_assert_cmpuint (allocation_count, ==, 0);
  g_assert_cmpuint (live_allocations, ==, 0);
  g_assert_cmpint (image.width, ==, EGIS0575_P_WIDTH);
  g_assert_cmpint (image.height, ==, EGIS0575_P_HEIGHT);
  g_assert_true (image.data == storage.raw);
  g_assert_cmpuint (offset, ==, 0xdeadbeef);
  g_assert_cmpmem (scores, sizeof scores, original_scores, sizeof original_scores);
  g_assert_cmpmem (storage.raw, sizeof storage.raw, original, sizeof original);
}

static void
test_allocation_failures (void)
{
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], scores[4], expected_scores[4];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  for (int bright = 0; bright < 2; bright++)
    {
      guint allocations;

      if (bright)
        memset (raw, 255, sizeof raw);
      else
        fill_fixture (raw, &fixtures[5]);
      memcpy (original, raw, sizeof raw);
      allocation_count = 0;
      g_assert_cmpint (egis0575_p_corner_scores (&image, expected_scores), ==, EGIS0575_P_OK);
      allocations = allocation_count;
      g_assert_cmpuint (allocations, ==, 2);
      g_assert_cmpuint (live_allocations, ==, 0);
      for (guint fail_at = 1; fail_at <= allocations; fail_at++)
        {
          static const guint8 sentinel[4] = { 0xa5, 0xa5, 0xa5, 0xa5 };
          int status;

          memcpy (scores, sentinel, sizeof scores);
          allocation_count = 0;
          allocation_fail_at = fail_at;
          status = egis0575_p_corner_scores (&image, scores);
          allocation_fail_at = 0;
          g_assert_cmpint (status, ==, EGIS0575_P_ERROR_ALLOCATION);
          g_assert_cmpuint (allocation_count, ==, fail_at);
          g_assert_cmpmem (scores, sizeof scores, sentinel, sizeof sentinel);
          g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
          g_assert_cmpuint (live_allocations, ==, 0);
          for (int black_flag = 0; black_flag < 2; black_flag++)
            {
              uint32_t offset = 0xdeadbeef;

              allocation_count = 0;
              allocation_fail_at = fail_at;
              status = egis0575_p_normalize_corners (&image, black_flag, &offset);
              allocation_fail_at = 0;
              g_assert_cmpint (status, ==, EGIS0575_P_ERROR_ALLOCATION);
              g_assert_cmpuint (allocation_count, ==, fail_at);
              g_assert_cmpuint (offset, ==, 0xdeadbeef);
              g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
              g_assert_cmpuint (live_allocations, ==, 0);
            }
          g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
          g_assert_cmpmem (scores, sizeof scores, expected_scores, sizeof expected_scores);
          g_assert_cmpuint (live_allocations, ==, 0);
        }
    }
}

static void
test_repeated_calls (void)
{
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected_image[sizeof raw];
  guint8 scores[4], expected_scores[4];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  fill_fixture (original, &fixtures[4]);
  reference_scores (original, expected_scores);
  for (int iteration = 0; iteration < 64; iteration++)
    {
      uint32_t offset = 0xdeadbeef;
      int black_flag = iteration & 1;
      uint32_t expected_offset = reference_normalize (original, expected_scores, black_flag, expected_image);

      /* Alternate a different branch between repeated mathematical fixtures to
       * catch stale scratch, global state and unmatched frees. */
      memset (raw, 255, sizeof raw);
      g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
      for (int i = 0; i < 4; i++)
        g_assert_cmpuint (scores[i], ==, 255);
      memcpy (raw, original, sizeof raw);
      g_assert_cmpint (egis0575_p_corner_scores (&image, scores), ==, EGIS0575_P_OK);
      g_assert_cmpmem (scores, sizeof scores, expected_scores, sizeof expected_scores);
      g_assert_cmpint (egis0575_p_normalize_corners (&image, black_flag, &offset), ==, EGIS0575_P_OK);
      g_assert_cmpuint (offset, ==, expected_offset);
      g_assert_cmpmem (raw, sizeof raw, expected_image, sizeof expected_image);
      g_assert_cmpuint (live_allocations, ==, 0);
    }
}

/* Exact 103x52 row-major synthetic fixture used by the real 7A34 oracle.
 * These constants intentionally differ from the independent-reference LCG. */
static void
fill_dll_golden_noise (guint8 raw[EGIS0575_P_PIXELS])
{
  guint32 state = 0x0575c0deu;

  for (int i = 0; i < EGIS0575_P_PIXELS; i++)
    {
      state = 1664525u * state + 1013904223u;
      raw[i] = (guint8) (state >> 24);
    }
}

static void
test_dll_noise_white (void)
{
  static const char dll_image_sha256[] =
    "15611813c1dbe69bf75533fc67694d801563bf06ccac5b9ebffba0dc57b7a790";
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected[sizeof raw];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };
  guint32 sum = 0;
  guint8 minimum = 255, maximum = 0;
  uint32_t offset = 0xdeadbeef;
  g_autofree char *sha256 = NULL;

  fill_dll_golden_noise (raw);
  memcpy (original, raw, sizeof raw);
  memcpy (expected, original, sizeof expected);
  for (gsize i = 0; i < sizeof expected; i++)
    expected[i] = (guint8) MIN ((int) original[i] + 133, 255);

  g_assert_cmpuint (live_allocations, ==, 0);
  g_assert_cmpint (egis0575_p_normalize_corners (&image, 0, &offset), ==, EGIS0575_P_OK);
  g_assert_cmpuint (offset, ==, 133);
  g_assert_cmpmem (raw, sizeof raw, expected, sizeof expected);
  g_assert_cmpint (image.width, ==, EGIS0575_P_WIDTH);
  g_assert_cmpint (image.height, ==, EGIS0575_P_HEIGHT);
  g_assert_true (image.data == raw);
  for (gsize i = 0; i < sizeof raw; i++)
    {
      sum += raw[i];
      minimum = MIN (minimum, raw[i]);
      maximum = MAX (maximum, raw[i]);
    }
  g_assert_cmpuint (sum, ==, 1212201);
  g_assert_cmpuint (minimum, ==, 133);
  g_assert_cmpuint (maximum, ==, 255);
  sha256 = g_compute_checksum_for_data (G_CHECKSUM_SHA256, raw, sizeof raw);
  g_assert_cmpstr (sha256, ==, dll_image_sha256);
  g_assert_cmpuint (live_allocations, ==, 0);
}

static void
test_dll_noise_black (void)
{
  static const char dll_image_sha256[] =
    "e2b03c9c9798615af3ca7a2b394f653ba43dd28943e4df73709ceaded5995762";
  static const int32_t flags[] = { 1, -7, INT32_MIN };
  guint8 raw[EGIS0575_P_PIXELS], original[sizeof raw], expected[sizeof raw];
  Egis0575EImage image = { EGIS0575_P_WIDTH, EGIS0575_P_HEIGHT, raw };

  fill_dll_golden_noise (original);
  memcpy (expected, original, sizeof expected);
  for (gsize i = 0; i < sizeof expected; i++)
    expected[i] = (guint8) MAX ((int) original[i] - 122, 0);

  /* The real synthetic-only DLL oracle recorded offset 122 and the hash above
   * for the nonzero-flag branch. Keep the independently computed clamp(p-122)
   * pixels as well as that native full-image golden; do not derive one from
   * the other. All nonzero flags exercise the same 7A34 branch. */
  for (guint i = 0; i < G_N_ELEMENTS (flags); i++)
    {
      uint32_t offset = 0xdeadbeef;
      g_autofree char *sha256 = NULL;

      memcpy (raw, original, sizeof raw);
      g_assert_cmpuint (live_allocations, ==, 0);
      g_assert_cmpint (egis0575_p_normalize_corners (&image, flags[i], &offset), ==, EGIS0575_P_OK);
      g_assert_cmpuint (offset, ==, 122);
      g_assert_cmpmem (raw, sizeof raw, expected, sizeof expected);
      sha256 = g_compute_checksum_for_data (G_CHECKSUM_SHA256, raw, sizeof raw);
      g_assert_cmpstr (sha256, ==, dll_image_sha256);
      g_assert_cmpint (image.width, ==, EGIS0575_P_WIDTH);
      g_assert_cmpint (image.height, ==, EGIS0575_P_HEIGHT);
      g_assert_true (image.data == raw);
      g_assert_cmpuint (live_allocations, ==, 0);
    }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/egis0575/preprocess/corners/flat-scores", test_flat_scores);
  for (guint i = 0; i < G_N_ELEMENTS (fixtures); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/preprocess/corners/reference/%s", fixtures[i].name);

      g_test_add_data_func (path, &fixtures[i], test_reference);
    }
  g_test_add_func ("/egis0575/preprocess/corners/score-order-and-mean-gate", test_score_order_and_mean_gate);
  g_test_add_func ("/egis0575/preprocess/corners/score-boundaries", test_score_boundaries);
  g_test_add_func ("/egis0575/preprocess/corners/argument-errors", test_argument_errors);
  g_test_add_func ("/egis0575/preprocess/corners/allocation-failures", test_allocation_failures);
  g_test_add_func ("/egis0575/preprocess/corners/repeated-calls", test_repeated_calls);
  g_test_add_func ("/egis0575/preprocess/corners/dll-golden/noise-white", test_dll_noise_white);
  g_test_add_func ("/egis0575/preprocess/corners/dll-golden/noise-black", test_dll_noise_black);
  return g_test_run ();
}
