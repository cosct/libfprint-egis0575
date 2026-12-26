/*
 * Offline EH575 Windows 3.7.2.1 preprocessing stages.
 * No sensor I/O, WinBio wrapping or runtime input policy is implemented here.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "egis0575-engine.h"

#define EGIS0575_P_WIDTH 103
#define EGIS0575_P_HEIGHT 52
#define EGIS0575_P_PIXELS (EGIS0575_P_WIDTH * EGIS0575_P_HEIGHT)
#define EGIS0575_P_CAL_FRAMES 3
#define EGIS0575_P_REPAIR_WINDOW 16
#define EGIS0575_P_REPAIR_MASK_BYTES (EGIS0575_P_PIXELS + 1)
#define EGIS0575_P_REPAIR_MAX_ROUNDS 2
#define EGIS0575_P_NO_DIRECTION 255u
#define EGIS0575_P_NO_PIXEL -1
#define EGIS0575_P_BAD_CENTER 2626
#define EGIS0575_P_MAX_BAD_PIXELS 2678
#define EGIS0575_P_DETECT_GRID_BYTES 6
#define EGIS0575_P_VDM_FINGER_THRESHOLD 185
#define EGIS0575_P_VDM_FINGER_PRESENT 29

#define EGIS0575_P_OK 0
#define EGIS0575_P_REJECT_MASK 1
#define EGIS0575_P_ERROR_ARGUMENT -1
#define EGIS0575_P_ERROR_STATISTICS -2
#define EGIS0575_P_ERROR_ALLOCATION -3

typedef struct
{
  uint8_t minimum;
  uint8_t maximum;
  uint8_t mean;
  uint32_t valid_pixels;
} Egis0575PStatistics;

/* Inputs must be three complete model-5 calibration frames. Output is 0/1;
 * a rejected basic mask is still returned. This is not the hardware 85D0 ABI. */
int egis0575_p_build_bad_mask (const Egis0575EImage frames[EGIS0575_P_CAL_FRAMES],
                             uint8_t *mask, size_t mask_length, uint32_t *bad_count);

/* Pure 0x26 6-byte detect-grid bad-pixel avoidance extracted from 85D0
 * ([x_start, x_end, x_step, y_start, y_end, y_step]). Shifts y then x with
 * alternating 0, +1, -1, +2, -2... within 103x52 to avoid mask[y*103+x] == 1;
 * falls back to {6, 96, 5, 5, 47, 6} when step is 0 or no shift succeeds. */
int egis0575_p_adjust_detect_grid (const uint8_t *mask, size_t mask_length,
                                  uint8_t grid[EGIS0575_P_DETECT_GRID_BYTES],
                                  uint32_t *used_fallback);

/* Explicit host inputs replace the DLL's TLS dependency. Only mask byte 1 is
 * excluded. All-bad input is rejected instead of reproducing division by zero.
 * Statistics/fill and the following byte-minimum subtraction are separate. */
int egis0575_p_statistics (Egis0575EImage *image, const uint8_t *mask,
                          size_t mask_length, uint8_t vdm_mean,
                          Egis0575PStatistics *statistics);
int egis0575_p_subtract_minimum (Egis0575EImage *image, const uint8_t *mask,
                                size_t mask_length, uint8_t vdm_mean,
                                Egis0575PStatistics *statistics);

/* Pure pixel stages accept positive dimensions with width*height <= INT_MAX.
 * Invalid arguments do not modify the image or scalar outputs. Arithmetic
 * preserves Windows signed-32 wrap and truncating division. Otsu excludes
 * intensities >=240 and retains the first best threshold. */
int egis0575_p_add_offset (Egis0575EImage *image, int32_t offset);
int egis0575_p_contrast_gain (Egis0575EImage *image, int32_t gain16);
int egis0575_p_otsu (const Egis0575EImage *image, uint8_t *threshold);
int egis0575_p_gain (const Egis0575EImage *image, int32_t target, int32_t *gain16);
int egis0575_p_contrast (Egis0575EImage *image, int32_t target);

/* Fixed model-5 inversion: flag 0 is NOT; nonzero is 255-min(255,3*p).
 * Actual native callers use flag 0. This does not include vertical flip. */
int egis0575_p_invert (Egis0575EImage *image, int32_t flag);

/* Pure 7A34 observable stages, not the source-global gate or a full pipeline.
 * Images must be 103x52. Four scores correspond to the original 8x8 corners
 * in top-left, top-right, bottom-left, bottom-right order. Failure leaves
 * caller-owned images and outputs unchanged. Offset is a nonnegative magnitude. */
int egis0575_p_corner_scores (const Egis0575EImage *image, uint8_t scores[4]);
int egis0575_p_normalize_corners (Egis0575EImage *image, int32_t black_flag,
                                uint32_t *offset);

/* Offline repair uses fixed model-5 geometry and window 16. All three low-level
 * APIs require mask_length == REPAIR_MASK_BYTES, including an explicit byte at
 * mask[5356]; this byte is not a guard or a
 * synthesized calibration value. Direction is the DLL's encoded value, not
 * degrees. NO_DIRECTION/NO_PIXEL are algorithm results, not API errors. */
int egis0575_p_repair_direction (const Egis0575EImage *image, const uint8_t *mask,
                                size_t mask_length, int32_t x, int32_t y,
                                uint32_t *code);
int egis0575_p_repair_interpolate (const Egis0575EImage *image, const uint8_t *mask,
                                  size_t mask_length, int32_t x, int32_t y,
                                  uint32_t bin, int32_t *value);

/* The low-level operation changes image/mask in row-major order. Rounds 0..2
 * are supported. A successful call returns the last-round unrepairable count
 * separately: OK does not mean every bad pixel was repaired. Invalid/alias
 * arguments leave caller data and outputs unchanged. Padding is not modified. */
int egis0575_p_repair_pixels (Egis0575EImage *image, uint8_t *mask,
                             size_t mask_length, int32_t rounds,
                             uint32_t *remaining);

/* A deterministic host wrapper, not the original B848 ABI. The N-byte
 * calibration mask remains read-only. Explicit padding seeds the owned working
 * mask; the extracted pair prepass may change it before two repair rounds.
 * No default padding or full preprocessing/template profile is provided. */
int egis0575_p_repair_calibrated (Egis0575EImage *image, const uint8_t *cal_mask,
                                 size_t cal_length, uint8_t padding,
                                 uint32_t *remaining);

/* Named offline host transforms, not template versions or capture state
 * machines. CAPTURE_SELECTED starts with one selected sensor frame before
 * 7D04/minshift; it does not implement A55C/A30C acquisition/best-frame loops. */
typedef enum
{
  EGIS0575_P_PROFILE_CAPTURE_SELECTED = 1,
  EGIS0575_P_PROFILE_BOOT = 2,
} Egis0575PProfile;

#define EGIS0575_P_PROFILE_QUALITY_MAX 256
#define EGIS0575_P_PROFILE_QUALITY_THRESHOLD 60
#define EGIS0575_P_BOOT_LOW_QUALITY 14

#define EGIS0575_P_STAGE_MINIMUM (1u << 0)
#define EGIS0575_P_STAGE_MASK_STATISTICS (1u << 1)
#define EGIS0575_P_STAGE_INVERT (1u << 2)
#define EGIS0575_P_STAGE_CORNERS (1u << 3)
#define EGIS0575_P_STAGE_QUALITY_INPUT (1u << 4)
#define EGIS0575_P_STAGE_CONTRAST (1u << 5)
#define EGIS0575_P_STAGE_REPAIR (1u << 6)
#define EGIS0575_P_STAGE_FLIP (1u << 7)

typedef struct
{
  Egis0575PProfile profile;
  const uint8_t *cal_mask;
  size_t cal_length;                       /* exactly 5356, always read-only */
  uint8_t fill_mean;                       /* normal 7D04 input, not a VDM image */
  uint8_t repair_padding;                  /* explicit host B848 replacement */
  int32_t background_control;              /* 33920 projection: nonzero skips corners */
  int32_t quality;                         /* caller-supplied AD80 result, 0..256 */
} Egis0575PProfileInputs;

typedef struct
{
  uint32_t completed_stages;
  uint32_t minimum;
  Egis0575PStatistics statistics;          /* valid only with MASK_STATISTICS */
  uint32_t corner_offset;
  int32_t quality;
  uint32_t quality_gate_passed;            /* diagnostic, not Linux live quality */
  uint32_t otsu;
  int32_t gain16;
  uint32_t repair_remaining;
  int32_t native_status;                   /* BOOT: A204 0/14, not a C API error */
} Egis0575PProfileResult;

/* Fixed model-5 composition on an owned working image. The supplied quality
 * belongs to the image after minimum/invert/optional-corners; AD80 itself is
 * not implemented by this API. BOOT <60 skips contrast/repair but still flips,
 * preserving A204/165F0's observable order. CAPTURE_SELECTED always finishes
 * the selected-frame transform, even when its quality diagnostic is <60.
 * Parameter/statistics/allocation failures leave all caller storage unchanged.
 * No full VDM blob, sensor I/O, default runtime policy or template is involved. */
int egis0575_p_profile_apply (Egis0575EImage *image,
                             const Egis0575PProfileInputs *inputs,
                             Egis0575PProfileResult *result);

/* Offline UMDF 3.7.2.1 AD80 quality stage on a 103x52 image (internally
 * resampled to 144x80, then 14E88 mode 0). This is NOT the six-class Engine
 * DLL classifier in egis0575-quality.c. Input is read-only; failure leaves
 * caller storage unchanged. */
typedef struct
{
  int32_t quality;                         /* 0..256 */
  int32_t corner4;                         /* 0..4 dark-corner count */
  int32_t corner8;                         /* 0..8 dark-corner/edge count */
  uint32_t mean;                           /* 0..255 resampled 144x80 mean */
} Egis0575PQualityResult;

int egis0575_p_quality (const Egis0575EImage *image,
                       Egis0575PQualityResult *result);

/* Offline UMDF 3.7.2.1 78B4 (vdm_finger_check_get): evaluates AD80 directly on
 * a 103x52 VDM frame and sets *finger_present to 1 when quality > 185 (matching
 * DLL status 29). quality_out is optional; failure leaves caller data unchanged. */
int egis0575_p_vdm_finger_check (const Egis0575EImage *vdm,
                                Egis0575PQualityResult *quality_out,
                                int *finger_present);

/* Self-contained variant of egis0575_p_profile_apply that computes AD80 via
 * egis0575_p_quality after minimum/invert/optional-corners rather than reading
 * an external score. inputs->quality must be 0. quality_out is optional. */
int egis0575_p_profile_apply_measured (Egis0575EImage *image,
                                      const Egis0575PProfileInputs *inputs,
                                      Egis0575PQualityResult *quality_out,
                                      Egis0575PProfileResult *result);

/* Offline UMDF 3.7.2.1 154E8 finger-presence and ridge-band check on a 103x52
 * image (132EC detect percentage + 13604 12-band ridge crossing count).
 * Input is read-only; failure leaves caller storage unchanged. */
#define EGIS0575_P_DETECT_PCT_NO_SPLIT (-2)

typedef struct
{
  int32_t ridge_bands;                     /* 0..12 passing scanline bands */
  int32_t detect_percentage;               /* 0..100, -2 if Otsu==0, 0 if skipped */
} Egis0575PFingerCheck;

int egis0575_p_finger_check (const Egis0575EImage *image,
                            int compute_percentage,
                            Egis0575PFingerCheck *result);

/* Offline deterministic multi-frame selector mirroring UMDF 3.7.2.1 A55C
 * (state 20, up to 5 frames) and A30C (state 21, up to 10 frames).
 * Callers feed each min-shifted 103x52 frame (before NOT/corners) with explicit
 * background_control (33920 projection). Does not perform USB I/O, contrast,
 * repair or final flip. Clear with egis0575_p_select_clear to wipe state. */
#define EGIS0575_P_SELECT_DOWN_MAX_FRAMES 5
#define EGIS0575_P_SELECT_BEST_MAX_FRAMES 10
#define EGIS0575_P_SELECT_FLAG_TINY_AREA 1u
#define EGIS0575_P_SELECT_FLAG_PARTIAL_AREA 8u

typedef enum
{
  EGIS0575_P_SELECT_STAGE_DOWN = 20,
  EGIS0575_P_SELECT_STAGE_BEST = 21,
  EGIS0575_P_SELECT_STAGE_DONE = 22,
} Egis0575PSelectStage;

typedef enum
{
  EGIS0575_P_SELECT_CONTINUE = 0,          /* feed next frame */
  EGIS0575_P_SELECT_DOWN_CONFIRMED = 15,   /* A55C confirmed finger -> STAGE_BEST */
  EGIS0575_P_SELECT_DOWN_FAILED = 14,      /* A55C failed after 5 frames */
  EGIS0575_P_SELECT_COMPLETE = 1,          /* A30C finished; best_image holds winner */
} Egis0575PSelectOutcome;

typedef struct
{
  Egis0575PSelectStage stage;
  int32_t down_frames;                     /* 0..5 frames checked in A55C */
  int32_t best_frames;                     /* 0..10 frames checked in A30C */
  int32_t prev_quality;                    /* TLS+0x48 last AD80 quality */
  int32_t max_intensity;                   /* TLS+0x58 max AD80 mean in A55C */
  int32_t best_quality;                    /* best frame's AD80 quality */
  int32_t best_corner8;                    /* best frame's AD80 corner8 */
  int32_t best_ridge_bands;                /* A55C accepted ridge_bands */
  int32_t best_detect_percentage;          /* A55C accepted detect_percentage */
  uint32_t area_flags;                     /* A30C *a2: 0, 1 (<=1), or 8 (2..7) */
  int32_t best_index;                      /* 1-based index across both stages */
  int has_best;
  uint8_t best_image[EGIS0575_P_PIXELS];   /* winning post-NOT/corner 103x52 frame */
} Egis0575PSelectState;

void egis0575_p_select_init (Egis0575PSelectState *state);
void egis0575_p_select_clear (Egis0575PSelectState *state);
int egis0575_p_select_step (Egis0575PSelectState *state,
                           const Egis0575EImage *minshifted_frame,
                           int32_t background_control,
                           Egis0575PSelectOutcome *outcome);
