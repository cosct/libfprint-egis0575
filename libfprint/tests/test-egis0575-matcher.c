/* Synthetic scorer regressions: no device access, images or biometric data.
 * Link the real matcher, not a copy of its correspondence implementation.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "../libfprint/drivers/egis0575/egis0575-matcher.h"

static void
flip_bits (Egis0575MFeature *feature, int count)
{
  for (int bit = 0; bit < count; bit++)
    feature->desc[bit / 8] ^= 1u << (bit % 8);
}

static void
init_pairs (Egis0575MFeatureSet *probe,
            Egis0575MFeatureSet *gallery,
            int                 count)
{
  memset (probe, 0, sizeof (*probe));
  memset (gallery, 0, sizeof (*gallery));
  probe->n = gallery->n = count;

  for (int i = 0; i < count; i++)
    {
      Egis0575MFeature *feature = &gallery->f[i];

      feature->x = 100 + (i % 12) * 12;
      feature->y = 100 + (i / 12) * 12;
      feature->orient = i % EGIS0575_M_N_ORIENT;
      /* Distinct Walsh words have pairwise Hamming distance 256. This
       * leaves each intended NN unique even after flipping up to 116 bits. */
      for (int bit = 0; bit < 512; bit++)
        if (__builtin_parity ((unsigned int) (i + 1) & bit))
          feature->desc[bit / 8] |= 1u << (bit % 8);

      probe->f[i] = *feature;
      probe->f[i].x += 4;
      probe->f[i].y += 4;
    }
}

static void
scatter_tail (Egis0575MFeatureSet       *probe,
              const Egis0575MFeatureSet *gallery,
              int                       first)
{
  for (int i = first; i < probe->n; i++)
    {
      probe->f[i].x = gallery->f[i].x + 80 + 32 * i;
      probe->f[i].y = gallery->f[i].y + 80;
    }
}

static void
assert_score (const Egis0575MFeatureSet *probe,
              const Egis0575MFeatureSet *gallery,
              int                       expected_score,
              int                       expected_votes)
{
  /* Descriptor/feature guards must be identical for the strict wrapper,
   * the direct strict entry point, and the relaxed geometric entry point. */
  for (int mode = 0; mode < 3; mode++)
    {
      int votes = -1;
      int score, without_votes;

      if (mode == 0)
        {
          score = egis0575_m_score (probe, gallery, &votes);
          without_votes = egis0575_m_score (probe, gallery, NULL);
        }
      else
        {
          int pos_tol = mode == 1 ? EGIS0575_M_POS_TOL_PX : EGIS0575_M_SC_POS_TOL_PX;
          double angle_tol = mode == 1 ? EGIS0575_M_ANGLE_TOL_DEG : EGIS0575_M_SC_ANGLE_TOL_DEG;

          score = egis0575_m_score_ex (probe, gallery, &votes, pos_tol, angle_tol);
          without_votes = egis0575_m_score_ex (probe, gallery, NULL, pos_tol, angle_tol);
        }

      g_test_message ("mode=%d score=%d votes=%d expected=%d/%d",
                      mode, score, votes, expected_score, expected_votes);
      g_assert_cmpint (score, ==, expected_score);
      g_assert_cmpint (votes, ==, expected_votes);
      g_assert_cmpint (without_votes, ==, expected_score);
    }
}

static void
test_valid_count (gconstpointer data)
{
  Egis0575MFeatureSet probe, gallery;
  int count = GPOINTER_TO_INT (data);

  init_pairs (&probe, &gallery, count);
  assert_score (&probe, &gallery, 128 * count, count);
  assert_score (&gallery, &probe, 128 * count, count);
}

static void
test_invalid_count (gconstpointer data)
{
  Egis0575MFeatureSet probe, gallery;
  int count = GPOINTER_TO_INT (data);

  init_pairs (&probe, &gallery, EGIS0575_M_MAX_FEATURES);
  probe.n = count;
  assert_score (&probe, &gallery, 0, 0);
  probe.n = EGIS0575_M_MAX_FEATURES;
  gallery.n = count;
  assert_score (&probe, &gallery, 0, 0);
}

static void
test_invalid_orientation (gconstpointer data)
{
  Egis0575MFeatureSet probe, gallery;
  int orientation = GPOINTER_TO_INT (data);

  init_pairs (&probe, &gallery, 11);
  for (int i = 0; i < probe.n; i++)
    probe.f[i].orient = gallery.f[i].orient = orientation;
  assert_score (&probe, &gallery, 0, 0);

  init_pairs (&probe, &gallery, 11);
  probe.f[10].orient = orientation;
  assert_score (&probe, &gallery, 0, 0);
  init_pairs (&probe, &gallery, 11);
  gallery.f[10].orient = orientation;
  assert_score (&probe, &gallery, 0, 0);
}

static void
init_many_to_one (Egis0575MFeatureSet *probe,
                  Egis0575MFeatureSet *gallery,
                  gboolean            distinct_distances)
{
  init_pairs (probe, gallery, 11);
  scatter_tail (probe, gallery, 5);
  for (int i = 0; i < gallery->n; i++)
    {
      memset (gallery->f[i].desc, i == 0 ? 0 : 0xff, EGIS0575_M_DESC_BYTES);
      memset (probe->f[i].desc, i < 5 ? 0 : 0xff, EGIS0575_M_DESC_BYTES);
      probe->f[i].orient = gallery->f[i].orient = 0;
      if (i < 5)
        {
          flip_bits (&probe->f[i], 50 + (distinct_distances ? i : 0));
          probe->f[i].x = gallery->f[0].x + i;
          probe->f[i].y = gallery->f[0].y + 4;
        }
    }
}

static void
test_many_to_one (void)
{
  Egis0575MFeatureSet probe, gallery;

  /* Reproduces the observed amplification shape with synthetic descriptors:
   * 11 features per side; the same target reused five times at Hamming 50.
   * The old scorer returns 5 * (128 - 50) = 390, above threshold 335. */
  init_many_to_one (&probe, &gallery, FALSE);
  assert_score (&probe, &gallery, 0, 0);
}

static void
test_nonreciprocal (void)
{
  Egis0575MFeatureSet probe, gallery;

  /* Every forward NN is unique and target 0 has a unique reverse NN.
   * The other four probes are still not reciprocal and cannot vote. */
  init_many_to_one (&probe, &gallery, TRUE);
  assert_score (&probe, &gallery, 0, 0);
}

static void
test_forward_ties (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 5);
  for (int i = 0; i < 5; i++)
    memcpy (gallery.f[i + 5].desc, gallery.f[i].desc, EGIS0575_M_DESC_BYTES);

  /* Two equidistant gallery descriptors per otherwise plausible probe;
   * reverse nearest neighbours alone would not reject these pairs. */
  assert_score (&probe, &gallery, 0, 0);
  assert_score (&gallery, &probe, 0, 0);
}

static void
test_reverse_ties (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 5);
  for (int i = 0; i < 5; i++)
    memcpy (probe.f[i + 5].desc, probe.f[i].desc, EGIS0575_M_DESC_BYTES);

  /* Forward NNs are unique, but each of the five targets is tied between
   * two equally close probes. Picking the first reverse NN is unsafe. */
  assert_score (&probe, &gallery, 0, 0);
  assert_score (&gallery, &probe, 0, 0);
}

static void
test_budget_before_cluster (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  for (int i = 0; i < gallery.n; i++)
    {
      flip_bits (&gallery.f[i], i < 5 ? 50 : 116);
      if (i >= 5)
        {
          probe.f[i].x = gallery.f[i].x + 84;
          probe.f[i].y = gallery.f[i].y + 84;
        }
    }

  /* Six unique but over-budget pairs must not choose the translation
   * instead of the five plausible reciprocal pairs. */
  assert_score (&probe, &gallery, 390, 5);
}

static void
test_ambiguity_before_cluster (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  for (int i = 0; i < 5; i++)
    flip_bits (&gallery.f[i], 50);
  for (int i = 5; i < gallery.n; i++)
    {
      memcpy (gallery.f[i].desc, gallery.f[5].desc, EGIS0575_M_DESC_BYTES);
      memcpy (probe.f[i].desc, gallery.f[5].desc, EGIS0575_M_DESC_BYTES);
      flip_bits (&probe.f[i], 50);
      probe.f[i].orient = gallery.f[i].orient = 0;
      probe.f[i].x = gallery.f[5].x + 84;
      probe.f[i].y = gallery.f[5].y + 84;
    }

  /* Six ambiguous pairs cannot displace five credible pairs, even though
   * their Hamming distances pass the budget. */
  assert_score (&probe, &gallery, 390, 5);
}

static void
test_hamming_boundary (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  for (int i = 0; i < gallery.n; i++)
    flip_bits (&gallery.f[i], EGIS0575_M_HAMMING_BUDGET);
  assert_score (&probe, &gallery, 11 * (128 - EGIS0575_M_HAMMING_BUDGET), 11);

  for (int i = 0; i < gallery.n; i++)
    gallery.f[i].desc[EGIS0575_M_HAMMING_BUDGET / 8] ^=
      1u << (EGIS0575_M_HAMMING_BUDGET % 8);
  assert_score (&probe, &gallery, 0, 0);
}

static void
test_inconsistent_geometry (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 0);
  assert_score (&probe, &gallery, 0, 0);
}

static void
test_independent_pair_floor (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 4);
  assert_score (&probe, &gallery, 0, 0);
  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 5);
  assert_score (&probe, &gallery, 5 * 128, 5);
}

static void
test_unexplained_penalty (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  scatter_tail (&probe, &gallery, 5);
  for (int i = 0; i < gallery.n; i++)
    {
      memset (gallery.f[i].desc, 0, EGIS0575_M_DESC_BYTES);
      gallery.f[i].desc[i / 8] = 1u << (i % 8);
      memcpy (probe.f[i].desc, gallery.f[i].desc, EGIS0575_M_DESC_BYTES);
      if (i >= 5)
        memset (probe.f[i].desc, 0xff, EGIS0575_M_DESC_BYTES);
    }

  /* The six excluded probes have tied raw NNs at Hamming 511. Their
   * original floor(h / 2) penalties must survive correspondence filtering.
   * Do not clamp a negative score or silently drop unexplained features. */
  assert_score (&probe, &gallery, 5 * 128 - 6 * (511 / 2), 5);
}

static void
assert_diag (const Egis0575MFeatureSet *probe,
             const Egis0575MFeatureSet *gallery)
{
  Egis0575MDiag diag;
  int votes = -1;
  int score = egis0575_m_score (probe, gallery, &votes);

  egis0575_m_diag (probe, gallery, &diag);

  /* The counting twin must agree with the verdict scorer on any fixture. */
  g_test_message ("score=%d diag.score=%d votes=%d n_good=%d legacy=%d",
                  score, diag.score, votes, diag.n_good, diag.legacy_score);
  g_assert_cmpint (diag.score, ==, score);
  g_assert_cmpint (diag.n_good, ==, votes);
}

static void
test_diag_mirrors_scorer (void)
{
  Egis0575MFeatureSet probe, gallery;

  init_pairs (&probe, &gallery, 11);
  assert_diag (&probe, &gallery);
  assert_diag (&gallery, &probe);

  scatter_tail (&probe, &gallery, 4);
  assert_diag (&probe, &gallery);

  init_many_to_one (&probe, &gallery, FALSE);
  assert_diag (&probe, &gallery);

  init_many_to_one (&probe, &gallery, TRUE);
  assert_diag (&probe, &gallery);
}

static void
assert_diag_zero (const Egis0575MDiag *diag)
{
  for (gsize offset = 0; offset < sizeof (*diag); offset += sizeof (int))
    g_assert_cmpint (*(const int *) ((const guint8 *) diag + offset), ==, 0);
}

static void
test_diag_counts (void)
{
  Egis0575MFeatureSet probe, gallery;
  Egis0575MDiag diag;

  /* Exact copies: every NN is unique and at distance 0. */
  init_pairs (&probe, &gallery, 11);
  egis0575_m_diag (&probe, &gallery, &diag);
  g_assert_cmpint (diag.set[0].pop_min, ==, 256);
  g_assert_cmpint (diag.set[0].pop_max, ==, 256);
  g_assert_cmpint (diag.set[0].pop_mean, ==, 256);
  g_assert_cmpint (diag.set[0].zero, ==, 0);
  g_assert_cmpint (diag.set[0].dup, ==, 0);
  g_assert_cmpint (diag.nn_min, ==, 0);
  g_assert_cmpint (diag.nn_le[0], ==, 11);
  g_assert_cmpint (diag.nn_le[EGIS0575_M_DIAG_NN_LEVELS - 1], ==, 11);
  g_assert_cmpint (diag.n_fwd, ==, 11);
  g_assert_cmpint (diag.n_cand, ==, 11);
  g_assert_cmpint (diag.n_inl, ==, 11);
  g_assert_cmpint (diag.n_good, ==, 11);
  g_assert_cmpint (diag.score, ==, 11 * 128);
  g_assert_cmpint (diag.legacy_score, ==, 11 * 128);

  /* The observed amplification shape: no reciprocal candidate for the strict
   * policy, while the forward-NN policy still scores 5 * (128 - 50) = 390. */
  init_many_to_one (&probe, &gallery, FALSE);
  egis0575_m_diag (&probe, &gallery, &diag);
  g_assert_cmpint (diag.n_fwd, ==, 11);
  g_assert_cmpint (diag.nn_le[0], ==, 6);
  g_assert_cmpint (diag.n_cand, ==, 0);
  g_assert_cmpint (diag.score, ==, 0);
  g_assert_cmpint (diag.legacy_inl, ==, 5);
  g_assert_cmpint (diag.legacy_good, ==, 5);
  g_assert_cmpint (diag.legacy_score, ==, 390);
  g_assert_cmpint (diag.set[0].zero, ==, 0);
  /* Five identical flipped descriptors and six identical all-ones ones. */
  g_assert_cmpint (diag.set[0].dup, ==, 9);
  g_assert_cmpint (diag.set[1].zero, ==, 1);
  g_assert_cmpint (diag.set[1].dup, ==, 9);

  /* Invalid inputs leave every count zero. */
  init_pairs (&probe, &gallery, 11);
  probe.n = 10;
  egis0575_m_diag (&probe, &gallery, &diag);
  assert_diag_zero (&diag);

  init_pairs (&probe, &gallery, 11);
  gallery.f[10].orient = 255;
  egis0575_m_diag (&probe, &gallery, &diag);
  assert_diag_zero (&diag);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_data_func ("/egis0575/matcher/count/min-valid", GINT_TO_POINTER (11), test_valid_count);
  g_test_add_data_func ("/egis0575/matcher/count/max-valid", GINT_TO_POINTER (120), test_valid_count);
  g_test_add_data_func ("/egis0575/matcher/count/negative", GINT_TO_POINTER (-1), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/zero", GINT_TO_POINTER (0), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/four", GINT_TO_POINTER (4), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/five", GINT_TO_POINTER (5), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/ten", GINT_TO_POINTER (10), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/over-max", GINT_TO_POINTER (121), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/count/int-max", GINT_TO_POINTER (G_MAXINT), test_invalid_count);
  g_test_add_data_func ("/egis0575/matcher/orientation/eleven", GINT_TO_POINTER (11), test_invalid_orientation);
  g_test_add_data_func ("/egis0575/matcher/orientation/255", GINT_TO_POINTER (255), test_invalid_orientation);
  g_test_add_func ("/egis0575/matcher/many-to-one", test_many_to_one);
  g_test_add_func ("/egis0575/matcher/nonreciprocal", test_nonreciprocal);
  g_test_add_func ("/egis0575/matcher/forward-ties", test_forward_ties);
  g_test_add_func ("/egis0575/matcher/reverse-ties", test_reverse_ties);
  g_test_add_func ("/egis0575/matcher/budget-before-cluster", test_budget_before_cluster);
  g_test_add_func ("/egis0575/matcher/ambiguity-before-cluster", test_ambiguity_before_cluster);
  g_test_add_func ("/egis0575/matcher/hamming-boundary", test_hamming_boundary);
  g_test_add_func ("/egis0575/matcher/inconsistent-geometry", test_inconsistent_geometry);
  g_test_add_func ("/egis0575/matcher/unexplained-penalty", test_unexplained_penalty);
  g_test_add_func ("/egis0575/matcher/independent-pair-floor", test_independent_pair_floor);
  g_test_add_func ("/egis0575/matcher/diag-mirrors-scorer", test_diag_mirrors_scorer);
  g_test_add_func ("/egis0575/matcher/diag-counts", test_diag_counts);

  return g_test_run ();
}
