/* Golden-vector regressions for the Windows engine port: two synthetic 103x52
 * frames (an LCG noise field and a deterministic ring/grating pattern) whose
 * serialised feature sets were produced by the original EgisTouchFPEngine0575
 * 3.7.1.1 build running on the same inputs. No sensor data or biometrics.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <math.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-engine.h"

/* Linker wrappers affect the engine's direct allocations, not GLib's test
 * harness allocations. Fail exactly one allocation per operation. */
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

/* Frame generators, mirrored from the reference run that produced the
 * digests below. */
static void
noise_frame (guint8 *raw, gsize n, guint32 seed)
{
  guint32 x = seed;

  for (gsize i = 0; i < n; i++)
    {
      x = (1103515245u * x + 12345u) & 0x7fffffffu;
      raw[i] = (guint8) ((x >> 16) & 0xff);
    }
}

static void
pattern_frame (guint8 *raw)
{
  for (int y = 0; y < 52; y++)
    for (int x = 0; x < 103; x++)
      {
        double dx = x - 52, dy = y - 26;
        double r = sqrt (dx * dx + dy * dy);
        double v = 30 + 170 * exp (-(r / 34) * (r / 34)) *
                   (0.5 + 0.5 * cos (2 * G_PI * r / 5.0)) +
                   40 * cos (2 * G_PI * (0.8 * x + 0.6 * y) / 6.0);

        raw[y * 103 + x] = (guint8) CLAMP (v + 0.5, 0, 255);
      }
}

static void
check_digest (const guint8 *raw, const gchar *expected, guint expected_count)
{
  Egis0575EFeatureSet set;
  guint8 buffer[65536];
  g_autofree gchar *digest = NULL;
  int size;

  g_assert_cmpint (egis0575_e_extract (raw, &set), ==, 0);
  g_assert_cmpint (set.count, ==, expected_count);

  size = egis0575_e_serialize (&set, buffer, sizeof buffer);
  g_assert_cmpint (size, >, 16);
  /* The payload starts after the outer 0x44/length/0x45 wrapper. */
  digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256, buffer + 5, size - 5);
  g_test_message ("features=%d payload=%d digest=%s", set.count, size - 5, digest);
  g_assert_cmpstr (digest, ==, expected);

  g_free (set.features);
}

static void
match_set_init (Egis0575EFeatureSet *set, int count)
{
  memset (set, 0, sizeof (*set));
  set->count = count;
  set->width = 308;
  set->height = 154;
  set->binarize_status = 0x80;
  set->features = g_new0 (Egis0575EFeature, count);

  for (int i = 0; i < count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];

      feature->x = 40 + i * 18;
      feature->y = 40 + i * 9;
      feature->value = 2000 + i;
      feature->flag = i & 1;
      feature->angle = 32;
      /* Keep unrelated records far apart, so the tests exercise the intended
       * gallery-order pair rather than a nearby synthetic descriptor. */
      guint32 seed = 0x9e3779b9u ^ (guint32) (i * 0x45d9f3bu);
      for (guint b = 0; b < EGIS0575_E_DESC_BYTES; b++)
        {
          seed ^= seed << 13;
          seed ^= seed >> 17;
          seed ^= seed << 5;
          feature->desc[b] = (guint8) seed;
        }
    }
}

static void
match_set_clear (Egis0575EFeatureSet *set)
{
  g_clear_pointer (&set->features, g_free);
  memset (set, 0, sizeof (*set));
}

static void
set_descriptor_distance (Egis0575EFeature *feature,
                         const Egis0575EFeature *source,
                         guint distance)
{
  memcpy (feature->desc, source->desc, sizeof feature->desc);
  for (guint bit = 0; bit < distance; bit++)
    feature->desc[bit / 8] ^= (guint8) (1u << (bit % 8));
}

static void
assert_engine_match (Egis0575EFeatureSet *gallery,
                     Egis0575EFeatureSet *probe,
                     int expected_score,
                     int expected_votes)
{
  int votes = -1;
  int score = egis0575_e_match (gallery, probe, &votes);

  g_test_message ("matcher result score=%d votes=%d expected=%d/%d gallery=%d probe=%d",
                  score, votes, expected_score, expected_votes,
                  gallery->count, probe->count);
  g_assert_cmpint (score, ==, expected_score);
  g_assert_cmpint (votes, ==, expected_votes);
}


static void
test_noise_frame (void)
{
  guint8 raw[103 * 52];

  noise_frame (raw, sizeof raw, 12345);
  check_digest (raw, "a899be308e786859259fb0714f88b41f095a7326fad27db25ea28430c6008e7d", 584);
}

static void
test_pattern_frame (void)
{
  guint8 raw[103 * 52];

  pattern_frame (raw);
  check_digest (raw, "801e516ffc8ceea8677ae1ce53d285f50af14253005cd21b1ffe50ef0eb815ee", 359);
}

static void
test_deterministic (void)
{
  guint8 raw[103 * 52];
  Egis0575EFeatureSet a, b;

  noise_frame (raw, sizeof raw, 7);
  g_assert_cmpint (egis0575_e_extract (raw, &a), ==, 0);
  g_assert_cmpint (egis0575_e_extract (raw, &b), ==, 0);
  g_assert_cmpint (a.count, ==, b.count);
  for (int i = 0; i < a.count; i++)
    {
      g_assert_cmpint (a.features[i].x, ==, b.features[i].x);
      g_assert_cmpint (a.features[i].y, ==, b.features[i].y);
      g_assert_cmpint (a.features[i].angle, ==, b.features[i].angle);
      g_assert_cmpmem (a.features[i].desc, sizeof a.features[i].desc,
                       b.features[i].desc, sizeof b.features[i].desc);
    }
  g_free (a.features);
  g_free (b.features);
}

static void
test_matcher_filter_boundaries (void)
{
  Egis0575EFeatureSet gallery, probe;

  match_set_init (&gallery, 6);
  probe = gallery;
  probe.features = g_memdup2 (gallery.features, 6 * sizeof *gallery.features);

  /* The descriptor budget is inclusive at 115 and rejects 116. */
  set_descriptor_distance (&probe.features[0], &gallery.features[0], 115);
  assert_engine_match (&gallery, &probe, 5 * 128 + (128 - 115), 6);
  set_descriptor_distance (&probe.features[0], &gallery.features[0], 116);
  assert_engine_match (&gallery, &probe, 5 * 128, 5);

  /* Curvature and invalid angles filter one record. Four remaining pairs
   * are still reported to the caller but cannot satisfy the 5/660 verdict. */
  probe.count = 5;
  memcpy (probe.features, gallery.features, 5 * sizeof *probe.features);
  probe.features[0].flag ^= 1;
  assert_engine_match (&gallery, &probe, 4 * 128, 4);
  memcpy (probe.features, gallery.features, 5 * sizeof *probe.features);
  probe.features[0].angle = -1;
  assert_engine_match (&gallery, &probe, 4 * 128, 4);

  g_free (probe.features);
  match_set_clear (&gallery);
}

static void
test_matcher_boundaries (void)
{
  Egis0575EFeatureSet gallery, probe;

  match_set_init (&gallery, 6);
  probe = gallery;
  probe.features = g_memdup2 (gallery.features, 6 * sizeof *gallery.features);
  g_test_message ("exact six");
  assert_engine_match (&gallery, &probe, 6 * 128, 6);

  /* Four/five exact records cannot pass the driver's 660/5 decision, but
   * ab80 still reports the raw score and votes to its caller. */
  probe.count = 4;
  g_test_message ("four");
  assert_engine_match (&gallery, &probe, 4 * 128, 4);
  probe.count = 5;
  g_test_message ("five");
  assert_engine_match (&gallery, &probe, 5 * 128, 5);

  /* The 700/1024 ambiguity rule rejects the duplicated descriptor in the
   * ordinary pass; the DLL then geometrically rescues that nearby record. */
  probe.features = g_realloc (probe.features, 7 * sizeof *probe.features);
  probe.features[6] = probe.features[0];
  probe.count = 7;
  assert_engine_match (&gallery, &probe, 6 * 128, 6);

  /* Restore the exact six-record press. The ordinary record matcher keeps a
   * common translation as a valid mode; the score remains stable. */
  probe.count = 6;
  memcpy (probe.features, gallery.features, 6 * sizeof *probe.features);
  for (int i = 0; i < probe.count; i++)
    {
      probe.features[i].x += 100;
      probe.features[i].y += 70;
    }
  assert_engine_match (&gallery, &probe, 6 * 128, 6);

  g_free (probe.features);
  match_set_clear (&gallery);
}

/* These fixtures mirror tools/egis0575-engine-oracle.py's mathematical input
 * generators. Expected results come from the SHA-pinned DLL, not this port. */
static void
lcg_frame (guint8 *bytes, gsize length, guint32 seed)
{
  for (gsize i = 0; i < length; i++)
    {
      seed = 1664525u * seed + 1013904223u;
      bytes[i] = seed >> 24;
    }
}

static void
oracle_set_init (Egis0575EFeatureSet *set, int count)
{
  *set = (Egis0575EFeatureSet) {
    .count = count, .width = 308, .height = 154, .binarize_status = 0x80,
    .features = g_new0 (Egis0575EFeature, count),
  };
  for (int i = 0; i < count; i++)
    {
      Egis0575EFeature *f = &set->features[i];

      f->x = 36 + i % 6 * 42;
      f->y = 34 + i / 6 * 58;
      f->value = 4000 + i;
      f->angle = 24;
      f->flag = i % 2;
      lcg_frame (f->desc, sizeof f->desc, 0x05750000u + i * 0x12345u);
    }
}

static void
test_enroll_same_placement (void)
{
  Egis0575EFeatureSet gallery, probe;
  Egis0575EMatchResult match;
  g_autofree Egis0575EFeature *original_gallery = NULL, *original_probe = NULL;
  int rotations[] = { 19, 20, -20, -19 };
  int expected_same[] = { 1, 0, 0, 1 };

  oracle_set_init (&gallery, 12);
  oracle_set_init (&probe, 12);
  original_gallery = g_memdup2 (gallery.features, gallery.count * sizeof *gallery.features);
  original_probe = g_memdup2 (probe.features, probe.count * sizeof *probe.features);

  g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==, 1);
  g_assert_cmpint (match.score, ==, 1536);
  g_assert_cmpint (match.votes, ==, 12);
  g_assert_cmpint (match.dx, ==, 0);
  g_assert_cmpint (match.dy, ==, 0);
  g_assert_cmpmem (gallery.features, gallery.count * sizeof *gallery.features,
                   original_gallery, gallery.count * sizeof *gallery.features);
  g_assert_cmpmem (probe.features, probe.count * sizeof *probe.features,
                   original_probe, probe.count * sizeof *probe.features);

  for (int axis = 0; axis < 2; axis++)
    for (int delta = 19; delta <= 20; delta++)
      {
        memcpy (probe.features, original_probe, probe.count * sizeof *probe.features);
        for (int j = 0; j < probe.count; j++)
          if (axis == 0)
            probe.features[j].x += delta;
          else
            probe.features[j].y -= delta;
        g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==,
                         delta == 19);
      }

  for (guint i = 0; i < G_N_ELEMENTS (rotations); i++)
    {
      Egis0575EMatchResult initial;

      memcpy (gallery.features, original_gallery, gallery.count * sizeof *gallery.features);
      memcpy (probe.features, original_probe, probe.count * sizeof *probe.features);
      for (int j = 0; j < probe.count; j++)
        {
          gallery.features[j].x = probe.features[j].x = 100;
          gallery.features[j].y = probe.features[j].y = 80;
          probe.features[j].angle = (probe.features[j].angle + rotations[i] + 360) % 360;
        }
      g_assert_cmpint (egis0575_e_match_full (&gallery, &probe, &initial), >, 0);
      g_assert_cmpint (initial.rotation, ==, (rotations[i] + 360) % 360);
      for (int j = 0; j < gallery.count; j++)
        {
          gallery.features[j].x += initial.dx;
          gallery.features[j].y += initial.dy;
        }
      g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==,
                       expected_same[i]);
      g_assert_cmpint (match.dx, ==, 0);
      g_assert_cmpint (match.dy, ==, 0);
      memcpy (gallery.features, original_gallery, gallery.count * sizeof *gallery.features);
    }

  match_set_clear (&gallery);
  match_set_clear (&probe);

  oracle_set_init (&gallery, 2);
  oracle_set_init (&probe, 2);
  for (int i = 0; i < 2; i++)
    set_descriptor_distance (&probe.features[i], &gallery.features[i], 8);
  g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==, 1);
  g_assert_cmpint (match.score, ==, 240);
  g_assert_cmpint (match.votes, ==, 2);

  set_descriptor_distance (&probe.features[0], &gallery.features[0], 9);
  g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==, 0);
  g_assert_cmpint (match.score, ==, 239);
  g_assert_cmpint (match.votes, ==, 2);

  set_descriptor_distance (&probe.features[0], &gallery.features[0], 8);
  probe.features[1].flag = 2;
  g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &match), ==, 0);
  g_assert_cmpint (match.score, ==, 120);
  g_assert_cmpint (match.votes, ==, 1);

  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_enroll_finalize (void)
{
  Egis0575EFeatureSet frames[EGIS0575_E_ENROLL_SAMPLES] = { 0 };
  Egis0575EFeature originals[EGIS0575_E_ENROLL_SAMPLES][12];
  Egis0575EFeatureSet *groups = NULL;
  int n_groups = 0;
  guint8 serialized[65536];
  int serialized_size;

  for (int i = 0; i < EGIS0575_E_ENROLL_SAMPLES; i++)
    {
      oracle_set_init (&frames[i], 12);
      memcpy (originals[i], frames[i].features, sizeof originals[i]);
    }
  g_assert_cmpint (egis0575_e_enroll_finalize (frames, EGIS0575_E_ENROLL_SAMPLES,
                                               &groups, &n_groups), ==, 0);
  g_assert_cmpint (n_groups, ==, 1);
  g_assert_nonnull (groups);
  g_assert_cmpint (groups[0].count, ==, 12);
  g_assert_cmpint (groups[0].width, ==, 308);
  g_assert_cmpint (groups[0].height, ==, 154);
  serialized_size = egis0575_e_serialize (&groups[0], serialized, sizeof serialized);
  g_assert_cmpint (serialized_size, ==, 5 + 11 + 12 * 69);
  {
    g_autofree gchar *digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256,
                                                              serialized + 5,
                                                              serialized_size - 5);
    g_test_message ("identical finalize payload=%d digest=%s", serialized_size - 5, digest);
  }
  for (int i = 0; i < EGIS0575_E_ENROLL_SAMPLES; i++)
    {
      g_assert_cmpmem (frames[i].features, sizeof originals[i], originals[i], sizeof originals[i]);
      match_set_clear (&frames[i]);
    }
  g_free (groups[0].features);
  g_free (groups);

  memset (frames, 0, sizeof frames);
  for (int i = 0; i < EGIS0575_E_ENROLL_SAMPLES; i++)
    {
      oracle_set_init (&frames[i], 12);
      for (int p = 0; p < frames[i].count; p++)
        {
          frames[i].features[p].x += 30 * i;
          frames[i].features[p].y += 17 * i;
        }
      memcpy (originals[i], frames[i].features, sizeof originals[i]);
    }
  g_assert_cmpint (egis0575_e_enroll_finalize (frames, EGIS0575_E_ENROLL_SAMPLES,
                                               &groups, &n_groups), ==, 0);
  g_assert_cmpint (n_groups, ==, 1);
  g_assert_nonnull (groups);
  g_assert_cmpint (groups[0].count, ==, 12);
  serialized_size = egis0575_e_serialize (&groups[0], serialized, sizeof serialized);
  g_assert_cmpint (serialized_size, ==, 5 + 11 + 12 * 69);
  {
    g_autofree gchar *digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256,
                                                              serialized + 5,
                                                              serialized_size - 5);
    g_test_message ("separated finalize payload=%d digest=%s", serialized_size - 5, digest);
  }
  for (int i = 0; i < EGIS0575_E_ENROLL_SAMPLES; i++)
    {
      g_assert_cmpmem (frames[i].features, sizeof originals[i], originals[i], sizeof originals[i]);
      match_set_clear (&frames[i]);
    }
  g_free (groups[0].features);
  g_free (groups);

  g_assert_cmpint (egis0575_e_enroll_finalize (NULL, 0, &groups, &n_groups), ==, -1);
  g_assert_null (groups);
  g_assert_cmpint (n_groups, ==, 0);
}

static void
test_enroll_decide (void)
{
  Egis0575EFeatureSet gallery, candidate;
  Egis0575EMatchResult result;

  oracle_set_init (&gallery, 12);
  oracle_set_init (&candidate, 12);
  g_assert_cmpint (egis0575_e_enroll_decide (&gallery, 1, &candidate, &result), ==,
                   EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED);
  g_assert_cmpint (result.score, ==, 1536);
  g_assert_cmpint (result.votes, ==, 12);

  for (int i = 0; i < candidate.count; i++)
    candidate.features[i].x += 25;
  g_assert_cmpint (egis0575_e_enroll_decide (&gallery, 1, &candidate, &result), ==,
                   EGIS0575_E_ENROLL_ACCEPT);
  g_assert_cmpint (result.score, ==, 1536);
  g_assert_cmpint (result.votes, ==, 12);

  g_assert_cmpint (egis0575_e_enroll_decide (NULL, 0, &candidate, &result), ==,
                   EGIS0575_E_ENROLL_ACCEPT);
  g_assert_cmpint (egis0575_e_enroll_decide (NULL, 1, &candidate, &result), ==,
                   EGIS0575_E_ENROLL_MATCH_FAILED);
  g_assert_cmpint (egis0575_e_enroll_decide (&gallery, -1, &candidate, &result), ==,
                   EGIS0575_E_ENROLL_MATCH_FAILED);
  g_assert_cmpint (egis0575_e_enroll_decide (&gallery, 1, NULL, &result), ==,
                   EGIS0575_E_ENROLL_MATCH_FAILED);

  {
    Egis0575EFeatureSet sets[] = { gallery, candidate, candidate, { 0 } };
    unsigned stage = 42;

    g_assert_cmpint (egis0575_e_enroll_decide_indexed (sets, 1, &candidate, &result, &stage), ==,
                     EGIS0575_E_ENROLL_ACCEPT);
    g_assert_cmpuint (stage, ==, 0);
    g_assert_cmpint (egis0575_e_enroll_decide_indexed (sets, 3, &candidate, &result, &stage), ==,
                     EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED);
    g_assert_cmpuint (stage, ==, 2);
    g_assert_cmpint (egis0575_e_enroll_decide_indexed (sets, 4, &candidate, &result, &stage), ==,
                     EGIS0575_E_ENROLL_MATCH_FAILED);
    g_assert_cmpuint (stage, ==, 0);
    g_assert_cmpint (result.score, ==, 0);
  }

  match_set_clear (&gallery);
  match_set_clear (&candidate);
}

static void
assert_full_match (const Egis0575EFeatureSet *gallery, const Egis0575EFeatureSet *probe,
                   int score, int votes, int rotation, int dx, int dy, int rescued)
{
  Egis0575EMatchResult result;
  gsize gallery_size = gallery->count * sizeof *gallery->features;
  gsize probe_size = probe->count * sizeof *probe->features;
  g_autofree Egis0575EFeature *original_gallery = g_memdup2 (gallery->features, gallery_size);
  g_autofree Egis0575EFeature *original_probe = g_memdup2 (probe->features, probe_size);

  for (int repeat = 0; repeat < 2; repeat++)
    {
      g_assert_cmpint (egis0575_e_match_full (gallery, probe, &result), ==, score);
      g_assert_cmpint (result.score, ==, score);
      g_assert_cmpint (result.votes, ==, votes);
      g_assert_cmpint (result.rotation, ==, rotation);
      g_assert_cmpint (result.dx, ==, dx);
      g_assert_cmpint (result.dy, ==, dy);
      g_assert_cmpint (result.rescued, ==, rescued);
      g_assert_cmpmem (gallery->features, gallery_size, original_gallery, gallery_size);
      g_assert_cmpmem (probe->features, probe_size, original_probe, probe_size);
    }
}

typedef struct
{
  const char *name;
  guint bits;
  int priority, flag, probe_flag, angle, probe_angle, dx, dy;
  int score, votes;
  gboolean duplicate_nn;
} NoImageGolden;

static const NoImageGolden noimage_goldens[] = {
  { "curvature-mismatch", 257, 0, 2, 3, 24, 24, 0, 0, 638, 5, FALSE },
  { "angle7", 257, 0, 2, 2, 24, 31, 0, 0, 512, 5, FALSE },
  { "angle8", 257, 0, 2, 2, 24, 32, 0, 0, 640, 5, FALSE },
  { "angle-wrap7", 257, 0, 2, 2, 359, 6, 0, 0, 512, 5, FALSE },
  { "curvature-before-angle", 257, 0, 2, 3, 24, 55, 0, 0, 638, 5, FALSE },
  { "hamming256", 256, 0, 2, 2, 24, 24, 0, 0, 640, 5, FALSE },
  { "hamming257", 257, 0, 2, 2, 24, 24, 0, 0, 512, 5, FALSE },
  { "hamming258", 258, 0, 2, 2, 24, 24, 0, 0, 511, 5, FALSE },
  { "hamming259", 259, 0, 2, 2, 24, 24, 0, 0, 511, 5, FALSE },
  { "priority-fb-hamming257", 257, -5, 2, 2, 24, 24, 0, 0, 576, 5, FALSE },
  { "priority-fb-hamming259", 259, -5, 2, 2, 24, 24, 0, 0, 576, 5, FALSE },
  { "priority-fb-hamming260", 260, -5, 2, 2, 24, 24, 0, 0, 575, 5, FALSE },
  { "priority-fd-hamming259", 259, -3, 2, 2, 24, 24, 0, 0, 511, 5, FALSE },
  { "flag-fd-hamming259", 259, 0, 0xfd, 0xfd, 24, 24, 0, 0, 511, 5, FALSE },
  { "priority-fb-curvature", 257, -5, 2, 3, 24, 24, 0, 0, 638, 5, FALSE },
  { "spatial-x3", 257, 0, 2, 2, 24, 24, 3, 0, 512, 5, FALSE },
  { "spatial-y3", 257, 0, 2, 2, 24, 24, 0, 3, 640, 5, FALSE },
  { "spatial-diagonal2", 257, 0, 2, 2, 24, 24, 2, 2, 512, 5, FALSE },
  { "spatial-outside10", 257, 0, 2, 2, 24, 24, 3, 1, 640, 5, FALSE },
  { "invalid-gallery-angle", 257, 0, 2, 2, -1, 24, 0, 0, 640, 5, FALSE },
  { "invalid-probe-angle", 257, 0, 2, 2, 24, -1, 0, 0, 640, 5, FALSE },
  { "strict114", 114, 0, 2, 2, 24, 24, 0, 0, 654, 6, TRUE },
  { "strict115", 115, 0, 2, 2, 24, 24, 0, 0, 640, 5, TRUE },
};

static void
test_noimage_golden (gconstpointer data)
{
  const NoImageGolden *golden = data;
  Egis0575EFeatureSet gallery, probe;
  Egis0575EFeature *f;

  oracle_set_init (&gallery, 6);
  oracle_set_init (&probe, golden->duplicate_nn ? 7 : 6);
  f = &gallery.features[5];
  f->x = 260;
  f->y = 122;
  f->flag = golden->flag;
  f->priority = golden->priority;
  f->angle = golden->angle;
  lcg_frame (f->desc, sizeof f->desc, 0xab800057u);
  probe.features[5] = *f;
  probe.features[5].flag = golden->probe_flag;
  probe.features[5].angle = golden->probe_angle;
  probe.features[5].x += golden->dx;
  probe.features[5].y += golden->dy;
  set_descriptor_distance (&probe.features[5], f, golden->bits);
  if (golden->duplicate_nn)
    {
      probe.features[6] = probe.features[5];
      probe.features[6].x = probe.features[6].y = 18;
    }
  assert_full_match (&gallery, &probe, golden->score, golden->votes, 0, 0, 0, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_invalid_angle_after_rotation (void)
{
  Egis0575EFeatureSet gallery, probe;

  match_set_init (&gallery, 6);
  probe = gallery;
  probe.features = g_memdup2 (gallery.features, gallery.count * sizeof *gallery.features);
  for (int i = 0; i < 5; i++)
    {
      gallery.features[i].x = probe.features[i].x = 150 + i * 2;
      gallery.features[i].y = probe.features[i].y = 75 + i % 2 * 2;
      gallery.features[i].angle = 24;
      probe.features[i].angle = 30;
    }
  gallery.features[5].x = probe.features[5].x = 154;
  gallery.features[5].y = probe.features[5].y = 77;
  gallery.features[5].angle = 353;
  probe.features[5].angle = -1;

  /* The DLL's ordinary transform maps the -1 angle to 353, making this record
   * eligible for the post-transform nearby-record pass. */
  assert_full_match (&gallery, &probe, 768, 6, 6, 7, 16, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_match_rejects_tiny_image (gconstpointer data)
{
  gboolean narrow = GPOINTER_TO_INT (data) == 1;
  Egis0575EFeatureSet gallery, probe;
  Egis0575EMatchResult result;
  int width = narrow ? 1 : 308;
  int height = narrow ? 154 : 1;

  match_set_init (&gallery, 6);
  probe = gallery;
  probe.features = g_memdup2 (gallery.features, gallery.count * sizeof *gallery.features);
  probe.width = width;
  probe.height = height;
  g_assert_cmpint (egis0575_e_image_alloc (&probe.match_image, width, height), ==, 0);
  memset (&result, 0xa5, sizeof result);
  g_assert_cmpint (egis0575_e_match_full (&gallery, &probe, &result), ==, -1);
  g_assert_cmpint (result.score, ==, 0);
  g_assert_cmpint (result.votes, ==, 0);
  g_assert_cmpint (result.rotation, ==, 0);
  g_assert_cmpint (result.dx, ==, 0);
  g_assert_cmpint (result.dy, ==, 0);
  g_assert_cmpint (result.rescued, ==, 0);
  egis0575_e_image_free (&probe.match_image);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_noimage_used_and_repeated (void)
{
  Egis0575EFeatureSet gallery, probe;

  oracle_set_init (&gallery, 8);
  oracle_set_init (&probe, 5);
  gallery.features[5] = gallery.features[0];
  set_descriptor_distance (&gallery.features[5], &probe.features[0], 257);
  gallery.features[6] = gallery.features[5];
  gallery.count = 6;
  assert_full_match (&gallery, &probe, 512, 5, 0, 0, 0, 0);
  gallery.count = 7;
  assert_full_match (&gallery, &probe, 384, 5, 0, 0, 0, 0);
  for (int i = 5; i < 8; i++)
    {
      gallery.features[i] = probe.features[0];
      set_descriptor_distance (&gallery.features[i], &probe.features[0], 488);
    }
  gallery.count = 8;
  assert_full_match (&gallery, &probe, 0, 5, 0, 0, 0, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_noimage_first_assignment (void)
{
  Egis0575EFeatureSet gallery, probe;
  Egis0575EFeature swap;

  oracle_set_init (&gallery, 7);
  oracle_set_init (&probe, 7);
  gallery.features[5].x = 260;
  gallery.features[5].y = 122;
  gallery.features[5].flag = 2;
  lcg_frame (gallery.features[5].desc, EGIS0575_E_DESC_BYTES, 0xab800057u);
  probe.features[5] = gallery.features[5];
  set_descriptor_distance (&probe.features[5], &gallery.features[5], 114);
  probe.features[6] = probe.features[5];
  probe.features[6].x = probe.features[6].y = 18;
  gallery.features[6] = gallery.features[5];
  gallery.features[6].x = 261;
  set_descriptor_distance (&gallery.features[6], &probe.features[5], 110);
  assert_full_match (&gallery, &probe, 654, 6, 0, 0, 0, 0);
  swap = gallery.features[5];
  gallery.features[5] = gallery.features[6];
  gallery.features[6] = swap;
  assert_full_match (&gallery, &probe, 658, 6, 0, 0, 0, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_collision_replacement (void)
{
  Egis0575EFeatureSet gallery, probe;

  oracle_set_init (&gallery, 5);
  oracle_set_init (&probe, 4);
  memcpy (gallery.features + 1, probe.features, 4 * sizeof *probe.features);
  set_descriptor_distance (&gallery.features[0], &probe.features[0], 4);
  gallery.features[0].x += 30;
  assert_full_match (&gallery, &probe, 512, 4, 0, 0, 0, 0);
  gallery.features[0].x -= 30;
  gallery.features[1] = gallery.features[0];
  gallery.features[1].x += 30;
  assert_full_match (&gallery, &probe, 508, 4, 0, 0, 0, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_transform_golden (void)
{
  Egis0575EFeatureSet gallery, probe;

  oracle_set_init (&gallery, 12);
  oracle_set_init (&probe, 12);
  for (int i = 0; i < probe.count; i++)
    {
      probe.features[i].x += 3;
      probe.features[i].y -= 2;
    }
  assert_full_match (&gallery, &probe, 1536, 12, 0, 3, -2, 0);
  for (int i = 0; i < probe.count; i++)
    probe.features[i].angle = 30;
  /* Angles changed without corresponding coordinate rotation: the DLL keeps
   * six seeds, not all twelve. This guards Q10 rotation and sequential modes. */
  assert_full_match (&gallery, &probe, 768, 6, 6, 9, 6, 0);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

/* Synthetic gallery descriptors sampled by the pinned DLL's 15b70 on the LCG
 * image below. No native descriptors are used to construct the expected data. */
static const char *rescue_descriptors[] = {
  "8f17a8d5b406cff73104e8df2601b9f0f91e00c8e75cf6fbef97954872f08724e17f03099ef23412a4a400b6060701e1ddbf8880504411ee2314c50f3c",
  "fea0e0fdbe0781f75f4ae0a954800fe5ff8ffad13fff03927ff4fc781e30c15abc16c7002f6ff1c50300e421ff1f414292f8be0071df3448687c891930",
  "8b12fe759033c10b412950ee46903fe1b7e6ac81245943126bfe83681a7241fd1400e9b760f25b4e9e9e4c12b2e5950b24a81cc8712f397a01fc2f0008",
  "fce141e0fc7fc0bfa00317fcfd022001842c69236cfeff7f88fcfdd93e604bfd4e9fe9773ef1fb0300040008f340b51749f8bf92d05f12fea600de0221",
  "00cf070251fe37401dfb7e00fdad45ca060a013050831d2800f663fbffdf1880442009a54082f6ffffff4b7fa02700003ceaff7af67fcfbe198d22640f",
  "c85d02ee43f8fc3f518ce0ffa3e9dd180042801eda00056db46f6fb7e9ddd8f73f3d06007adc670cff1b0e43c0feff3f6da705dafe7e00b607007e000f",
};

static void
test_rescue_golden (gconstpointer data)
{
  int variant = GPOINTER_TO_INT (data);
  Egis0575EFeatureSet gallery, probe;
  g_autofree gchar *digest = NULL;
  g_autofree guint8 *original_image = NULL;

  oracle_set_init (&gallery, 12);
  oracle_set_init (&probe, 12);
  for (int i = 6; i < 12; i++)
    {
      const char *hex = rescue_descriptors[i - 6];

      g_assert_cmpuint (strlen (hex), ==, 2 * EGIS0575_E_DESC_BYTES);
      for (int b = 0; b < EGIS0575_E_DESC_BYTES; b++)
        gallery.features[i].desc[b] = g_ascii_xdigit_value (hex[2 * b]) * 16 +
                                      g_ascii_xdigit_value (hex[2 * b + 1]);
      probe.features[i].x = probe.features[i].y = 18;
      lcg_frame (probe.features[i].desc, EGIS0575_E_DESC_BYTES, 0xccd000u + i - 6);
      if (variant == 2)
        gallery.features[i].priority = -1;
      if (variant == 3)
        gallery.features[i].x = gallery.features[i].y = 5;
    }
  if (variant != 1)
    {
      g_assert_cmpint (egis0575_e_image_alloc (&probe.match_image, 308, 154), ==, 0);
      lcg_frame (probe.match_image.data, 308 * 154, 0x575b7b0u);
      digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256, probe.match_image.data, 308 * 154);
      g_assert_cmpstr (digest, ==, "0b277c4dd1367ec025b3986f8cc2c76b68151034bef81119bc47f3be7036c54c");
      original_image = g_memdup2 (probe.match_image.data, 308 * 154);
    }
  assert_full_match (&gallery, &probe, variant == 0 ? 1536 : 768,
                     variant == 0 ? 12 : 6, 0, 0, 0, variant == 0 ? 6 : 0);
  if (probe.match_image.data)
    g_assert_cmpmem (probe.match_image.data, 308 * 154, original_image, 308 * 154);
  egis0575_e_image_free (&probe.match_image);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

static void
test_live_extract (void)
{
  guint8 raw[103 * 52], ordinary[65536], live[65536];
  Egis0575EFeatureSet a, b;
  g_autofree gchar *digest = NULL;
  int length;

  lcg_frame (raw, sizeof raw, 0x0575c0deu);
  g_assert_cmpint (egis0575_e_extract (raw, &a), ==, 0);
  g_assert_cmpint (egis0575_e_extract_live (raw, &b), ==, 0);
  g_assert_null (a.match_image.data);
  g_assert_cmpint (b.match_image.width, ==, 308);
  g_assert_cmpint (b.match_image.height, ==, 154);
  digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256, b.match_image.data, 308 * 154);
  g_assert_cmpstr (digest, ==, "e77ca39b8fd1c768b2b39ac5937aa05c4237471eb06ea196c88bf48368189b85");
  length = egis0575_e_serialize (&a, ordinary, sizeof ordinary);
  g_assert_cmpint (egis0575_e_serialize (&b, live, sizeof live), ==, length);
  g_assert_cmpmem (ordinary, length, live, length);
  /* The live image is deliberately absent from the serialized v5 payload. */
  g_assert_cmpint (live[15], ==, 0);
  egis0575_e_image_free (&b.match_image);
  match_set_clear (&a);
  match_set_clear (&b);
}

static void
test_extract_allocation_failure (gconstpointer data)
{
  gboolean live = GPOINTER_TO_INT (data);
  int (*extract) (const uint8_t *, Egis0575EFeatureSet *) =
    live ? egis0575_e_extract_live : egis0575_e_extract;
  guint8 raw[103 * 52], original[sizeof raw];
  Egis0575EFeatureSet set;
  guint allocations;

  noise_frame (raw, sizeof raw, 12345);
  memcpy (original, raw, sizeof raw);
  allocation_count = 0;
  g_assert_cmpint (extract (raw, &set), ==, 0);
  allocations = allocation_count;
  g_assert_cmpuint (allocations, >, 0);
  g_assert_cmpint (set.count, ==, 584);
  g_free (set.features);
  egis0575_e_image_free (&set.match_image);

  /* Discover the successful path's allocation count, then fail each site.
   * This includes the area scratch, nested preprocessing helpers, both
   * refinement arrays, and the optional live image. */
  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      int status;

      g_test_message ("live=%d fail allocation %u/%u", live, fail_at, allocations);
      memset (&set, 0xa5, sizeof set);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      status = extract (raw, &set);
      allocation_fail_at = 0;
      g_assert_cmpuint (allocation_count, >=, fail_at);
      g_assert_cmpint (status, ==, -1);
      g_assert_cmpint (set.count, ==, 0);
      g_assert_cmpint (set.width, ==, 0);
      g_assert_cmpint (set.height, ==, 0);
      g_assert_cmpint (set.binarize_status, ==, 0);
      g_assert_null (set.features);
      g_assert_cmpint (set.match_image.width, ==, 0);
      g_assert_cmpint (set.match_image.height, ==, 0);
      g_assert_null (set.match_image.data);
      g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
    }
}

static void
test_match_allocation_failure (gconstpointer data)
{
  gboolean live = GPOINTER_TO_INT (data);
  Egis0575EFeatureSet gallery, probe;
  Egis0575EMatchResult result, enrollment_result;
  g_autofree Egis0575EFeature *original_gallery = NULL, *original_probe = NULL;
  g_autofree guint8 *original_image = NULL;
  gsize records_size;
  guint allocations;

  match_set_init (&gallery, 6);
  probe = gallery;
  records_size = (gsize) probe.count * sizeof *probe.features;
  probe.features = g_memdup2 (gallery.features, records_size);
  for (int i = 0; i < probe.count; i++)
    {
      probe.features[i].x += 3;
      probe.features[i].y -= 2;
    }
  if (live)
    {
      g_assert_cmpint (egis0575_e_image_alloc (&probe.match_image, probe.width, probe.height), ==, 0);
      lcg_frame (probe.match_image.data, (gsize) probe.width * probe.height, 0x575b7b0u);
      original_image = g_memdup2 (probe.match_image.data, (gsize) probe.width * probe.height);
    }
  original_gallery = g_memdup2 (gallery.features, records_size);
  original_probe = g_memdup2 (probe.features, records_size);
  allocation_count = 0;
  g_assert_cmpint (egis0575_e_match_full (&gallery, &probe, &result), ==, 768);
  allocations = allocation_count;
  g_assert_cmpuint (allocations, ==, live ? 7 : 4);
  g_assert_cmpint (result.votes, ==, 6);
  g_assert_cmpint (result.dx, ==, 3);
  g_assert_cmpint (result.dy, ==, -2);
  g_assert_cmpint (egis0575_e_enroll_same_placement (&gallery, &probe, &enrollment_result), ==, 1);
  g_assert_cmpint (enrollment_result.score, ==, result.score);

  /* Allocations 3/4 are the x/y translation histograms. Live matching also
   * exercises failure of each rescue-context plane allocation. */
  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      int status, votes = -1;

      g_test_message ("live=%d fail allocation %u/%u", live, fail_at, allocations);
      memset (&result, 0xa5, sizeof result);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      status = egis0575_e_match_full (&gallery, &probe, &result);
      allocation_fail_at = 0;
      g_assert_cmpuint (allocation_count, >=, fail_at);
      g_assert_cmpint (status, ==, -1);
      g_assert_cmpint (result.score, ==, 0);
      g_assert_cmpint (result.votes, ==, 0);
      g_assert_cmpint (result.rotation, ==, 0);
      g_assert_cmpint (result.dx, ==, 0);
      g_assert_cmpint (result.dy, ==, 0);
      g_assert_cmpint (result.rescued, ==, 0);

      memset (&enrollment_result, 0xa5, sizeof enrollment_result);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      status = egis0575_e_enroll_same_placement (&gallery, &probe, &enrollment_result);
      allocation_fail_at = 0;
      g_assert_cmpuint (allocation_count, >=, fail_at);
      g_assert_cmpint (status, ==, -1);
      g_assert_cmpint (enrollment_result.score, ==, 0);
      g_assert_cmpint (enrollment_result.votes, ==, 0);
      g_assert_cmpint (enrollment_result.rotation, ==, 0);
      g_assert_cmpint (enrollment_result.dx, ==, 0);
      g_assert_cmpint (enrollment_result.dy, ==, 0);
      g_assert_cmpint (enrollment_result.rescued, ==, 0);

      allocation_count = 0;
      allocation_fail_at = fail_at;
      status = egis0575_e_match (&gallery, &probe, &votes);
      allocation_fail_at = 0;
      g_assert_cmpuint (allocation_count, >=, fail_at);
      g_assert_cmpint (status, ==, 0);
      g_assert_cmpint (votes, ==, 0);
      g_assert_cmpmem (gallery.features, records_size, original_gallery, records_size);
      g_assert_cmpmem (probe.features, records_size, original_probe, records_size);
      if (live)
        g_assert_cmpmem (probe.match_image.data, (gsize) probe.width * probe.height,
                         original_image, (gsize) probe.width * probe.height);
    }

  egis0575_e_image_free (&probe.match_image);
  match_set_clear (&gallery);
  match_set_clear (&probe);
}

/* Direct 103x52 inputs from the 3.7.1.1/3.7.2.1 internal DLL comparison.
 * These vectors do not include the Windows host preprocessing or WinBio API. */
static void
sensor_frame (guint8 *raw, gboolean structured)
{
  if (!structured)
    lcg_frame (raw, 103 * 52, 0x0575c0deu);
  else
    for (int y = 0; y < 52; y++)
      for (int x = 0; x < 103; x++)
        raw[y * 103 + x] = 45 + ((x * x + y * y) / 13 + x / 5 + y / 7) % 2 * 165;
}

static void
test_sensor_extract (gconstpointer data)
{
  gboolean structured = GPOINTER_TO_INT (data);
  guint8 raw[103 * 52], original[sizeof raw], serialized[65536];
  Egis0575EFeatureSet set = { 0 };
  const char *expected = structured ?
    "75c12d6b545601dd49fb7402fa481053682824dbb2ee84636be6de9277d5566d" :
    "586b6c9588cc7e46d50e9a368d3d88657a8dcd6b4b118d44f477999801cbe8f6";
  g_autofree gchar *digest = NULL;
  int length;

  sensor_frame (raw, structured);
  memcpy (original, raw, sizeof raw);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &set, EGIS0575_E_GEOMETRY_SENSOR, 0), ==, 0);
  g_assert_cmpint (set.width, ==, 180);
  g_assert_cmpint (set.height, ==, 91);
  g_assert_cmpint (set.count, ==, structured ? 183 : 202);
  g_assert_null (set.match_image.data);
  length = egis0575_e_serialize (&set, serialized, sizeof serialized);
  g_assert_cmpint (length, ==, 5 + (structured ? 12638 : 13949));
  digest = g_compute_checksum_for_data (G_CHECKSUM_SHA256, serialized + 5, length - 5);
  g_assert_cmpstr (digest, ==, expected);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
  match_set_clear (&set);
}

static void
test_geometry_compatibility (void)
{
  guint8 raw[103 * 52], a_bytes[65536], b_bytes[65536];
  Egis0575EFeatureSet a = { 0 }, b = { 0 };
  int length;

  sensor_frame (raw, FALSE);
  g_assert_cmpint (egis0575_e_extract (raw, &a), ==, 0);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &b, EGIS0575_E_GEOMETRY_LOCAL, 0), ==, 0);
  g_assert_cmpint (b.width, ==, 308);
  g_assert_cmpint (b.height, ==, 154);
  length = egis0575_e_serialize (&a, a_bytes, sizeof a_bytes);
  g_assert_cmpint (egis0575_e_serialize (&b, b_bytes, sizeof b_bytes), ==, length);
  g_assert_cmpmem (a_bytes, length, b_bytes, length);
  match_set_clear (&a);
  match_set_clear (&b);

  g_assert_cmpint (egis0575_e_extract_geometry (raw, &a, EGIS0575_E_GEOMETRY_SENSOR, 0), ==, 0);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &b, EGIS0575_E_GEOMETRY_SENSOR, 1), ==, 0);
  g_assert_cmpint (b.match_image.width, ==, 180);
  g_assert_cmpint (b.match_image.height, ==, 91);
  g_assert_nonnull (b.match_image.data);
  length = egis0575_e_serialize (&a, a_bytes, sizeof a_bytes);
  g_assert_cmpint (egis0575_e_serialize (&b, b_bytes, sizeof b_bytes), ==, length);
  g_assert_cmpmem (a_bytes, length, b_bytes, length);
  egis0575_e_image_free (&b.match_image);
  match_set_clear (&a);
  match_set_clear (&b);

  memset (&a, 0xa5, sizeof a);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &a, (Egis0575EGeometry) 42, 0), ==, -1);
  g_assert_cmpint (a.count, ==, 0);
  g_assert_null (a.features);
  g_assert_null (a.match_image.data);
  g_assert_cmpint (egis0575_e_extract_geometry (NULL, &a, EGIS0575_E_GEOMETRY_SENSOR, 0), ==, -1);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, NULL, EGIS0575_E_GEOMETRY_SENSOR, 0), ==, -1);
}

static void
test_image_stages (void)
{
  for (int height = 1; height <= 5; height++)
    {
      guint8 pixels[25], original[25];
      Egis0575EImage image = { .width = 5, .height = height, .data = pixels };
      gsize length = 5 * height;

      for (gsize i = 0; i < length; i++)
        pixels[i] = original[i] = i * 9;
      g_assert_cmpint (egis0575_e_image_invert (&image), ==, 0);
      for (gsize i = 0; i < length; i++)
        g_assert_cmpuint (pixels[i], ==, 255 - original[i]);
      g_assert_cmpint (egis0575_e_image_invert (&image), ==, 0);
      g_assert_cmpmem (pixels, length, original, length);
      g_assert_cmpint (egis0575_e_image_flip_vertical (&image), ==, 0);
      for (int y = 0; y < height; y++)
        g_assert_cmpmem (pixels + y * 5, 5, original + (height - 1 - y) * 5, 5);
      g_assert_cmpint (egis0575_e_image_flip_vertical (&image), ==, 0);
      g_assert_cmpmem (pixels, length, original, length);
    }
  Egis0575EImage invalid = { 0 };
  g_assert_cmpint (egis0575_e_image_invert (&invalid), ==, -1);
  g_assert_cmpint (egis0575_e_image_flip_vertical (&invalid), ==, -1);
  g_assert_cmpint (egis0575_e_image_invert (NULL), ==, -1);
  g_assert_cmpint (egis0575_e_image_flip_vertical (NULL), ==, -1);
}

static void
test_sensor_finalize (gconstpointer data)
{
  int target = GPOINTER_TO_INT (data);
  Egis0575EFeatureSet frames[EGIS0575_E_ENROLL_MAX_SAMPLES] = { 0 };
  Egis0575EFeatureSet *groups = NULL;
  int n_groups = 0;

  for (int i = 0; i < target; i++)
    {
      oracle_set_init (&frames[i], 12);
      frames[i].width = 180;
      frames[i].height = 91;
      for (int p = 0; p < 12; p++)
        {
          frames[i].features[p].x = 24 + p % 6 * 24;
          frames[i].features[p].y = 24 + p / 6 * 36;
        }
    }
  g_assert_cmpint (egis0575_e_enroll_finalize (frames, target, &groups, &n_groups), ==, -1);
  g_assert_null (groups);
  g_assert_cmpint (egis0575_e_enroll_finalize_geometry (frames, target, EGIS0575_E_GEOMETRY_SENSOR,
                                                      &groups, &n_groups), ==, 0);
  g_assert_cmpint (n_groups, ==, 1);
  g_assert_cmpint (groups[0].count, ==, 12);
  g_assert_cmpint (groups[0].width, ==, 180);
  g_assert_cmpint (groups[0].height, ==, 91);
  assert_engine_match (&groups[0], &frames[0], 1536, 12);
  match_set_clear (&groups[0]);
  g_clear_pointer (&groups, g_free);

  frames[0].width = 308;
  frames[0].height = 154;
  g_assert_cmpint (egis0575_e_enroll_finalize_geometry (frames, target, EGIS0575_E_GEOMETRY_SENSOR,
                                                      &groups, &n_groups), ==, -1);
  g_assert_null (groups);
  g_assert_cmpint (n_groups, ==, 0);
  g_assert_cmpint (egis0575_e_enroll_finalize_geometry (frames, target, EGIS0575_E_GEOMETRY_LOCAL,
                                                      &groups, &n_groups), ==, -1);
  g_assert_cmpint (egis0575_e_enroll_finalize_geometry (frames, target, (Egis0575EGeometry) 42,
                                                      &groups, &n_groups), ==, -1);
  for (int i = 0; i < target; i++)
    match_set_clear (&frames[i]);
}

static void
test_sensor_allocation_failure (gconstpointer data)
{
  gboolean live = GPOINTER_TO_INT (data);
  guint8 raw[103 * 52], original[sizeof raw];
  Egis0575EFeatureSet set = { 0 };
  guint allocations;

  sensor_frame (raw, FALSE);
  memcpy (original, raw, sizeof raw);
  allocation_count = 0;
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &set, EGIS0575_E_GEOMETRY_SENSOR, live), ==, 0);
  allocations = allocation_count;
  egis0575_e_image_free (&set.match_image);
  match_set_clear (&set);
  for (guint fail_at = 1; fail_at <= allocations; fail_at++)
    {
      memset (&set, 0xa5, sizeof set);
      allocation_count = 0;
      allocation_fail_at = fail_at;
      int result = egis0575_e_extract_geometry (raw, &set, EGIS0575_E_GEOMETRY_SENSOR, live);
      allocation_fail_at = 0;
      g_assert_cmpint (result, ==, -1);
      g_assert_cmpint (set.count, ==, 0);
      g_assert_null (set.features);
      g_assert_null (set.match_image.data);
      g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
    }
}

static void
test_match_rejects_mixed_geometry (void)
{
  guint8 raw[103 * 52];
  Egis0575EFeatureSet local_set = { 0 }, sensor_set = { 0 };
  Egis0575EMatchResult result;
  int votes = -1;

  sensor_frame (raw, TRUE);
  g_assert_cmpint (egis0575_e_extract (raw, &local_set), ==, 0);
  g_assert_cmpint (egis0575_e_extract_geometry (raw, &sensor_set, EGIS0575_E_GEOMETRY_SENSOR, 0), ==, 0);
  g_assert_cmpint (local_set.width, ==, 308);
  g_assert_cmpint (sensor_set.width, ==, 180);

  memset (&result, 0xa5, sizeof result);
  g_assert_cmpint (egis0575_e_match_full (&local_set, &sensor_set, &result), ==, -1);
  g_assert_cmpint (result.score, ==, 0);
  g_assert_cmpint (result.votes, ==, 0);
  g_assert_cmpint (egis0575_e_match (&sensor_set, &local_set, &votes), ==, 0);
  g_assert_cmpint (votes, ==, 0);

  match_set_clear (&local_set);
  match_set_clear (&sensor_set);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/egis0575/engine/noise-frame", test_noise_frame);
  g_test_add_func ("/egis0575/engine/pattern-frame", test_pattern_frame);
  g_test_add_func ("/egis0575/engine/deterministic", test_deterministic);
  g_test_add_func ("/egis0575/engine/matcher-filter-boundaries", test_matcher_filter_boundaries);
  g_test_add_func ("/egis0575/engine/matcher-boundaries", test_matcher_boundaries);
  g_test_add_func ("/egis0575/engine/match-mixed-geometry", test_match_rejects_mixed_geometry);
  g_test_add_func ("/egis0575/engine/enroll-same-placement", test_enroll_same_placement);
  g_test_add_func ("/egis0575/engine/enroll-decide", test_enroll_decide);
  g_test_add_func ("/egis0575/engine/enroll-finalize", test_enroll_finalize);
  g_test_add_func ("/egis0575/engine/collision-replacement", test_collision_replacement);
  g_test_add_func ("/egis0575/engine/transform-golden", test_transform_golden);
  g_test_add_func ("/egis0575/engine/noimage-used-and-repeated", test_noimage_used_and_repeated);
  g_test_add_func ("/egis0575/engine/invalid-angle-after-rotation", test_invalid_angle_after_rotation);
  g_test_add_data_func ("/egis0575/engine/match-tiny-image-width", GINT_TO_POINTER (1), test_match_rejects_tiny_image);
  g_test_add_data_func ("/egis0575/engine/match-tiny-image-height", GINT_TO_POINTER (2), test_match_rejects_tiny_image);
  g_test_add_func ("/egis0575/engine/noimage-first-assignment", test_noimage_first_assignment);
  g_test_add_func ("/egis0575/engine/live-extract", test_live_extract);
  g_test_add_data_func ("/egis0575/engine/geometry/sensor-noise", GINT_TO_POINTER (0), test_sensor_extract);
  g_test_add_data_func ("/egis0575/engine/geometry/sensor-structured", GINT_TO_POINTER (1), test_sensor_extract);
  g_test_add_func ("/egis0575/engine/geometry/compatibility", test_geometry_compatibility);
  g_test_add_func ("/egis0575/engine/image-stages", test_image_stages);
  g_test_add_data_func ("/egis0575/engine/geometry/finalize-8", GINT_TO_POINTER (8), test_sensor_finalize);
  g_test_add_data_func ("/egis0575/engine/geometry/finalize-10", GINT_TO_POINTER (10), test_sensor_finalize);
  g_test_add_data_func ("/egis0575/engine/geometry/finalize-20", GINT_TO_POINTER (20), test_sensor_finalize);
  g_test_add_data_func ("/egis0575/engine/allocation/sensor", GINT_TO_POINTER (0), test_sensor_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/allocation/sensor-live", GINT_TO_POINTER (1), test_sensor_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/allocation/extract", GINT_TO_POINTER (0), test_extract_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/allocation/extract-live", GINT_TO_POINTER (1), test_extract_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/allocation/match", GINT_TO_POINTER (0), test_match_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/allocation/match-live", GINT_TO_POINTER (1), test_match_allocation_failure);
  g_test_add_data_func ("/egis0575/engine/rescue/recompute", GINT_TO_POINTER (0), test_rescue_golden);
  g_test_add_data_func ("/egis0575/engine/rescue/no-image", GINT_TO_POINTER (1), test_rescue_golden);
  g_test_add_data_func ("/egis0575/engine/rescue/negative-priority", GINT_TO_POINTER (2), test_rescue_golden);
  g_test_add_data_func ("/egis0575/engine/rescue/outside-margin", GINT_TO_POINTER (3), test_rescue_golden);
  for (guint i = 0; i < G_N_ELEMENTS (noimage_goldens); i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/engine/noimage/%s", noimage_goldens[i].name);

      g_test_add_data_func (path, &noimage_goldens[i], test_noimage_golden);
    }

  return g_test_run ();
}
