/*
 * Experimental image-type classifier regressions. All image inputs are
 * deterministic mathematical fixtures, NOT sensor frames or biometric data.
 * Golden statistics/classes/decisions were compared with the original pinned
 * EgisTouchFPEngine0575.dll using the synthetic-only Unicorn EngineDLL runner
 * in tools/egis0575-engine-oracle.py. Reference SHA-256 and RVAs are recorded
 * in egis0575-quality.c. Agreement is NOT production quality-gate validation.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-engine.h"
#include "../libfprint/drivers/egis0575/egis0575-quality.h"

/* Wrap direct engine/classifier allocations without faulting GLib's harness. */
static guint allocation_count, allocation_fail_at;

void *__real_malloc (size_t size);
void *__real_calloc (size_t count, size_t size);
void *__wrap_malloc (size_t size);
void *__wrap_calloc (size_t count, size_t size);

void *
__wrap_malloc (size_t size)
{
  if (++allocation_count == allocation_fail_at)
    return NULL;
  return __real_malloc (size);
}

void *
__wrap_calloc (size_t count, size_t size)
{
  if (++allocation_count == allocation_fail_at)
    return NULL;
  return __real_calloc (count, size);
}

typedef enum
{
  FIXTURE_NOISE,
  FIXTURE_RAMP,
  FIXTURE_MODULAR,
  FIXTURE_OBLIQUE,
  FIXTURE_THREE_LEVELS,
  FIXTURE_VERTICAL,
  FIXTURE_CLIPPED,
  FIXTURE_LOW_CONTRAST,
} FixtureKind;

typedef struct
{
  const char *name;
  FixtureKind kind;
  int         width, height;
  guint32     seed;
  int         image_type, model_class;
  int32_t     features[EGIS0575_Q_FEATURES];
  int         votes[EGIS0575_Q_CLASSES];
  int32_t     decisions[EGIS0575_Q_PAIRS];
  guint8      histogram[3];
} ImageGolden;

static const ImageGolden image_goldens[] = {
  {
    "raw-noise", FIXTURE_NOISE, 103, 52, 12345, 0, 0,
    { 0, 0, 0, 16938, -1, 0, 0, 147 }, { 5, 2, 2, 4, 2, 0 },
    { 1549894, 2869528, 2242286, 3122133, 7261168, 2714844, -692988, -1253011,
      444146, -398644, 2237656, 8755598, 2649091, 3660802, 6955650 },
    { 124, 76, 172 },
  },
  {
    "raw-wrapped-ramp", FIXTURE_RAMP, 103, 52, 1, 2, 2,
    { 0, 23, 62, 988, -1, 0, 0, 159 }, { 4, 3, 5, 0, 1, 2 },
    { 2310666, -1516913, 4199198, 3522949, 3550492, -6315298, 9508741, 4300287,
      3730465, 5761751, 5433024, 6073478, -4191212, -4538486, -3813621 },
    { 120, 61, 179 },
  },
  {
    "raw-modular-correction", FIXTURE_MODULAR, 103, 52, 1, 3, 0,
    { 126, 0, 0, 16483, 66, 119, 2, 142 }, { 5, 1, 1, 4, 3, 1 },
    { 3150182, 2184938, 473586, 748817, 3049068, 271096, -5196018, -4804271,
      -3986572, -1614066, -579124, 2899738, 2582765, 3712754, 7024916 },
    { 119, 83, 155 },
  },
  {
    "raw-oblique-grating", FIXTURE_OBLIQUE, 103, 52, 1, 3, 3,
    { 256, 0, 0, 25757, 100, 249, 4, 143 }, { 2, 0, 1, 5, 4, 3 },
    { 5793330, 1634121, -4321254, -2940815, -801848, -1295590, -12474581,
      -10836053, -10062317, -4019207, -3375256, -1309970, 2119130, 6364462, 8678457 },
    { 113, 72, 153 },
  },
  {
    "three-levels", FIXTURE_THREE_LEVELS, 176, 88, 1, 2, 2,
    { 0, 0, 100, 256, -1, 0, 0, 118 }, { 3, 4, 5, 0, 1, 2 },
    { -1575046, -1791127, 2949934, 2442653, 1159300, -498622, 13475983, 7094899,
      5959259, 6349161, 5172516, 3813026, -5627826, -8056042, -7414235 },
    { 90, 65, 180 },
  },
  {
    "vertical-grating", FIXTURE_VERTICAL, 176, 88, 4, 4, 4,
    { 256, 0, 0, 11898, 100, 236, 0, 143 }, { 2, 0, 1, 4, 5, 3 },
    { 2943470, 311718, -2357434, -4020675, -554544, -680496, -6387058,
      -8592063, -6762536, -2489878, -4807776, -1712706, -2190771, 761682, 8001900 },
    { 72, 46, 151 },
  },
  {
    "wrapped-ramp", FIXTURE_RAMP, 176, 88, 1, 5, 5,
    { 10, 22, 46, 2205, 100, 252, 0, 149 }, { 1, 1, 3, 1, 4, 5 },
    { 5341482, -3810071, -563914, -3391883, -4313228, -9151438, 1808275,
      -5119717, -5204709, 4194657, -1218488, -2876442, -8402134, -6714158, -1060039 },
    { 119, 59, 179 },
  },
  {
    "half-saturated-noise", FIXTURE_CLIPPED, 176, 88, 1, 1, 1,
    { 0, 0, 49, 5387, -1, 0, 0, 202 }, { 4, 5, 3, 0, 1, 2 },
    { -503534, 219265, 4828110, 3641389, 4523492, 807682, 7614543, 3293075,
      2775811, 3789305, 3723932, 6411002, -3155090, -3658546, -2160995 },
    { 119, 59, 179 },
  },
  {
    "raw-low-contrast", FIXTURE_LOW_CONTRAST, 103, 52, 1, 0, 0,
    { 0, 0, 0, 12519, -1, 0, 0, 176 }, { 5, 3, 3, 2, 2, 0 },
    { 868174, 2388814, 3618286, 3442485, 6896456, 2280696, 885914, -658231,
      589128, 420610, 2122164, 8227986, 1847761, 2104478, 5677000 },
    { 129, 128, 130 },
  },
};

static void
fill_fixture (guint8 *data, FixtureKind kind, int width, int height, guint32 seed)
{
  guint32 state = seed;

  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++)
      {
        guint8 value = 0;

        state = (1103515245u * state + 12345u) & 0x7fffffffu;
        switch (kind)
          {
          case FIXTURE_NOISE:
            value = (state >> 16) & 255;
            break;
          case FIXTURE_RAMP:
            value = (x * 2 + y * 3) & 255;
            break;
          case FIXTURE_MODULAR:
            value = 30 + (x * x + y * y + x * y * 3) % 180;
            break;
          case FIXTURE_OBLIQUE:
            value = 20 + ((x * 7 + y * 3) % 32) * 6;
            break;
          case FIXTURE_THREE_LEVELS:
            value = x % 3 == 0 ? 40 : x % 3 == 1 ? 90 : 180;
            break;
          case FIXTURE_VERTICAL:
            value = 20 + (x % seed) * 210 / seed;
            break;
          case FIXTURE_CLIPPED:
            value = x < width / 2 ? 255 : (state >> 16) & 255;
            break;
          case FIXTURE_LOW_CONTRAST:
            value = 128 + ((state >> 16) & 3);
            break;
          }
        data[y * width + x] = value;
      }
}

static void
assert_no_model (const Egis0575QResult *result, int error)
{
  g_assert_cmpint (result->image_type, ==, error);
  g_assert_cmpint (result->model_class, ==, -1);
  for (guint i = 0; i < G_N_ELEMENTS (result->votes); i++)
    g_assert_cmpint (result->votes[i], ==, 0);
  for (guint i = 0; i < G_N_ELEMENTS (result->decisions); i++)
    g_assert_cmpint (result->decisions[i], ==, 0);
}

static void
assert_vote_invariants (const Egis0575QResult *result)
{
  int sum = 0;
  int pair = 0;
  int expected[EGIS0575_Q_CLASSES] = { 0 };

  for (int a = 0; a < EGIS0575_Q_CLASSES - 1; a++)
    for (int b = a + 1; b < EGIS0575_Q_CLASSES; b++, pair++)
      expected[result->decisions[pair] > 0 ? a : b]++;
  for (guint i = 0; i < G_N_ELEMENTS (result->votes); i++)
    {
      g_assert_cmpint (result->votes[i], ==, expected[i]);
      sum += result->votes[i];
    }
  g_assert_cmpint (sum, ==, EGIS0575_Q_PAIRS);
}

static void
test_image_golden (gconstpointer data)
{
  const ImageGolden *golden = data;
  guint8 image[EGIS0575_Q_WIDTH * EGIS0575_Q_HEIGHT] = { 0 };
  guint8 original[sizeof image];
  Egis0575QResult result, again, model;
  int actual;

  fill_fixture (image, golden->kind, golden->width, golden->height, golden->seed);
  memcpy (original, image, sizeof image);
  if (golden->width == EGIS0575_Q_RAW_WIDTH)
    actual = egis0575_q_classify103 (image, &result);
  else
    actual = egis0575_q_classify176 (image, &result);
  g_assert_cmpint (actual, ==, golden->image_type);
  g_assert_cmpint (result.image_type, ==, golden->image_type);
  g_assert_cmpint (result.model_class, ==, golden->model_class);
  g_assert_cmpmem (result.features, sizeof result.features, golden->features, sizeof golden->features);
  g_assert_cmpmem (result.votes, sizeof result.votes, golden->votes, sizeof golden->votes);
  g_assert_cmpmem (result.decisions, sizeof result.decisions, golden->decisions, sizeof golden->decisions);
  g_assert_cmpint (result.histogram_threshold, ==, golden->histogram[0]);
  g_assert_cmpint (result.histogram_low_mean, ==, golden->histogram[1]);
  g_assert_cmpint (result.histogram_high_mean, ==, golden->histogram[2]);
  g_assert_cmpmem (image, sizeof image, original, sizeof original);
  assert_vote_invariants (&result);

  /* The 103 wrapper must be exactly area-resample -> classify176. */
  if (golden->width == EGIS0575_Q_RAW_WIDTH)
    g_assert_cmpint (egis0575_e_area_resample (image, EGIS0575_Q_RAW_WIDTH, EGIS0575_Q_RAW_HEIGHT,
                                                EGIS0575_Q_WIDTH, EGIS0575_Q_HEIGHT), ==, 0);
  g_assert_cmpint (egis0575_q_classify176 (image, &again), ==, golden->image_type);
  g_assert_cmpmem (&result, sizeof result, &again, sizeof again);

  g_assert_cmpint (egis0575_q_evaluate_features_for_test (result.features, &model), ==, golden->image_type);
  g_assert_cmpmem (result.decisions, sizeof result.decisions, model.decisions, sizeof model.decisions);
  g_assert_cmpmem (result.votes, sizeof result.votes, model.votes, sizeof model.votes);
}

typedef struct
{
  int32_t features[EGIS0575_Q_FEATURES];
  int     model_class, image_type;
  int     votes[EGIS0575_Q_CLASSES];
} ModelGolden;

/* These intentionally synthetic statistics need not be physically attainable.
 * They were compared with DLL 0x16680 -> 0x8830, not inferred from our own
 * implementation, and include every model class and correction transition
 * exercised by 1,040 deterministic feature-vector differentials. */
static const ModelGolden model_goldens[] = {
  { { 190, 90, 10, 12697, 92, 54, 0, 153 }, 0, 0, { 5, 0, 4, 2, 3, 1 } },
  { { 110, 0, 54, 11505, 64, 23, 2, 117 }, 0, 2, { 5, 4, 3, 2, 0, 1 } },
  { { 121, 18, 46, 20952, 57, 73, 4, 23 }, 0, 3, { 4, 0, 4, 4, 2, 1 } },
  { { 242, 10, 79, 51000, 30, 47, 2, 154 }, 0, 4, { 4, 1, 2, 4, 3, 1 } },
  { { 126, 15, 54, 54423, 61, 145, 2, 127 }, 0, 5, { 4, 0, 3, 4, 3, 1 } },
  { { 174, 1, 62, 7457, 33, 43, 0, 10 }, 1, 1, { 3, 4, 3, 1, 3, 1 } },
  { { 111, 71, 29, 4991, 18, 162, 4, 63 }, 2, 2, { 1, 0, 5, 3, 4, 2 } },
  { { 239, 99, 1, 19231, 10, 173, 4, 72 }, 2, 3, { 2, 0, 5, 4, 3, 1 } },
  { { 210, 49, 51, 4257, 57, 159, 2, 215 }, 2, 4, { 3, 1, 5, 0, 2, 4 } },
  { { 142, 51, 21, 46985, 36, 98, 3, 173 }, 3, 3, { 4, 0, 3, 5, 2, 1 } },
  { { 253, 8, 69, 19945, 17, 217, 4, 2 }, 4, 3, { 1, 0, 3, 3, 5, 3 } },
  { { 127, 51, 19, 13425, 45, 250, 1, 184 }, 4, 4, { 1, 0, 4, 3, 5, 2 } },
  { { 17, 41, 59, 2410, 3, 234, 3, 44 }, 5, 5, { 1, 1, 4, 1, 3, 5 } },
};

static void
test_model_transitions (void)
{
  for (guint i = 0; i < G_N_ELEMENTS (model_goldens); i++)
    {
      const ModelGolden *golden = &model_goldens[i];
      Egis0575QResult result;

      g_test_message ("synthetic vector %u, expected model %d -> class %d",
                      i, golden->model_class, golden->image_type);
      g_assert_cmpint (egis0575_q_evaluate_features_for_test (golden->features, &result), ==, golden->image_type);
      g_assert_cmpint (result.model_class, ==, golden->model_class);
      g_assert_cmpmem (result.features, sizeof result.features, golden->features, sizeof golden->features);
      g_assert_cmpmem (result.votes, sizeof result.votes, golden->votes, sizeof golden->votes);
      assert_vote_invariants (&result);
    }
}

static void
test_model_boundaries (void)
{
  /* DLL decision for pair (0,2) is exactly zero: second class receives vote.
   * The histogram-empty direction feature -1 must be shifted as signed data,
   * and feature 3's negative shift must be arithmetic (-33 >> 5 == -2). */
  static const int32_t zero_features[8] = { 0, 29, 0, 672, 0, 0, 0, 48 };
  static const int zero_votes[6] = { 4, 3, 5, 2, 1, 0 };
  static const int32_t zero_decisions[15] = {
    3553902, 0, 2084998, 2312325, 4392072, -7060892, 3696608, 477797,
    2602482, 2720380, 3164364, 6121330, 3594015, 875574, 6541982,
  };
  static const int32_t signed_features[8] = { 0, 0, 0, -33, -1, 0, 0, 0 };
  static const int32_t signed_decisions[15] = {
    -1073246, 1010515, 1016366, 1015917, 2932684, 1044318, 4527981, 1035599,
    3653045, 1356299, 1041292, 4076474, 5809036, -204146, 8065875,
  };
  Egis0575QResult result;

  g_assert_cmpint (egis0575_q_evaluate_features_for_test (zero_features, &result), ==, 2);
  g_assert_cmpmem (result.votes, sizeof result.votes, zero_votes, sizeof zero_votes);
  g_assert_cmpmem (result.decisions, sizeof result.decisions, zero_decisions, sizeof zero_decisions);
  g_assert_cmpint (result.decisions[1], ==, 0);
  assert_vote_invariants (&result);

  g_assert_cmpint (egis0575_q_evaluate_features_for_test (signed_features, &result), ==, 1);
  g_assert_cmpmem (result.decisions, sizeof result.decisions, signed_decisions, sizeof signed_decisions);

  /* Alias-safe regression hook, and a three-way model vote tie (class 0 wins). */
  memcpy (result.features, model_goldens[2].features, sizeof result.features);
  g_assert_cmpint (egis0575_q_evaluate_features_for_test (result.features, &result), ==, 3);
  g_assert_cmpint (result.model_class, ==, 0);
  g_assert_cmpint (result.votes[0], ==, result.votes[2]);
  g_assert_cmpint (result.votes[0], ==, result.votes[3]);
}

static void
test_histogram_rejection (void)
{
  guint8 image[EGIS0575_Q_WIDTH * EGIS0575_Q_HEIGHT];
  Egis0575QResult result;

  for (int value = 0; value < 256; value++)
    {
      memset (image, value, sizeof image);
      memset (&result, 0xa5, sizeof result);
      g_assert_cmpint (egis0575_q_classify176 (image, &result), ==, EGIS0575_Q_ERROR_HISTOGRAM);
      assert_no_model (&result, EGIS0575_Q_ERROR_HISTOGRAM);
      g_assert_cmpint (result.histogram_threshold, ==, 0);
    }

  for (int y = 0; y < EGIS0575_Q_HEIGHT; y++)
    for (int x = 0; x < EGIS0575_Q_WIDTH; x++)
      image[y * EGIS0575_Q_WIDTH + x] = x < EGIS0575_Q_WIDTH / 2 ? 40 : 180;
  g_assert_cmpint (egis0575_q_classify176 (image, &result), ==, EGIS0575_Q_ERROR_HISTOGRAM);
  g_assert_cmpint (result.histogram_threshold, ==, 40);
  g_assert_cmpint (result.histogram_low_mean, ==, 40);
  g_assert_cmpint (result.histogram_high_mean, ==, 180);
  assert_no_model (&result, EGIS0575_Q_ERROR_HISTOGRAM);

  /* Varying saturated data are all excluded, not a successful white class. */
  for (gsize i = 0; i < sizeof image; i++)
    image[i] = 240 + i % 16;
  g_assert_cmpint (egis0575_q_classify176 (image, &result), ==, EGIS0575_Q_ERROR_HISTOGRAM);
  assert_no_model (&result, EGIS0575_Q_ERROR_HISTOGRAM);

  memset (image, 128, sizeof image);
  g_assert_cmpint (egis0575_q_classify103 (image, &result), ==, EGIS0575_Q_ERROR_HISTOGRAM);
  assert_no_model (&result, EGIS0575_Q_ERROR_HISTOGRAM);
}

static void
test_native_undefined_contrast (void)
{
  guint8 image[EGIS0575_Q_WIDTH * EGIS0575_Q_HEIGHT];
  Egis0575QResult result;

  /* This period-5 mathematical grating gives coherence 255 in all 55 tiles.
   * The real DLL traps at RVA 0x11865 (11740's idiv with zero eligible blocks).
   * Linux intentionally returns an error, never a made-up successful class. */
  fill_fixture (image, FIXTURE_VERTICAL, EGIS0575_Q_WIDTH, EGIS0575_Q_HEIGHT, 5);
  g_assert_cmpint (egis0575_q_classify176 (image, &result), ==, EGIS0575_Q_ERROR_STATISTICS);
  assert_no_model (&result, EGIS0575_Q_ERROR_STATISTICS);
  g_assert_cmpint (result.features[0], ==, 256);
  g_assert_cmpint (result.features[6], ==, 4);
}

static void
test_argument_errors (void)
{
  guint8 raw[EGIS0575_Q_RAW_WIDTH * EGIS0575_Q_RAW_HEIGHT] = { 0 };
  Egis0575QResult result;

  memset (&result, 0xa5, sizeof result);
  g_assert_cmpint (egis0575_q_classify103 (NULL, &result), ==, EGIS0575_Q_ERROR_ARGUMENT);
  assert_no_model (&result, EGIS0575_Q_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_q_classify103 (raw, NULL), ==, EGIS0575_Q_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_q_classify176 (NULL, &result), ==, EGIS0575_Q_ERROR_ARGUMENT);
  assert_no_model (&result, EGIS0575_Q_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_q_classify176 (NULL, NULL), ==, EGIS0575_Q_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_q_evaluate_features_for_test (NULL, &result), ==, EGIS0575_Q_ERROR_ARGUMENT);
  assert_no_model (&result, EGIS0575_Q_ERROR_ARGUMENT);
  g_assert_cmpint (egis0575_q_evaluate_features_for_test (model_goldens[0].features, NULL), ==, EGIS0575_Q_ERROR_ARGUMENT);
}

static void
test_allocation_failure (gconstpointer data)
{
  const ImageGolden *golden = data;
  int (*classify) (const uint8_t *, Egis0575QResult *) =
    golden->width == EGIS0575_Q_RAW_WIDTH ? egis0575_q_classify103 : egis0575_q_classify176;
  guint8 image[EGIS0575_Q_WIDTH * EGIS0575_Q_HEIGHT] = { 0 };
  guint8 original[sizeof image];
  Egis0575QResult result;
  guint allocations;

  fill_fixture (image, golden->kind, golden->width, golden->height, golden->seed);
  memcpy (original, image, sizeof image);
  allocation_count = 0;
  g_assert_cmpint (classify (image, &result), ==, golden->image_type);
  allocations = allocation_count;
  g_assert_cmpuint (allocations, ==, golden->width == EGIS0575_Q_RAW_WIDTH ? 2 : 1);

  /* The raw wrapper allocates area-resampling scratch before the classifier's
   * workspace. Neither failure may return a successful or stale model. */
  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      int status;

      g_test_message ("%s fail allocation %u/%u", golden->name, fail_at, allocations);
      memset (&result, 0xa5, sizeof result);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      status = classify (image, &result);
      allocation_fail_at = 0;
      g_assert_cmpuint (allocation_count, >=, fail_at);
      g_assert_cmpint (status, ==, EGIS0575_Q_ERROR_ALLOC);
      assert_no_model (&result, EGIS0575_Q_ERROR_ALLOC);
      for (guint i = 0; i < G_N_ELEMENTS (result.features); i++)
        g_assert_cmpint (result.features[i], ==, 0);
      g_assert_cmpint (result.histogram_threshold, ==, 0);
      g_assert_cmpint (result.histogram_low_mean, ==, 0);
      g_assert_cmpint (result.histogram_high_mean, ==, 0);
      g_assert_cmpmem (image, sizeof image, original, sizeof original);
    }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (image_goldens); i++)
    {
      g_autofree char *path = g_strdup_printf ("/egis0575/quality/experimental/images/%s", image_goldens[i].name);

      g_test_add_data_func (path, &image_goldens[i], test_image_golden);
    }
  g_test_add_func ("/egis0575/quality/experimental/model-transitions", test_model_transitions);
  g_test_add_func ("/egis0575/quality/experimental/model-boundaries", test_model_boundaries);
  g_test_add_func ("/egis0575/quality/experimental/histogram-rejection", test_histogram_rejection);
  g_test_add_func ("/egis0575/quality/experimental/native-undefined-contrast", test_native_undefined_contrast);
  g_test_add_func ("/egis0575/quality/experimental/argument-errors", test_argument_errors);
  g_test_add_data_func ("/egis0575/quality/experimental/allocation/raw", &image_goldens[0], test_allocation_failure);
  g_test_add_data_func ("/egis0575/quality/experimental/allocation/resampled", &image_goldens[4], test_allocation_failure);
  return g_test_run ();
}
