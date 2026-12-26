/*
 * EH575 raw-frame statistics and NBIS Stage-2 snapshot quality pipeline.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include "drivers_api.h"
#include "egis0575.h"

gsize egis0575_count_finger_pixels_raw (FpiUsbTransfer *transfer);
gsize egis0575_count_nonzero_bytes (FpiUsbTransfer *transfer);
gboolean egis0575_frame_is_uniform (FpiUsbTransfer *transfer);
double egis0575_frame_pixel_std (FpiUsbTransfer *transfer);

FpImage *egis0575_background_snapshot (const guint8 *pixels, const guint8 *background,
                                       guint active_width, guint padded_width);

void egis0575_normalize_snapshot_image_for_stage2 (FpImage *img);
guint egis0575_histogram_percentile_value (const guint histogram[256],
                                           guint       total,
                                           guint       pct);
guint egis0575_enhance_snapshot_image_stretch5 (FpImage *img,
                                                guint   *out_p5,
                                                guint   *out_p99);
void egis0575_denoise_snapshot_median3x3 (FpImage *img);
guint egis0575_stage2_grain_pct_x1000 (FpImage *img);
gboolean egis0575_stage2_minutiae_count (FpImage *img, guint *out_minutiae);
gboolean egis0575_stage2_snapshot_quality_ok (FpImage *img,
                                              guint   *out_grain_pct_x1000,
                                              guint   *out_ridge_pixels,
                                              guint   *out_minutiae,
                                              guint   *out_stretch_p5,
                                              guint   *out_stretch_p99);

void egis0575_image_basic_stats (FpImage *img,
                                 guint   *out_min,
                                 guint   *out_max,
                                 guint   *out_mean);
void egis0575_image_tone_stats (FpImage *img,
                                guint   *out_mean,
                                guint   *out_low_rail_x1000,
                                guint   *out_high_rail_x1000);
