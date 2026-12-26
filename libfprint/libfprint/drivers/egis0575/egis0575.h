/*
 * Egis Technology Inc. (aka. LighTuning) 0575 driver for libfprint
 * Press-snapshot architecture ported from the EH577 driver
 * (championswimmer/libfprint-eh577, commit b19955e, LGPL-2.1+):
 * Copyright (C) 2021 Animesh Sahu <animeshsahu19@yahoo.com>
 * Copyright (C) 2026 Arnav Gupta <dev@championswimmer.in>
 * EH575 adaptation for the fprintdriver research project
 * (https://github.com/cosct/fprintdriver):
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

/*
 * Device data
 */

#define EGIS0575_CONFIGURATION 1
#define EGIS0575_INTERFACE 0

/*
 * Device endpoints
 */

#define EGIS0575_EPOUT 0x01 /* ( 1 | FPI_USB_ENDPOINT_OUT ) */
#define EGIS0575_EPIN 0x82  /* ( 2 | FPI_USB_ENDPOINT_IN ) */

/* USB command packet tables live in egis0575-packets.h (included by egis0575.c). */

/*
 * The USB frame is 103x52, row-major with a 103-byte stride.
 *
 * On EH577 the rightmost 33 columns (src_x 70..102) are returned as hard zeros
 * by the firmware on every frame, so the responsive area is 70x52 there.
 * On EH575 a 600-frame column-activity experiment found all 103 columns
 * responsive (no dead zone); full width is the settled default.  The
 * EGIS0575_ACTIVE_WIDTH environment variable is kept for re-checking
 * other units (see the fprintdriver research repo, docs/comparison.md).
 */
#define EGIS0575_SENSOR_STRIDE_X 103          /* raw row stride (active + possible zero pad) */
#define EGIS0575_SENSOR_STRIDE_Y 52           /* raw rows */
#define EGIS0575_SENSOR_ACTIVE_WIDTH_DEFAULT 103
#define EGIS0575_IMGSIZE (EGIS0575_SENSOR_STRIDE_X * EGIS0575_SENSOR_STRIDE_Y)

#define EGIS0575_RESIZE 2

/* Shared by the driver and offline replay. The legacy engine profile can
 * collect up to six probes. Profile 1 submits just one selected exposure. */
#define EGIS0575_VERIFY_PROBE_FRAMES 6
#define EGIS0575_ENGINE_MIN_VOTES 5
#define EGIS0575_ENGINE_MATCH_SCORE 660

/* A fixed settle override takes precedence over experimental early
 * evaluation. The turn deadline stays anchored at first touch. */
#define EGIS0575_FINGER_SETTLE_MS_DEFAULT 250
#define EGIS0575_TURN_TIMEOUT_MS 1400
#define EGIS0575_EARLY_VERIFY_MS 150
#define EGIS0575_STABLE_SPAN_MS 80
#define EGIS0575_STABLE_FRAMES 3

/* A finger may already be down at startup. Require consecutive low-spread
 * idle samples, average up to WINDOW frames, then track drift with an EMA.
 * Historical idle std <= 9.9, structured presses >= 10.1. Low spread alone
 * cannot establish that the sensor is empty on every device. */
#define EGIS0575_BACKGROUND_WARMUP_FRAMES 3
#define EGIS0575_BG_AVG_WINDOW 4
#define EGIS0575_BG_UPDATE_MAX_STD 10.0

/*
 * Stage-2 processed-image quality gate (runs on the final resized snapshot
 * geometry).
 *
 * Acceptance criteria (applied after median denoise + stretch5 enhancement):
 * - grain < 6.000%          (GRAIN_PCT_X1000 = 6000)
 * - minutiae >= 1           (MIN_MINUTIAE = 0; code uses strict >)
 * - minutiae < 10           (strict less-than; too many = noise/grain artefacts)
 * - ridge pixels > 4000     (strict greater-than)
 *
 * stretch5 enhancement (p5..p99 → 20..245) is applied before NBIS extraction
 * but is NOT itself a rejection gate.
 */
#define EGIS0575_ENHANCE_STRETCH_LO_PCT 5
#define EGIS0575_ENHANCE_STRETCH_HI_PCT 99
#define EGIS0575_ENHANCE_STRETCH_OUT_LO 20
#define EGIS0575_ENHANCE_STRETCH_OUT_HI 245
#define EGIS0575_STAGE2_GRAIN_DIFF_THRESHOLD 25
#define EGIS0575_STAGE2_GRAIN_PCT_X1000 6000
#define EGIS0575_STAGE2_MIN_MINUTIAE 0
#define EGIS0575_STAGE2_MAX_MINUTIAE 10
#define EGIS0575_STAGE2_RIDGE_PIXEL_THRESHOLD 180
#define EGIS0575_STAGE2_MIN_RIDGE_PIXELS 4000

/*
 * Presence gate: coverage is the primary background-subtracted signal.
 * EH575 semantics differ from EH577: an empty frame is full-frame
 * low-intensity content (~5356 raw finger-like pixels), so a real press
 * REDUCES the raw finger-like count; raw >= 5300 therefore reads as
 * "no finger" and the count also feeds the weak-press degradation
 * heuristic in the sensor-health watchdog.  (EH577 for comparison:
 * no-finger <=173, finger-present >=1047.)
 */
#define EGIS0575_PRESENCE_MIN_COVERAGE_PCT 18
#define EGIS0575_PRESENCE_MIN_INTENSITY 10
#define EGIS0575_PRESENCE_MIN_RAW_FINGER_PIXELS 800

/* Weak-press degradation heuristic (sensor-health watchdog): a real press
 * pulls the raw finger-like count below this from the ~5356 idle baseline. */
#define EGIS0575_WEAK_PRESS_MAX_RAW_PIXELS 5300

/* A broken calibration read leaves a trailing run of this many identical
 * bytes (topni1 measured 0x3f); checked at SM_CAL_CHECK. */
#define EGIS0575_CAL_BROKEN_TAIL_RUN 100

/* Consecutive timeout-driven claim recycles within one action before the
 * sensor is declared wedged mid-action (a live sensor produces a frame
 * within a couple of recycles, which resets the counter). */
#define EGIS0575_TIMEOUT_RECOVERY_MAX 3

/* The cancel watchdog re-checks the capture loop at this interval. */
#define EGIS0575_CANCEL_WATCHDOG_MS 1000

/* Upper bound on how long a newly requested action waits for the previous
 * action's SM_DONE shutdown chain to drain before failing with BUSY. That
 * chain is 9 packets × 2 transfers at EGIS0575_TIMEOUT each (~36 s worst
 * case on a wedged sensor, see the deferred-close note below), so 40 s
 * covers it with margin; anything longer means the loop is stuck and the
 * action must fail instead of polling forever. */
#define EGIS0575_ACTION_START_WAIT_MAX_MS 40000

/* Deferred close: poll interval and retry cap while waiting for the capture
 * loop to wind down before the interface is released. The shutdown chain is
 * 9 packets × 2 transfers, each with a hard EGIS0575_TIMEOUT on a wedged
 * sensor (~36 s worst case); the cap must cover that — releasing the
 * interface with URBs in flight wedges the firmware (see dev_close). */
#define EGIS0575_CLOSE_POLL_INTERVAL_MS 50
#define EGIS0575_CLOSE_POLL_MAX_RETRIES 720

/* USB commands time out after this many ms. */
#define EGIS0575_TIMEOUT 2000

/*
 * Milliseconds to pause after submitting a good image before restarting
 * polling to observe the real finger-off transition.
 */
#define EGIS0575_POST_CAPTURE_POLL_DELAY_MS 20

/*
 * Bound on frame reads per interface claim before recycling, as a wedge
 * safeguard.  EH577 measured ~8; EH575 (topni1 driver) polls hundreds of
 * frames within one claim without issue.  A low bound combined with the
 * calibration re-upload on recycle hammers the sensor (measured 1865
 * recycles in 3.5 min of idle polling -> firmware hang), so keep it loose.
 */
#define EGIS0575_MAX_FRAMES_PER_CLAIM 200
