/*
 * EgisTec EH575 matcher: research port of a Windows-engine replica.
 * Historical calibration is not validation under the new conservative
 * correspondence policy. The Python structural reference lives in
 * scripts/egis_matcher.py; provenance of the extracted coefficients is
 * documented in docs/windows-engine-tables.md, both at
 * https://github.com/cosct/fprintdriver
 *
 * Pipeline: flat-field → 11-orientation ridge matched filter bank (taps
 * extracted from EgisTouchFPEngine0575.dll) → interest points on filter
 * response → 512-bit orientation-histogram descriptors (DLL pyramid
 * weights) → reciprocal unique Hamming NN (ties rejected in both
 * directions, budget applied before clustering) → translation-cluster
 * + angle-mode scoring.
 *
 * Pure C, no GLib: also compiled into the standalone cross-validation
 * harness (tools/egis0575-matcher-test.c).
 *
 * Copyright (C) 2026 cosct <cosct@outlook.com>
 * Copyright (C) 2026 fprintdriver research contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#pragma once

#include <stdint.h>

#define EGIS0575_M_DESC_BYTES 64          /* 512-bit top-tier descriptor */
#define EGIS0575_M_MAX_FEATURES 120
#define EGIS0575_M_MIN_FEATURES 11
#define EGIS0575_M_MIN_MATCHED 5
#define EGIS0575_M_HAMMING_BUDGET 115     /* of 512 */
#define EGIS0575_M_ANGLE_TOL_DEG 12.0
#define EGIS0575_M_POS_TOL_PX 8
#define EGIS0575_M_N_ORIENT 11

/* Verdict thresholds retained numerically from HISTORICAL calibration;
 * NOT validated under the new 11..120-feature, reciprocal-unique NN policy.
 * The C descriptor bits and score scale differ from the Python reference
 * (flat-field border handling and oriented-filter interpolation); policy
 * alignment does not imply exact numeric score parity.
 *
 * Historical calibration: 2026-09-13, 23 verify-run datasets (125 probes),
 * after the orientation-4 FIR kernel and tie-break fixes. Run-level maxima
 * were at least 349 for confident-genuine runs and at most 288 for
 * confident-impostor runs (321 including ambiguous runs). Those old results
 * motivated 335 and the unchanged agree floor 150 x 2 frames; they do not
 * establish current false-accept or false-reject performance.
 * (https://github.com/cosct/fprintdriver/blob/master/docs/windows-engine-tables.md). */
#define EGIS0575_M_MATCH_THRESHOLD 335
#define EGIS0575_M_AGREE_SCORE 150
#define EGIS0575_M_AGREE_FRAMES 2

/* Second-chance retry policy: opt-in, default off in the driver;
 * EGIS0575_SECOND_CHANCE=1 enables the wider geometric agree retry.
 * The scorer does not read this setting. Relaxed scoring retains the same
 * feature bounds, orientation validation and reciprocal-unique NN guards.
 * Historical replay/calibration predates this containment policy and does
 * not validate the retry or its false-accept performance under that policy. */
#define EGIS0575_M_SC_POS_TOL_PX 12
#define EGIS0575_M_SC_ANGLE_TOL_DEG 24.0

typedef struct
{
  uint16_t x, y;
  uint8_t  orient;                       /* winning orientation index 0..10 */
  uint8_t  desc[EGIS0575_M_DESC_BYTES];  /* 512 bits, MSB-first packing */
} Egis0575MFeature;

typedef struct
{
  int             n;
  Egis0575MFeature f[EGIS0575_M_MAX_FEATURES];
} Egis0575MFeatureSet;

/* Extract features from a processed grayscale image (w×h, row-major). */
void egis0575_m_extract (const uint8_t *img, int w, int h,
                         Egis0575MFeatureSet *out);

/* Conservative input policy: BOTH sets must contain 11..120 features,
 * each with orientation index 0..10, or score/votes are zero. Each gallery
 * target contributes at most one reciprocal unique NN vote, with Hamming
 * <= 115 before translation clustering. Score: sum(128-h) over consistent
 * matches minus the unchanged unexplained-feature penalty over raw NNs,
 * including excluded pairs. Returns n_good (votes) via *votes_out if non-NULL. */
int egis0575_m_score (const Egis0575MFeatureSet *probe,
                      const Egis0575MFeatureSet *gallery,
                      int *votes_out);

/* Same scoring with caller-supplied geometric tolerances (the strict
 * wrapper above uses EGIS0575_M_POS_TOL_PX / _ANGLE_TOL_DEG; the
 * second-chance retry uses the wider EGIS0575_M_SC_* pair). */
int egis0575_m_score_ex (const Egis0575MFeatureSet *probe,
                         const Egis0575MFeatureSet *gallery,
                         int    *votes_out,
                         int     pos_tol_px,
                         double  angle_tol_deg);

/* Numeric field diagnostics: counts only, so no descriptor, coordinate or
 * image content leaves the matcher. */
#define EGIS0575_M_DIAG_NN_LEVELS 8

typedef struct
{
  int n;
  int pop_min, pop_mean, pop_max;          /* descriptor popcounts */
  int zero;                                /* all-zero descriptors */
  int dup;                                 /* descriptors repeated within the set */
} Egis0575MSetDiag;

typedef struct
{
  Egis0575MSetDiag set[2];                 /* [0] probe, [1] gallery */
  int nn_min;                              /* smallest forward NN distance */
  int nn_le[EGIS0575_M_DIAG_NN_LEVELS];    /* forward NN distances <= 0, 32, 64, 96,
                                            * the budget, 150, 200, 256 (cumulative) */
  int n_fwd;                               /* forward NN pairs within the budget */
  int n_cand, n_inl, n_good, score;        /* strict policy stages; score == egis0575_m_score() */
  int legacy_inl, legacy_good, legacy_score; /* pre-hardening forward-NN policy */
} Egis0575MDiag;

void egis0575_m_diag_set (const Egis0575MFeatureSet *set,
                          Egis0575MSetDiag           *out);

/* Counting twin of egis0575_m_score() plus the same NN table scored by the
 * forward-NN-only policy the hardened scorer replaced. Invalid inputs (count
 * or orientation) leave every count zero. */
void egis0575_m_diag (const Egis0575MFeatureSet *probe,
                      const Egis0575MFeatureSet *gallery,
                      Egis0575MDiag             *out);
