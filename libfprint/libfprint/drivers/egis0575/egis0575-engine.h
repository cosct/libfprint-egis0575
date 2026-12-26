/*
 * EgisTec EH575 feature engine: function-level port of the Windows engine
 * EgisTouchFPEngine0575.dll 3.7.1.1 (Acer SFX14-41G driver package).
 *
 * This is the sensor model 5 (103x52) configuration of the DLL's own
 * pipeline, not a re-derivation: every function mirrors one DLL function and
 * cites its RVA. See docs/windows-engine-pipeline.md for the stage-by-stage
 * evidence and the emulator differential tests.
 *
 * Pure C, no GLib: also compiled into the standalone test harnesses.
 *
 * Copyright (C) 2026 cosct <cosct@outlook.com>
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

#include <stddef.h>
#include <stdint.h>

/* Sensor model 5 geometry: raw frame, engine input (area resample), and the
 * extractor's working resolution (bilinear resample by cfg[5] = 1792/1024). */
#define EGIS0575_E_RAW_WIDTH 103
#define EGIS0575_E_RAW_HEIGHT 52
#define EGIS0575_E_INPUT_WIDTH 176
#define EGIS0575_E_INPUT_HEIGHT 88
#define EGIS0575_E_SCALE 1792                    /* cfg[5]: x/1024 */

/* Algorithm geometry only, not a Windows preprocessing or template policy.
 * SENSOR is reserved for explicitly tagged experiments and offline comparisons. */
typedef enum
{
  EGIS0575_E_GEOMETRY_LOCAL,
  EGIS0575_E_GEOMETRY_SENSOR,
} Egis0575EGeometry;

/* Byte image: row-major, stride = width. */
typedef struct
{
  int      width;
  int      height;
  uint8_t *data;
} Egis0575EImage;

/* Int plane in Q13 (0..8191 for a byte image), row-major, stride = width. */
typedef struct
{
  int      width;
  int      height;
  int32_t *data;
} Egis0575EPlane;

/* Image helpers. */
int  egis0575_e_image_alloc (Egis0575EImage *image, int width, int height);
void egis0575_e_image_free (Egis0575EImage *image);
int  egis0575_e_plane_alloc (Egis0575EPlane *plane, int width, int height);
void egis0575_e_plane_free (Egis0575EPlane *plane);
/* In-place image stages; neither function implies a complete Windows pipeline. */
int egis0575_e_image_invert (Egis0575EImage *image);
int egis0575_e_image_flip_vertical (Egis0575EImage *image);

/* Resampling and conversion. Allocating stages return 0 on success, -1 on
 * allocation failure. */
int  egis0575_e_area_resample (uint8_t *data, int width_in, int height_in,
                               int width_out, int height_out);
int  egis0575_e_bilinear_resample (const Egis0575EImage *src, int width_out, int height_out,
                                   Egis0575EImage *out);
void egis0575_e_plane_from_image (Egis0575EPlane *plane, const Egis0575EImage *image);
int  egis0575_e_plane_convolve (Egis0575EPlane *plane, const int *taps, int len);

/* Binarisation and normalisation (RVA 0x11c60, 0x11e50, 0x7780, 0x120b0, 0x7a30 + 0x11bc0).
 * Blur/normalise return 0 on success, -1 on allocation failure; binarise
 * returns its nonnegative status, or -1 on allocation failure. */
unsigned int egis0575_e_image_mean_square_deviation (const Egis0575EImage *image);
int           egis0575_e_block_class (const Egis0575EImage *image, int x, int y,
                                      unsigned int mean_square_deviation, int *class_out);
int           egis0575_e_box_blur (Egis0575EImage *image, int radius);
int           egis0575_e_binarize (const Egis0575EImage *image, Egis0575EImage *out);
int           egis0575_e_normalize (Egis0575EImage *image);

/* Feature extraction (model 5 constants: radius 9, three channels). */
#define EGIS0575_E_CHANNELS 3
#define EGIS0575_E_DESC_BYTES 61           /* (3 * 162 comparison bits + 7) / 8 */

typedef struct
{
  int32_t  x, y;                          /* candidate pixel */
  int32_t  value;                         /* response there, clamped to 8191 */
  uint8_t  flag;                          /* curvature flag of that pixel */
  int16_t  angle;                         /* dominant orientation, degrees; -1: none */
  uint8_t  desc[EGIS0575_E_DESC_BYTES];
  int8_t   priority;                      /* DLL record +0x0d / payload byte 7 */
} Egis0575EFeature;

typedef struct
{
  int              count;
  int              width, height;
  uint8_t          binarize_status;
  Egis0575EFeature *features;
  Egis0575EImage   match_image;             /* live probe only, never serialized */
} Egis0575EFeatureSet;

typedef struct
{
  Egis0575EPlane  grad_x;                 /* d/dx of the smoothed image */
  Egis0575EPlane  grad_y;                 /* d/dy */
  Egis0575EPlane  image;                  /* smoothed Q13 image */
  Egis0575EPlane  response;               /* candidates are its local maxima */
  Egis0575EImage  flags;                  /* normalised binary image, then curvature flags */
  int            *pos_x;                  /* Q16 subpixel positions */
  int            *pos_y;
  int             width, height;
  uint8_t         binarize_status;
} Egis0575EContext;

int  egis0575_e_context_prepare (Egis0575EContext *context, const Egis0575EImage *resampled);
int  egis0575_e_context_planes (Egis0575EContext *context);
void egis0575_e_context_clear (Egis0575EContext *context);
int  egis0575_e_detect (Egis0575EContext *context, Egis0575EFeatureSet *set);
/* Returns 0 on success, -1 on allocation failure. */
int  egis0575_e_refine (Egis0575EFeatureSet *set, Egis0575EContext *context);
void egis0575_e_describe (Egis0575EFeatureSet *set, Egis0575EContext *context);

/* Whole chain of one raw 103x52 frame: area resample, bilinear resample,
 * binarise, normalise, planes, detect, refine, describe. Returns 0 on success,
 * -1 on allocation failure, leaving set empty on failure. */
int  egis0575_e_extract (const uint8_t *raw, Egis0575EFeatureSet *set);
int  egis0575_e_extract_live (const uint8_t *raw, Egis0575EFeatureSet *set);
/* LOCAL preserves 176x88 -> 308x154; SENSOR skips the first resample and
 * extracts 103x52 -> 180x91. No Windows host preprocessing is applied here. */
int  egis0575_e_extract_geometry (const uint8_t *raw, Egis0575EFeatureSet *set,
                                  Egis0575EGeometry geometry, int keep_image);

/* Serialised feature set (the DLL's layout with its obfuscation cipher left
 * out): 0x44, 24-bit length, 0x45, header, records. Returns the size. */
int  egis0575_e_detect_count_for_test (const Egis0575EContext *context);
int  egis0575_e_cells_for_test (const Egis0575EContext *context, int cell, int32_t x0, int32_t y0,
                              int angle, int32_t *means);
int  egis0575_e_orientation_for_test (const Egis0575EContext *context, int x, int y);
int  egis0575_e_serialize (const Egis0575EFeatureSet *set, uint8_t *buffer, int capacity);

typedef struct
{
  int score;
  int votes;
  int rotation;
  int dx, dy;
  int rescued;
} Egis0575EMatchResult;

/* Model-5 enrollment same-placement thresholds from FUN_18000d110's config:
 * cfg[0x1d] = 5, cfg[0x1e] = 240. */
#define EGIS0575_E_ENROLL_SAME_SCORE 240
#define EGIS0575_E_ENROLL_SAME_MIN_VOTES 2
#define EGIS0575_E_ENROLL_SAME_SHIFT 20
#define EGIS0575_E_ENROLL_SAME_ROTATION 20

/* Compare one candidate press with a stored enrollment frame using the
 * Windows same-placement predicate (FUN_18000d110). Returns 1 for same spot,
 * 0 otherwise, or -1 on invalid input/allocation failure. Optional match data
 * reports the ordinary DLL matcher result. Neither frame is modified. */
int egis0575_e_enroll_same_placement (const Egis0575EFeatureSet *gallery,
                                     const Egis0575EFeatureSet *candidate,
                                     Egis0575EMatchResult *match_out);

typedef enum
{
  EGIS0575_E_ENROLL_ACCEPT,
  EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED,
  EGIS0575_E_ENROLL_MATCH_FAILED,
} Egis0575EEnrollDecision;

/* Compare a candidate with every already-pooled frame. A high-similarity
 * candidate is still admitted, matching the observed D500 return-3 path. */
Egis0575EEnrollDecision egis0575_e_enroll_decide (
                                     const Egis0575EFeatureSet *gallery,
                                     int gallery_count,
                                     const Egis0575EFeatureSet *candidate,
                                     Egis0575EMatchResult *best_match_out);
/* Also identify the first highest-scoring same-placement frame (1-based,
 * zero for no such placement or a failed comparison). */
Egis0575EEnrollDecision egis0575_e_enroll_decide_indexed (
                                     const Egis0575EFeatureSet *gallery,
                                     int gallery_count,
                                     const Egis0575EFeatureSet *candidate,
                                     Egis0575EMatchResult *best_match_out,
                                     unsigned *same_stage_out);

/* Model-5 enrollment uses ten samples by default. The Windows registry can
 * raise or lower the accepted sample count within 8..20; the port keeps the
 * same bounded range for a caller-side policy override. Finalization applies
 * the DLL's directed match graph, merge and 170000-byte feature budget
 * (bfc0/d500/cee0/d2c0/cab0/c7e0/c570/c0f0). Input frames are not modified.
 * Output contains only serializable groups with at least five oriented
 * features; free each group's features and the returned array. Failure leaves
 * both outputs empty. */
#define EGIS0575_E_ENROLL_SAMPLES 10
#define EGIS0575_E_ENROLL_MIN_SAMPLES 8
#define EGIS0575_E_ENROLL_MAX_SAMPLES 20
#define EGIS0575_E_ENROLL_MAX_FEATURES 4096
#define EGIS0575_E_ENROLL_MAX_BYTES 170000
int egis0575_e_enroll_finalize (const Egis0575EFeatureSet *frames, int n_frames,
                               Egis0575EFeatureSet **groups_out, int *n_groups_out);
/* The caller must supply one geometry; mixed-size enrollment is rejected. */
int egis0575_e_enroll_finalize_geometry (const Egis0575EFeatureSet *frames, int n_frames,
                                        Egis0575EGeometry geometry,
                                        Egis0575EFeatureSet **groups_out, int *n_groups_out);

/* Match one gallery against one probe. Only the live probe needs an image for
 * the DLL's rescue branch; persisted v5 gallery records remain sufficient.
 * Neither input is modified. An absent image selects the feature-only branch.
 * match_full returns the nonnegative score, or -1 for invalid input/allocation
 * failure with a zeroed result. match returns zero score/votes on failure. */
int egis0575_e_match_full (const Egis0575EFeatureSet *gallery,
                          const Egis0575EFeatureSet *probe,
                          Egis0575EMatchResult *result);
int egis0575_e_match (const Egis0575EFeatureSet *gallery,
                      const Egis0575EFeatureSet *probe,
                      int *votes_out);
