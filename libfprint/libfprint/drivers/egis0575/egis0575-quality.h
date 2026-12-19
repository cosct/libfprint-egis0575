/*
 * Experimental, offline EH575/model-5 Windows image-type classifier.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <stdint.h>

#define EGIS0575_Q_RAW_WIDTH 103
#define EGIS0575_Q_RAW_HEIGHT 52
#define EGIS0575_Q_WIDTH 176
#define EGIS0575_Q_HEIGHT 88
#define EGIS0575_Q_FEATURES 8
#define EGIS0575_Q_CLASSES 6
#define EGIS0575_Q_PAIRS 15

/* These are the numerical DLL classes, not inferred dry/wet/finger labels.
 * Windows accepts class 3 in its active-console-session capture branch. This
 * experimental module neither reproduces that OS policy nor enables a gate. */
#define EGIS0575_Q_WINDOWS_ACCEPT_CLASS 3

#define EGIS0575_Q_ERROR_ALLOC -1
#define EGIS0575_Q_ERROR_HISTOGRAM -2
#define EGIS0575_Q_ERROR_ARGUMENT -3
/* The DLL divides by zero if no contrast block has coherence != 255. Do not
 * turn that undefined DLL path into a successful Linux classification. */
#define EGIS0575_Q_ERROR_STATISTICS -4

typedef struct
{
  int     image_type;             /* Final class, or one of the errors above. */
  int     model_class;            /* Pairwise vote winner, before RVA 0x8830. */
  int32_t features[EGIS0575_Q_FEATURES];
  /* Features, in DLL order:
   * 0: 256 - invalid direction-block fraction in Q8 (11x5 blocks)
   * 1/2: percent of dark/light 12x12 windows (stride 6)
   * 3: mean sum of local contrast ranges per eligible 16x16 block
   * 4: largest circular 10-bin direction share, percent; -1 if empty
   * 5: mean coherence of unmasked direction blocks
   * 6: number of corners with coherence > 80 (0..4)
   * 7: mean histogram-normalized intensity (before subsequent filters)
   */
  int32_t decisions[EGIS0575_Q_PAIRS]; /* Dot product minus bias, wrapping i32. */
  int     votes[EGIS0575_Q_CLASSES];  /* Ties select the lowest class number. */
  uint8_t histogram_threshold;
  uint8_t histogram_low_mean;
  uint8_t histogram_high_mean;
} Egis0575QResult;

/* Non-mutating, row-major byte inputs of exactly the stated dimensions.
 * Return the final class (0..5), or a negative error; result is required and
 * is initialized on every call. No global state, OS calls, sensor I/O, or
 * biometric persistence. Synthetic differential evidence is not a claim of
 * real-finger or production-gate validation. */
int egis0575_q_classify103 (const uint8_t *raw, Egis0575QResult *result);
int egis0575_q_classify176 (const uint8_t *image, Egis0575QResult *result);

/* Internal regression hook: run only scaling, model-5 discriminants/voting,
 * and the native threshold corrections on an eight-element feature vector.
 * This does not establish that the vector can occur for a real image. */
int egis0575_q_evaluate_features_for_test (const int32_t features[EGIS0575_Q_FEATURES],
                                         Egis0575QResult *result);
