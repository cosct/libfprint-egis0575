/*
 * Egis Technology Inc. (aka. LighTuning) 0575 driver for libfprint
 * Press-snapshot architecture ported from the EH577 driver
 * (championswimmer/libfprint-eh577, commit b19955e, LGPL-2.1+):
 * Copyright (C) 2021 Animesh Sahu <animeshsahu19@yahoo.com>
 * Copyright (C) 2026 Arnav Gupta <dev@championswimmer.in>
 * EH575 adaptation for the fprintdriver research tree.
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

/*
 * EH575 press-snapshot driver:
 * - calibration init (read → reset → upload; required for imaging on EH575)
 *   with PRE_INIT/POST_INIT kept as the error-retry path
 * - per-claim frame-read budget with release/re-claim + calibration re-upload
 * - warm-background subtraction, per-touch turn state machine
 * - median denoise + stretch5 + NBIS-based Stage-2 quality gate
 * - Windows model-5 extraction engine and feature-record matcher
 *   (egis0575-engine.c); v5 payloads retain the engine's serialized records,
 *   while the DLL image-resampling rescue stage remains outside the payload;
 *   full-width 103-column frames (EH575 has no dead columns)
 * - fast 120 ms poll cadence for 15 s after action start / finger events;
 *   experimental verify-time template feedback is opt-in, default off
 * - EGIS0575_ACTIVE_WIDTH / EGIS0575_SKIP_CALIBRATION env knobs kept for
 *   A/B experiments
 */

#define FP_COMPONENT "egis0575"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <nbis.h>

#include "egis0575.h"
#include "egis0575-engine.h"
#include "egis0575-quality.h"
#include "egis0575-matcher.h"
#include "drivers_api.h"

/*
 * ==================== Basic definitions ====================
 */

#define EGIS0575_ENROLL_FRAMES 12     /* legacy/v3 enrollment presses */

typedef enum
{
  EGIS0575_ENROLL_CANDIDATE_ACCEPT,
  EGIS0575_ENROLL_CANDIDATE_STAGE2_REJECT,
  EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW,
  EGIS0575_ENROLL_CANDIDATE_FEATURES_HIGH,
  EGIS0575_ENROLL_CANDIDATE_EXACT_DUPLICATE,
  EGIS0575_ENROLL_CANDIDATE_SAME_SPOT,
  EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED,
  EGIS0575_ENROLL_CANDIDATE_ENGINE_EXTRACT_FAILED,
  EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED,
  EGIS0575_ENROLL_CANDIDATE_SERIALIZE_FAILED,
} Egis0575EnrollCandidateResult;

typedef struct
{
  Egis0575EnrollCandidateResult result;
  int                          similarity;
  guint                        pairs;
  guint                        matched_stage;
} Egis0575EnrollCandidateCheck;

/* Local v3 same-spot gate; the Windows v5 placement predicate is implemented
 * in egis0575-engine.c. A rejected frame is not pooled and does not advance the
 * stage. Historical legacy-matcher calibration (2026-09-13, 130 probe frames)
 * found same-press p10=1889 vs cross-press max=642
 * (docs/enroll-sim-calibration.txt); it applies only to this v3 gate.
 * EGIS0575_ENROLL_SIM_THRESHOLD overrides the legacy gate (0 disables it). */
#define EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT 650
#define EGIS0575_ENROLL_SIM_MAX_REJECTS 4      /* fail enrollment after this many consecutive unusable or duplicate frames */

typedef enum
{
  EGIS0575_ENGINE_QUALITY_OFF,
  EGIS0575_ENGINE_QUALITY_SHADOW,
  EGIS0575_ENGINE_QUALITY_NATIVE,
} Egis0575EngineQuality;

typedef enum
{
  EGIS0575_ENGINE_INPUT_RAW,
  EGIS0575_ENGINE_INPUT_CENTERED,
} Egis0575EngineInput;

typedef struct
{
  int score;
  int votes;
} Egis0575EnginePair;

typedef struct
{
  gboolean matched;
  guint    valid_probes;
  int      best_score;
  int      best_votes;
  int      max_votes;
  guint    best_probe_index;
  guint    best_gallery_index;
} Egis0575EngineMatchSummary;

typedef struct
{
  guint spread;
  guint clipped;
  guint grain;
  int   features;
} Egis0575EnrollRank;

/* Only the leading candidate from this press survives between callbacks. */
typedef struct
{
  Egis0575EFeatureSet set;
  Egis0575EnrollRank  rank;
  gint64              started_us;
  guint               frames;
  guint               selected;
  guint               ridge_pixels;
  guint               minutiae;
  guint               stretch_p5, stretch_p99;
} Egis0575EnrollSelection;

typedef enum
{
  EGIS0575_CAL_SOURCE_NONE,
  EGIS0575_CAL_SOURCE_SENSOR,
  EGIS0575_CAL_SOURCE_PREVIOUS_SESSION,
  EGIS0575_CAL_SOURCE_TEMPLATE,
} Egis0575CalibrationSource;

typedef enum
{
  EGIS0575_CAL_VALID_NONE,
  EGIS0575_CAL_VALID_VDM_ONLY,
} Egis0575CalibrationValidity;

/* Local VDM provenance, not a full Windows calibration cache: neither its
 * scalar parameters nor bad-pixel mask are available. Generations identify
 * host-side blocks and successful uploads, not firmware revisions. */
typedef struct
{
  Egis0575CalibrationSource   source;
  Egis0575CalibrationValidity validity;
  guint64                     generation;
} Egis0575CalibrationBlockState;

typedef struct
{
  Egis0575CalibrationBlockState active;
  Egis0575CalibrationBlockState last_good;
  guint64                       data_generation;
  guint64                       upload_generation;
  guint64                       uploaded_data_generation; /* zero after release, before a valid 73 ACK */
} Egis0575CalibrationState;

/* Struct to share data across lifecycle */
struct _FpDeviceEgis0575
{
  FpDevice      parent;

  gboolean      running;
  FpiDeviceAction capture_action;           /* action owned by this loop, NONE after its completion */
  GCancellable *capture_action_cancellable; /* retained origin identity, never a later action's token */
  GCancellable *shutdown_cancellable;       /* independent of action cancellation */
  gboolean      shutdown_started;
  gboolean      shutdown_aborted;           /* deadline cancels/drains, never frees an active SSM */
  gint64        action_start_wait_since; /* bounded start wait for the previous loop's SM_DONE drain */
  GSource      *action_start_source;
  GCancellable *action_start_cancellable; /* identity of the waiting action */
  gboolean      stop;
  gboolean      finger_reported;
  gboolean      capture_armed;
  gboolean      waiting_for_lift; /* set on turn timeout or accepted frame; cleared on lift */

  guint         pgm_debug_counter;
  gint64        pgm_debug_last_capture_time;

  guint8       *background;
  guint         background_warmup_remaining; /* idle frames still to grab as baseline */
  gint64        background_warmup_started_at; /* bounded wait for a trustworthy idle baseline */

  const Packet *pkt_array;
  int           pkt_array_len;
  int           current_index;
  guint         frame_counter;
  guint         frame_reads_this_claim;
  gboolean      has_pre_init_run;

  guint8       *calibration;       /* active 5356-byte VDM block; only a fallback across actions */
  guint8       *last_session_cal;  /* previous validated VDM block; never skips the fresh read */
  Egis0575CalibrationState cal_state;
  guint         cal_read_recoveries; /* bounded reset+re-read attempts after a broken calibration read */
  gint64        last_finger_activity_ms; /* anchor for the deep-idle cadence */
  gboolean      cal_skip;          /* EGIS0575_SKIP_CALIBRATION=1: EH577-style, no cal */
  const Packet *cal_pkt_array;     /* child-SSM packet array being run */
  int           cal_pkt_len;
  int           cal_pkt_index;
  guint         cal_poll_iters;    /* bounded retry counter for status polls */

  gint64        finger_first_detected_time;
  gboolean      turn_open;

  gint64        waiting_for_lift_since; /* phantom-presence watchdog anchor */

  guint         active_width;      /* responsive columns of the 103-col frame */
  guint         padded_img_width;  /* active_width rounded up to a multiple of 4 */

  GPtrArray    *verify_probes;     /* Egis0575MFeatureSet* per collected probe */
  Egis0575MFeatureSet *verify_gallery;  /* unpacked enrolled feature frames */
  guint         verify_gallery_n;
  guint8       *embedded_cal;      /* current template's VDM block: fallback when the sensor read is broken */
  gboolean      cal_recovery_adopted; /* fallback awaiting the first warmup frame's structure check */

  Egis0575MFeatureSet *enroll_feats;    /* heap: legacy sets exceed the GObject instance limit */
  guint         enroll_stage;
  guint         enroll_candidate_counts[EGIS0575_E_ENROLL_MAX_SAMPLES]; /* Stage-2 evaluations per stage */
  gint          enroll_sim_threshold;  /* same-spot reject gate; 0 disables */
  guint         enroll_sim_rejects;    /* consecutive unusable or duplicate enrollment frames */

  guint         finger_settle_ms;     /* per-touch settle window (EGIS0575_FINGER_SETTLE_MS) */
  gboolean      adaptive_settle;
  guint8       *settle_reference;      /* one raw frame, wiped when the window closes */
  gint64        settle_reference_us;   /* elapsed time within this press */
  guint         settle_frames;
  gboolean      early_evaluated;
  gboolean      enroll_select;
  Egis0575EnrollSelection selection;
  gboolean      verify_feedback;      /* exact EGIS0575_VERIFY_FEEDBACK=1 opts in */
  GPtrArray    *feedback_cache;       /* Egis0575FeedbackEntry*, survives close like the calibration cache */

  gboolean      second_chance;        /* exact EGIS0575_SECOND_CHANCE=1 opts in */

  /* Default Windows engine port (EGIS0575_ENGINE=0 selects legacy): own
   * extraction and version-5 multi-frame templates. The feature-record matcher is
   * fail-closed at the unchanged 5-vote/660-score gate; the DLL's optional
   * image-resampling rescue path is not represented in the stored payload. */
  gboolean            engine_enroll;
  guint               engine_enroll_samples; /* default model-5 pool size, configurable 8..20 */
  guint               engine_enroll_attempts; /* post-Stage-2 candidate attempts */
  guint               engine_enroll_pooled; /* accepted payloads in the current pool */
  gboolean            engine_rescue;     /* exact EGIS0575_ENGINE_RESCUE=1, v5 verify only */
  Egis0575EngineQuality engine_quality;  /* default off; shadow/native are explicit experiments */
  Egis0575EngineInput  engine_enroll_input; /* configured at creation; recorded in new templates */
  Egis0575EngineInput  engine_verify_input; /* selected by the stored template */
  gboolean            quality_stage2_evaluated;
  int                 quality_native_class;
  GBytes             *engine_enroll_payloads[EGIS0575_E_ENROLL_MAX_SAMPLES];
  gboolean            engine_mode;      /* verify against a v5 template */
  Egis0575EngineMatchSummary engine_summary;
  Egis0575EnginePair *engine_pairs;     /* probe-major scores/votes for final diagnostics */
  Egis0575EFeatureSet *engine_gallery;
  guint               engine_gallery_n;
  guint               engine_enroll_rejects;
  guint8             *engine_raw;       /* preprocessed 103x52 frame of the current accepted capture */

  /* Last Stage-2 result, retained only to join the observation with the
   * engine extraction performed immediately after an accepted frame. */
  gboolean            quality_stage2_ok;
  guint               quality_grain_pct_x1000;
  guint               quality_ridge_pixels;
  guint               quality_minutiae;
  guint               quality_stretch_p5;
  guint               quality_stretch_p99;

  /* Per-frame AGC (port of the Windows et5xx_fetch_dynamic_intensity loop,
   * docs/windows-agc-threshold.md §2; EGIS0575_AGC=1 enables, default off
   * pending live verification). The measurement rides packets already in
   * the capture tables: the `62 67 03` block read returns 3 telemetry
   * bytes and the `60 0f` single read the sensor's current intensity
   * level, so the common case costs zero extra transfers. Adjustments only
   * run when the reading is pinned at a rail (the DLL's own condition) and
   * issue at most one `60 12` read plus one `61 0f`/`61 12` write. */
  gboolean      agc_enabled;
  gboolean      agc_patch_71;      /* EGIS0575_AGC_71=1: feed the measured byte into the 71 block */
  guint8        agc_b0, agc_b1;      /* last `62 67 03` telemetry pair */
  gboolean      agc_meas_fresh;      /* b0/b1 seen this cycle */
  guint8        agc_level;           /* last `60 0f` readback */
  gboolean      agc_level_valid;
  gboolean      agc_pending;         /* rail condition seen; act at SM_INIT */
  gint          agc_mode;            /* AGC_RAISE / AGC_LOWER / AGC_DECR_ROW */
  guint8        agc_write_seq[7];    /* pending `61 aa vv` built by the walk */
  Packet        shutdown_packets[EGIS0575_SHUTDOWN_PACKETS_LENGTH];  /* mutable copy: byte 5 of the 71 block tracks the measured intensity */
  guint8        shutdown_seqs[EGIS0575_SHUTDOWN_PACKETS_LENGTH][18];

  guint         startup_timeout_retries;
  guint         timeout_recoveries;   /* restarts since the last full raw frame */
  gboolean      transfer_in_flight;   /* one protocol transfer at a time; watchdog guard */

  gint64        last_full_init_time;  /* sensor-health watchdog anchors */
  gint64        weak_press_window_start;
  guint         weak_press_events;

  guint         close_poll_retries; /* close_poll_cb polls so far this close */
  gboolean      close_pending;      /* only finish_close may complete CLOSE */
  GSource      *close_poll_source;
  FpiSsm       *capture_ssm;        /* for the cancel watchdog */
  gboolean      cancel_watchdog_armed;
  GSource      *cancel_watchdog_source; /* pending watchdog timeout, if any */
};

/* State indices appear numeric in fpi-ssm debug logs ("egis0575-capture
 * entering state N"); this table is the legend: 0=CAL_START, 1=PRE_CAL_RESET,
 * 2/3=PRE_CAL_POLL, 4=CAL_PHASE_1, 5/6=CAL_POLL_2, 7=CAL_PHASE_3,
 * 8/9=CAL_POLL_4, 10=CAL_PHASE_5, 11/12=CAL_READ, 13=CAL_CHECK,
 * 14=PRE_RESET, 15/16=RESET_POLL, 17=POST_RESET, 18=CAL_ENTER,
 * 19=CAL_WRITE, 20=CAL_ACK, 21=INIT, 22..25=AGC_REQ/RESP/WRITE/ACK,
 * 26=START, 27/28=REQ/RESP, 29=DONE, 30=SHUTDOWN, 31=FINISH. */
enum sm_states {
  SM_CAL_START,
  SM_PRE_CAL_RESET,
  SM_PRE_CAL_POLL_REQ,
  SM_PRE_CAL_POLL_RESP,
  SM_CAL_PHASE_1,
  SM_CAL_POLL_2_REQ,
  SM_CAL_POLL_2_RESP,
  SM_CAL_PHASE_3,
  SM_CAL_POLL_4_REQ,
  SM_CAL_POLL_4_RESP,
  SM_CAL_PHASE_5,
  SM_CAL_READ_REQ,
  SM_CAL_READ_RESP,
  SM_CAL_CHECK,
  SM_PRE_RESET,
  SM_RESET_POLL_REQ,
  SM_RESET_POLL_RESP,
  SM_POST_RESET,
  SM_CAL_ENTER_REQ,
  SM_CAL_WRITE,
  SM_CAL_ACK,
  SM_INIT,
  SM_AGC_REQ,
  SM_AGC_RESP,
  SM_AGC_WRITE,
  SM_AGC_ACK,
  SM_START,
  SM_REQ,
  SM_RESP,
  SM_DONE,
  SM_SHUTDOWN,
  SM_FINISH,
  SM_STATES_NUM
};

/* AGC walk modes (branch structure copied from the DLL's
 * et5xx_fetch_dynamic_intensity; see the table comment below). */
enum agc_modes {
  AGC_RAISE,     /* b0 == 0: too dark -> raise the intensity level (cap 0x40) */
  AGC_LOWER,     /* b1 == 0xff: too bright -> lower the level (floor 0) */
  AGC_DECR_ROW,  /* b0 == 0 && b1 == 0xff: step the table-row register 0x12 down */
};

/* Child state machine that walks a static Packet array (calibration phases). */
enum packet_ssm_states {
  PACKET_SSM_REQ,
  PACKET_SSM_RESP,
  PACKET_SSM_LOOP,
  PACKET_SSM_DONE,
};

G_DECLARE_FINAL_TYPE (FpDeviceEgis0575, fpi_device_egis0575, FPI, DEVICE_EGIS0575, FpDevice);
G_DEFINE_TYPE (FpDeviceEgis0575, fpi_device_egis0575, FP_TYPE_DEVICE);

/* 16-level cumulative intensity table, extracted from
 * EgisTouchFP0575.dll v3.7.1.1 .rdata RVA 0x3dc10 (identical in the 2021
 * build where it sits as stack immediates in et5xx_fetch_dynamic_intensity).
 * The row in force is selected by register 0x12; the walk subtracts
 * table[k] from the scaled measurement per level step (see
 * docs/windows-agc-threshold.md §2). */
static const guint32 agc_intensity_table[16] = {
  0x0800, 0x395c, 0x42e1, 0x4c66, 0x508f, 0x5f33, 0x68cd, 0x7266,
  0x7c00, 0x859a, 0x8e66, 0x9800, 0xa19a, 0xab33, 0xb4cd, 0xbe66,
};

/* Multi-frame verify: collect up to this many quality-gated frames within one
 * touch turn and match the best one. */
#define EGIS0575_VERIFY_PROBE_FRAMES 6
#define EGIS0575_ENGINE_MIN_VOTES 5
#define EGIS0575_ENGINE_MATCH_SCORE 660

typedef enum
{
  EGIS0575_ENGINE_VERDICT_RETRY,
  EGIS0575_ENGINE_VERDICT_NO_MATCH,
  EGIS0575_ENGINE_VERDICT_MATCH,
} Egis0575EngineVerdict;

/* Idle duty cycling: the HW finger-status command (60 01) does not react
 * to presses on this sensor (measured: 1199 polls, constant 0x01), so idle
 * detection stays frame-based — but at a relaxed cadence. Continuous
 * full-rate capture (17ms cycle) cooks the sensor insensitive within
 * minutes; one capture per ~250ms (~7% duty) keeps sessions sustainable
 * with a quarter-second press latency. After IDLE_DEEP_AFTER_MS without
 * finger activity the poll drops to the deep-idle cadence (~3% duty,
 * ≤500 ms press latency), further easing long fprintd sessions (the
 * Windows driver goes fully silent between auth windows, protocol.md §7 —
 * fprintd's finger-status semantics forbid that, so this is the closest
 * portable approximation).
 *
 * While a verify/enroll action is live the cadence rises to
 * ACTIVE_FRAME_DELAY_MS: the finger typically lands within seconds of the
 * prompt, and the desensitization concern targets hour-long idle polling,
 * not a short auth window. The fast tier is time-boxed to
 * ACTIVE_FAST_WINDOW_MS after the action start / the last finger event
 * (last_finger_activity_ms is re-armed by both): a lockscreen left waiting
 * for minutes falls back to the idle tiers instead of sustaining the
 * elevated bus load. */
#define EGIS0575_ACTIVE_FRAME_DELAY_MS 120
#define EGIS0575_ACTIVE_FAST_WINDOW_MS 15000
#define EGIS0575_IDLE_FRAME_DELAY_MS 230
#define EGIS0575_IDLE_FRAME_DELAY_DEEP_MS 500
#define EGIS0575_IDLE_DEEP_AFTER_MS 30000

/* Sensor-health watchdog. Long continuous polling sessions degrade the
 * sensor into a semi-deaf state: real presses show coverage 2-5% instead
 * of 20-80% (raw_finger_pixels drops from the 5356 idle baseline into the
 * 5200s). Two defenses:
 *  - prophylactic: full re-init (incl. the 97 00 00 sensor reset inside
 *    the calibration chain) after this much continuous uptime;
 *  - reactive: this many weak-press frames inside the window means the
 *    sensor hears presses but cannot see them -> recover now. Tuned
 *    2026-09-16: at 20 the detector only caught a held-down finger on a
 *    fully deaf sensor; the observed post-session pattern is intermittent
 *    re-presses reading 1-16% coverage for ~20 s (verify-2 of the
 *    2026-09-16 5/5 run accumulated 15 weak frames and never triggered),
 *    so the bar drops to 8 — still above a couple of genuine light taps. */
#define EGIS0575_IDLE_REINIT_MS 600000
#define EGIS0575_WEAK_PRESS_EVENTS 8
#define EGIS0575_WEAK_PRESS_WINDOW_MS 8000

/* Startup: recycle the interface claim up to this many times if the first
 * pre-init packet times out. If still stuck after that, fail cleanly. */
#define EGIS0575_STARTUP_TIMEOUT_RECOVERY_MAX        2
#define EGIS0575_STARTUP_TIMEOUT_RECOVERY_DELAY_MS 250
#define EGIS0575_STARTUP_SETTLE_DELAY_MS           150

static void report_finger_status (FpDeviceEgis0575 *self, gboolean present, const char *reason);
static void calculate_finger_heuristics (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer,
                                         int *out_coverage, int *out_intensity);
static gsize count_finger_pixels_raw (FpiUsbTransfer *transfer);
static gboolean recycle_interface_claim (FpDevice *dev, const char *reason, GError **error);
static void cancel_watchdog_cb (FpDevice *dev, gpointer user_data);
static void capture_transfer_submit (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer,
                                     FpDevice *dev, FpiUsbTransferCallback callback);
static void agc_parse_response (FpDeviceEgis0575 *self, const Packet *pkt,
                                FpiUsbTransfer *transfer);
static void agc_reset_state (FpDeviceEgis0575 *self);
static void secure_wipe (void *p, gsize len);

static gboolean
calibration_block_is_broken (const guint8 *calibration)
{
  guint8 last = calibration[EGIS0575_IMGSIZE - 1];

  for (int i = EGIS0575_IMGSIZE - 2; i > EGIS0575_IMGSIZE - EGIS0575_CAL_BROKEN_TAIL_RUN; i--)
    if (calibration[i] != last)
      return FALSE;

  return TRUE;
}

static void
calibration_block_clear (guint8 **block)
{
  if (*block)
    secure_wipe (*block, EGIS0575_IMGSIZE);
  g_clear_pointer (block, g_free);
}

static void
calibration_clear_active (FpDeviceEgis0575 *self)
{
  calibration_block_clear (&self->calibration);
  memset (&self->cal_state.active, 0, sizeof (self->cal_state.active));
  self->cal_state.uploaded_data_generation = 0;
  self->cal_recovery_adopted = FALSE;
}

static void
calibration_clear_cached (FpDeviceEgis0575 *self)
{
  calibration_clear_active (self);
  calibration_block_clear (&self->last_session_cal);
  memset (&self->cal_state.last_good, 0, sizeof (self->cal_state.last_good));
}

/* Called after the existing read-tail or adopted idle-frame check. This
 * validates VDM only; the caller records its source independently. */
static void
calibration_mark_vdm_valid (FpDeviceEgis0575 *self)
{
  if (!self->cal_state.active.generation)
    self->cal_state.active.generation = ++self->cal_state.data_generation;
  self->cal_state.active.validity = EGIS0575_CAL_VALID_VDM_ONLY;
}

/* Do not promote a partial read or a not-yet-checked adopted block into the
 * previous-session fallback. The active pointer must be empty for a new read. */
static void
stash_calibration (FpDeviceEgis0575 *self)
{
  if (self->calibration && !self->cal_recovery_adopted &&
      !calibration_block_is_broken (self->calibration))
    {
      /* Preserve the existing tail check even if cancellation stopped between
       * the complete read callback and SM_CAL_CHECK. Upload is independent. */
      calibration_mark_vdm_valid (self);
      calibration_block_clear (&self->last_session_cal);
      self->last_session_cal = g_steal_pointer (&self->calibration);
      self->cal_state.last_good = self->cal_state.active;
    }
  calibration_clear_active (self);
}

/* Watchdog check + full recovery path. Called from the idle (no-finger)
 * branch of save_img with the raw frame available. */
static gboolean
sensor_health_watchdog (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer, FpiSsm *ssm, FpDevice *dev)
{
  gint64 now = g_get_monotonic_time ();
  int coverage = 0, intensity = 0;
  gboolean need_reinit = FALSE;

  if (now - self->last_full_init_time > EGIS0575_IDLE_REINIT_MS * 1000)
    {
      fp_warn ("Sensor-health watchdog: >%d s uptime; prophylactic full re-init",
               EGIS0575_IDLE_REINIT_MS / 1000);
      need_reinit = TRUE;
    }

  calculate_finger_heuristics (self, transfer, &coverage, &intensity);
  if (coverage >= 1 && coverage < EGIS0575_PRESENCE_MIN_COVERAGE_PCT &&
      count_finger_pixels_raw (transfer) < EGIS0575_WEAK_PRESS_MAX_RAW_PIXELS)
    {
      if (self->weak_press_window_start == 0 ||
          now - self->weak_press_window_start > EGIS0575_WEAK_PRESS_WINDOW_MS * 1000)
        {
          self->weak_press_window_start = now;
          self->weak_press_events = 0;
        }
      self->weak_press_events++;
      if (self->weak_press_events >= EGIS0575_WEAK_PRESS_EVENTS)
        {
          fp_warn ("Sensor-health watchdog: %u weak-press frames in window; sensor degraded, recovering",
                   self->weak_press_events);
          need_reinit = TRUE;
        }
    }

  if (!need_reinit)
    return FALSE;

  self->weak_press_events = 0;
  self->weak_press_window_start = 0;
  self->capture_armed = FALSE;
  report_finger_status (self, FALSE, "sensor recovery");

  /* Full recovery: recycle the claim, drop the cached calibration (forces
   * a fresh read + the in-protocol 97 00 00 sensor reset) and re-arm. */
  {
    g_autoptr(GError) error = NULL;

    if (!recycle_interface_claim (dev, "sensor-health recovery", &error))
      {
        fp_dbg ("Recovery claim recycle failed: %s", error->message);
        fpi_ssm_mark_failed (ssm, g_steal_pointer (&error));
        return TRUE;
      }
    calibration_clear_cached (self);
    fpi_ssm_jump_to_state_delayed (ssm, SM_CAL_START, EGIS0575_STARTUP_TIMEOUT_RECOVERY_DELAY_MS);
  }
  return TRUE;
}

/* Per-touch timing. A fixed settle override takes precedence over the
 * experimental v5 early evaluation. The turn deadline stays anchored at touch. */
#define EGIS0575_FINGER_SETTLE_MS_DEFAULT         250
#define EGIS0575_TURN_TIMEOUT_MS                  1400
#define EGIS0575_EARLY_VERIFY_MS                   150
#define EGIS0575_STABLE_SPAN_MS                     80
#define EGIS0575_STABLE_FRAMES                       3

/* Startup: require this many full, nonzero, low-spread idle frames before
 * arming detection. A client can request verify with a finger already down;
 * initial frames are not automatically trustworthy background samples. */
#define EGIS0575_BACKGROUND_WARMUP_FRAMES            3

/* Background refresh heuristic: historical samples had idle std < 10
 * (max 9.9) and structured press std >= 10.1 (p50 ~42). Reuse that gate at
 * every refresh site; these sample bounds are NOT a universal finger detector
 * or proof that a low-spread frame contains no finger. The EH577 raw<200 gate
 * never fires on EH575's full-frame low-intensity idle data. */
#define EGIS0575_BG_UPDATE_MAX_STD                10.0

/* After this wait, a low-spread idle frame may refresh a stuck baseline.
 * Elapsed time alone never proves that a structured press has been lifted.
 * The same budget bounds startup waiting for an idle background. */
#define EGIS0575_PHANTOM_LIFT_TIMEOUT_MS          4000

/* Bounded retries for the calibration status polls (60 2d / 60 35 / 60 00);
 * topni1 polled unbounded, but a wedged sensor must fail cleanly. */
#define EGIS0575_CAL_POLL_MAX_ITERS                500

/* Bounded recovery for a broken calibration read (uniform-tail block).
 * Observed 2026-09-14/15: after a capture session the read returns all-zero
 * blocks — the firmware invalidates its calibration RAM and regenerates it
 * in the background over seconds-to-minutes (in-chain 97 resets do not
 * speed it up; a USB port reset wedges the chain's polls for minutes, so
 * waiting is the only reliable heal). Recovery therefore: one immediate
 * re-read for transient corruption, adoption of the verify template's
 * embedded VDM block (current v3 prints — a VDM-only fallback carried through
 * fprintd storage), then patient 1 Hz re-reads until the
 * firmware rebuild finishes. Past the cap the action fails cleanly. */
#define EGIS0575_CAL_READ_MAX_RECOVERIES           7
#define EGIS0575_CAL_REREAD_DELAY_MS            1000

static const char *
packet_array_name (const Packet *pkt_array)
{
  if (pkt_array == EGIS0575_POST_CALIBRATION_PACKETS)
    return "post-cal";
  if (pkt_array == EGIS0575_POST_INIT_PACKETS)
    return "post-init";
  if (pkt_array == EGIS0575_PRE_INIT_PACKETS)
    return "pre-init";
  if (pkt_array == EGIS0575_CAL_PHASE_1_PACKETS)
    return "cal-1";
  if (pkt_array == EGIS0575_CAL_PHASE_3_PACKETS)
    return "cal-3";
  if (pkt_array == EGIS0575_CAL_PHASE_5_PACKETS)
    return "cal-5";
  if (pkt_array == EGIS0575_PRE_RESET_PACKETS)
    return "pre-reset";
  if (pkt_array == EGIS0575_POST_RESET_PACKETS)
    return "post-reset";
  if (pkt_array == EGIS0575_SHUTDOWN_PACKETS)
    return "shutdown";

  return "unknown";
}

/* Idle poll cadence: fastest while a client action waits for the finger,
 * fast after finger activity, deep after a quiet spell. */
static guint
idle_frame_delay_ms (FpDeviceEgis0575 *self, FpDevice *dev)
{
  FpiDeviceAction action = fpi_device_get_current_action (dev);
  gint64 now_ms = g_get_monotonic_time () / 1000;

  if ((action == FPI_DEVICE_ACTION_VERIFY || action == FPI_DEVICE_ACTION_ENROLL) &&
      self->last_finger_activity_ms != 0 &&
      now_ms - self->last_finger_activity_ms < EGIS0575_ACTIVE_FAST_WINDOW_MS)
    return EGIS0575_ACTIVE_FRAME_DELAY_MS;

  if (self->last_finger_activity_ms != 0 &&
      now_ms - self->last_finger_activity_ms >= EGIS0575_IDLE_DEEP_AFTER_MS)
    return EGIS0575_IDLE_FRAME_DELAY_DEEP_MS;

  return EGIS0575_IDLE_FRAME_DELAY_MS;
}

static void
report_finger_status (FpDeviceEgis0575 *self,
                      gboolean          present,
                      const char       *reason)
{
  if (self->finger_reported != present)
    fp_dbg ("Reporting finger %s (%s)", present ? "present" : "absent", reason);
  else
    fp_dbg ("Finger remains %s (%s)", present ? "present" : "absent", reason);

  /* Finger contact (or the end of one) keeps the fast idle cadence armed;
   * only a genuinely quiet sensor sinks to the deep-idle cadence. */
  if (present || self->finger_reported != present)
    self->last_finger_activity_ms = g_get_monotonic_time () / 1000;

  self->finger_reported = present;
  /* Publish one transition so a lift that ends verification never briefly
   * requests another touch. */
  fpi_device_report_finger_status (FP_DEVICE (self),
                                  present ? FP_FINGER_STATUS_PRESENT :
                                  self->capture_armed ? FP_FINGER_STATUS_NEEDED : FP_FINGER_STATUS_NONE);
}

/* Feature-template serialization:
 *   version 1: (y aa(qqyay)) — a version byte plus frames of features
 *              (x, y, orientation index, 64-byte descriptor);
 *   version 2: (y aa(qqyay) ay) — additionally embeds the 5356-byte
 *              calibration block captured at enroll time. The block is the
 *              VDM-only host fallback carried through fprintd's print
 *              storage, not the full Windows calibration state: when the
 *              sensor-side calibration read is invalidated (post-session all-zero
 *              block, §8 #3) the embedded copy is uploaded instead.
 *
 * The v0.2.0 driver wrote aa(qqay) and silently dropped the orientation
 * index even though scoring depends on it; prints stored in that format
 * cannot match after a reload and are rejected on unpack (re-enroll).
 * v3 marks signed-centered preprocessing and the reciprocal matcher policy.
 * v1/v2 cannot distinguish legacy clipping from the earlier untagged signed
 * pipeline. Reject them rather than silently mixing incompatible features. */
#define EGIS0575_TEMPLATE_VERSION 3

static GVariant *
pack_feature_frames (const Egis0575MFeatureSet *sets, guint n_sets,
                     const guint8 *calibration)
{
  GVariantBuilder outer;

  g_variant_builder_init (&outer, G_VARIANT_TYPE ("aa(qqyay)"));
  for (guint s = 0; s < n_sets; s++)
    {
      g_variant_builder_open (&outer, G_VARIANT_TYPE ("a(qqyay)"));
      for (int i = 0; i < sets[s].n; i++)
        {
          const Egis0575MFeature *f = &sets[s].f[i];

          g_variant_builder_add (&outer, "(qqy@ay)",
                                 f->x, f->y, f->orient,
                                 g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                            f->desc,
                                                            EGIS0575_M_DESC_BYTES,
                                                            1));
        }
      g_variant_builder_close (&outer);
    }

  return g_variant_new ("(y@aa(qqyay)@ay)",
                        (guint8) EGIS0575_TEMPLATE_VERSION,
                        g_variant_builder_end (&outer),
                        g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                   calibration,
                                                   calibration ? EGIS0575_IMGSIZE : 0,
                                                   1));
}

/* Biometric material (feature descriptors, probe/template frames) must not
 * linger in freed heap memory. glib 2.68 (our minimum) has no
 * g_explicit_bzero, so wipe through a volatile pointer the compiler cannot
 * elide. */
static void
secure_wipe (void *p, gsize len)
{
  volatile guint8 *v = p;

  while (len--)
    *v++ = 0;
}

static gboolean
feature_frames_equal (const Egis0575MFeatureSet *a, const Egis0575MFeatureSet *b)
{
  gboolean used[EGIS0575_M_MAX_FEATURES] = { FALSE };

  if (a->n != b->n || a->n < 0 || a->n > EGIS0575_M_MAX_FEATURES)
    return FALSE;
  for (int i = 0; i < a->n; i++)
    {
      int j;

      for (j = 0; j < b->n; j++)
        if (!used[j] && a->f[i].x == b->f[j].x && a->f[i].y == b->f[j].y &&
            a->f[i].orient == b->f[j].orient &&
            memcmp (a->f[i].desc, b->f[j].desc, EGIS0575_M_DESC_BYTES) == 0)
          {
            used[j] = TRUE;
            break;
          }
      if (j == b->n)
        return FALSE;
    }
  return TRUE;
}

static gboolean
unpack_feature_frames (GVariant             *data,
                       Egis0575MFeatureSet **out_sets,
                       guint                *out_n,
                       guint8              **out_cal)
{
  Egis0575MFeatureSet *sets;
  GVariant *frames;
  guint8 version;
  guint n_frames, fi;
  guint8 *cal_copy = NULL;

  *out_sets = NULL;
  *out_n = 0;
  if (out_cal)
    *out_cal = NULL;

  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("aa(qqay)")))
    {
      fp_warn ("Enrolled print uses the v0 template format (no orientation data); "
               "it is incompatible; re-enroll manually when ready");
      return FALSE;
    }

  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaa(qqyay))")))
    {
      g_variant_get (data, "(y@aa(qqyay))", &version, &frames);
      fp_warn ("Enrolled print has unsupported template version %u; preprocessing identity is required", version);
      g_variant_unref (frames);
      return FALSE;
    }
  else if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaa(qqyay)ay)")))
    {
      GVariant *cal;
      gsize cal_len = 0;
      gconstpointer cal_data;

      g_variant_get (data, "(y@aa(qqyay)@ay)", &version, &frames, &cal);
      if (version != EGIS0575_TEMPLATE_VERSION)
        {
          fp_warn ("Enrolled print has unsupported template version %u; preprocessing identity is required", version);
          g_variant_unref (frames);
          g_variant_unref (cal);
          return FALSE;
        }
      cal_data = g_variant_get_fixed_array (cal, &cal_len, 1);
      if (cal_len != 0 && cal_len != EGIS0575_IMGSIZE)
        {
          fp_warn ("Enrolled print embeds a %zu-byte calibration block (expected %d); ignoring it",
                   cal_len, EGIS0575_IMGSIZE);
        }
      else if (cal_len == EGIS0575_IMGSIZE)
        {
          /* Copied to the caller only on success: every FALSE return must
           * leave *out_cal NULL and wipe this copy before freeing. */
          cal_copy = g_memdup2 (cal_data, EGIS0575_IMGSIZE);
        }
      g_variant_unref (cal);
    }
  else
    return FALSE;

  n_frames = (guint) g_variant_n_children (frames);
  if (n_frames == 0 || n_frames > 64)
    {
      calibration_block_clear (&cal_copy);
      g_variant_unref (frames);
      return FALSE;
    }

  sets = g_new0 (Egis0575MFeatureSet, n_frames);

  for (fi = 0; fi < n_frames; fi++)
    {
      GVariant *frame = g_variant_get_child_value (frames, fi);
      guint nf = (guint) g_variant_n_children (frame);
      guint k;

      if (nf < EGIS0575_M_MIN_FEATURES || nf > EGIS0575_M_MAX_FEATURES)
        {
          g_variant_unref (frame);
          goto invalid_frames;
        }

      for (k = 0; k < nf; k++)
        {
          GVariant *feat = g_variant_get_child_value (frame, k);
          GVariant *desc;
          Egis0575MFeature *f = &sets[fi].f[k];
          gsize len = 0;
          const void *raw;

          g_variant_get (feat, "(qqy@ay)", &f->x, &f->y, &f->orient, &desc);
          raw = g_variant_get_fixed_array (desc, &len, 1);
          if (len != EGIS0575_M_DESC_BYTES || f->orient >= EGIS0575_M_N_ORIENT ||
              f->x >= ((EGIS0575_SENSOR_STRIDE_X + 3) / 4 * 4) * EGIS0575_RESIZE ||
              f->y >= EGIS0575_SENSOR_STRIDE_Y * EGIS0575_RESIZE)
            {
              g_variant_unref (desc);
              g_variant_unref (feat);
              g_variant_unref (frame);
              goto invalid_frames;
            }
          memcpy (f->desc, raw, EGIS0575_M_DESC_BYTES);
          g_variant_unref (desc);
          g_variant_unref (feat);
          for (guint previous = 0; previous < k; previous++)
            if (f->x == sets[fi].f[previous].x && f->y == sets[fi].f[previous].y)
              {
                g_variant_unref (frame);
                goto invalid_frames;
              }
          sets[fi].n++;
        }
      g_variant_unref (frame);
      for (guint previous = 0; previous < fi; previous++)
        if (feature_frames_equal (&sets[fi], &sets[previous]))
          goto invalid_frames;
    }
  g_variant_unref (frames);

  if (out_cal)
    *out_cal = g_steal_pointer (&cal_copy);
  else
    calibration_block_clear (&cal_copy);

  *out_sets = sets;
  *out_n = n_frames;
  return TRUE;

invalid_frames:
  calibration_block_clear (&cal_copy);
  g_variant_unref (frames);
  secure_wipe (sets, (gsize) n_frames * sizeof (*sets));
  g_free (sets);
  return FALSE;
}

/* ---- Windows engine templates (version 5) ----
 *
 * Each frame is stored as the engine's own serialised feature payload (the
 * bytes egis0575_e_serialize() produces after its length wrapper).
 * New (yyaay) prints tag the input policy; historical (yaay) prints used raw
 * sensor pixels. Verification follows the template rather than the enrollment
 * environment so a preprocessing change cannot silently mix the two domains. */
#define EGIS0575_ENGINE_TEMPLATE_VERSION_LEGACY 5
#define EGIS0575_ENGINE_TEMPLATE_VERSION 6
#define EGIS0575_ENGINE_STORED_MIN_FEATURES 5

static void
engine_set_clear (Egis0575EFeatureSet *set)
{
  if (!set)
    return;
  if (set->features)
    {
      secure_wipe (set->features, (gsize) MAX (set->count, 0) * sizeof (*set->features));
      g_free (set->features);
    }
  if (set->match_image.data)
    {
      secure_wipe (set->match_image.data,
                   (gsize) MAX (set->match_image.width, 0) * MAX (set->match_image.height, 0));
      egis0575_e_image_free (&set->match_image);
    }
  memset (set, 0, sizeof (*set));
}

/* Rebuild a feature set from a serialised payload (header 0x47, 11 bytes,
 * then 69-byte records). */
static gboolean
engine_set_parse (const guint8 *payload, gsize len, Egis0575EFeatureSet *set)
{
  guint count, width, height;

  memset (set, 0, sizeof (*set));
  /* payload starts at the 0x47 header: 11 bytes, then 69-byte records */
  if (!payload || len < 11 || payload[0] != 0x47 || payload[1] != 0x01)
    return FALSE;
  count = payload[2] | (payload[3] << 8);
  width = payload[4] | (payload[5] << 8);
  height = payload[6] | (payload[7] << 8);
  /* The feature payload is produced by the model-5 extractor. Keep malformed
   * or hand-crafted prints from turning the matcher into an unbounded parser
   * or allocator. */
  if (count < EGIS0575_ENGINE_STORED_MIN_FEATURES || count > EGIS0575_E_ENROLL_MAX_FEATURES ||
      width != 308 || height != 154 || payload[8] != EGIS0575_E_CHANNELS ||
      len != 11 + (gsize) count * 69)
    return FALSE;

  set->count = (int) count;
  set->width = (int) width;
  set->height = (int) height;
  set->binarize_status = payload[9];
  set->features = g_new0 (Egis0575EFeature, count);
  for (guint i = 0; i < count; i++)
    {
      const guint8 *record = payload + 11 + (gsize) i * 69;
      guint32 packed = record[3] | (record[4] << 8) | (record[5] << 16) | ((guint32) record[6] << 24);

      set->features[i].x = record[0] | ((int32_t) (packed >> 18 & 7) << 8);
      set->features[i].y = record[1] | ((int32_t) (packed >> 14 & 7) << 8);
      set->features[i].angle = (int16_t) (record[2] | ((packed >> 13 & 1) << 8));
      set->features[i].value = (int32_t) (packed & 0x1fff);
      set->features[i].flag = (guint8) (packed >> 22 & 1);
      set->features[i].priority = (int8_t) record[7];
      /* The serializer omits unoriented (-1) features. Stored angles are
       * canonical degrees, not arbitrary nine-bit values; coordinates are
       * pixels inside the declared model-5 image. */
      if (set->features[i].x >= set->width || set->features[i].y >= set->height ||
          set->features[i].angle >= 360)
        {
          engine_set_clear (set);
          return FALSE;
        }
      memcpy (set->features[i].desc, record + 8, EGIS0575_E_DESC_BYTES);
    }
  return TRUE;
}

/* Serialise one frame into a GBytes payload. */
static GBytes *
engine_set_pack (const Egis0575EFeatureSet *set)
{
  gsize capacity;
  g_autofree guint8 *buffer = NULL;
  int size;

  if (!set || set->count < 1 || set->count > EGIS0575_E_ENROLL_MAX_FEATURES ||
      (gsize) set->count > (G_MAXSIZE - 16) / 69)
    return NULL;
  capacity = 5 + 11 + (gsize) set->count * 69;
  if (capacity > G_MAXINT)
    return NULL;
  buffer = g_malloc0 (capacity);
  size = egis0575_e_serialize (set, buffer, (int) capacity);

  if (size <= 5)
    return NULL;
  return g_bytes_new (buffer + 5, (gsize) size - 5);
}

static GVariant *
pack_engine_frames (GBytes **payloads, guint n, Egis0575EngineInput input)
{
  GVariantBuilder outer;

  if (!payloads || n == 0 || n > EGIS0575_E_ENROLL_MAX_SAMPLES ||
      (input != EGIS0575_ENGINE_INPUT_RAW && input != EGIS0575_ENGINE_INPUT_CENTERED))
    return NULL;
  for (guint i = 0; i < n; i++)
    if (!payloads[i])
      return NULL;

  g_variant_builder_init (&outer, G_VARIANT_TYPE ("aay"));
  for (guint i = 0; i < n; i++)
    {
      gsize len = 0;
      const guint8 *data = g_bytes_get_data (payloads[i], &len);

      g_variant_builder_add (&outer, "@ay", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                                      data, len, 1));
    }
  return g_variant_new ("(yy@aay)", (guint8) EGIS0575_ENGINE_TEMPLATE_VERSION,
                        (guint8) input, g_variant_builder_end (&outer));
}

/* Unpack both historical raw and input-tagged v5 templates. */
static gboolean
unpack_engine_frames (GVariant *data, Egis0575EFeatureSet **out_sets, guint *out_n,
                      Egis0575EngineInput *out_input)
{
  g_autoptr(GVariant) frames = NULL;
  gboolean tagged_input = FALSE;
  guint8 version = 0, input = EGIS0575_ENGINE_INPUT_RAW;
  guint n;

  *out_sets = NULL;
  *out_n = 0;
  *out_input = EGIS0575_ENGINE_INPUT_RAW;
  if (!data)
    return FALSE;
  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yyaay)")))
    {
      tagged_input = TRUE;
      g_variant_get (data, "(yy@aay)", &version, &input, &frames);
    }
  else if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaay)")))
    g_variant_get (data, "(y@aay)", &version, &frames);
  else
    return FALSE;
  if ((tagged_input && version != EGIS0575_ENGINE_TEMPLATE_VERSION) ||
      (!tagged_input && version != EGIS0575_ENGINE_TEMPLATE_VERSION_LEGACY) ||
      (input != EGIS0575_ENGINE_INPUT_RAW && input != EGIS0575_ENGINE_INPUT_CENTERED))
    return FALSE;

  n = (guint) g_variant_n_children (frames);
  if (n == 0 || n > 64)
    return FALSE;

  Egis0575EFeatureSet *sets = g_new0 (Egis0575EFeatureSet, n);
  for (guint i = 0; i < n; i++)
    {
      g_autoptr(GVariant) payload = g_variant_get_child_value (frames, i);
      gsize len = 0;
      const guint8 *bytes = g_variant_get_fixed_array (payload, &len, 1);

      if (!engine_set_parse (bytes, len, &sets[i]))
        {
          for (guint k = 0; k <= i; k++)
            engine_set_clear (&sets[k]);
          g_free (sets);
          return FALSE;
        }
    }
  *out_sets = sets;
  *out_n = n;
  *out_input = input;
  return TRUE;
}

/* A probe needs both the best-score threshold and gallery-frame agreement.
 * Experimental second chance is opt-in and never used to authorize feedback.
 * Historical score calibration predates reciprocal matching and the signed
 * preprocessing pipeline; unchanged numbers are not a FAR guarantee. */
static gboolean
probe_matches_gallery (const Egis0575MFeatureSet *probe,
                       const Egis0575MFeatureSet *gallery,
                       guint                     gallery_n,
                       gboolean                  allow_second_chance,
                       int                      *best_out)
{
  int best = 0;
  guint agree = 0;

  for (guint g = 0; g < gallery_n; g++)
    {
      int s = egis0575_m_score (probe, &gallery[g], NULL);

      if (s > best)
        best = s;
      if (s >= EGIS0575_M_AGREE_SCORE)
        agree++;
    }

  if (allow_second_chance &&
      best >= EGIS0575_M_MATCH_THRESHOLD && agree < EGIS0575_M_AGREE_FRAMES)
    {
      guint relaxed = 0;

      for (guint g = 0; g < gallery_n; g++)
        if (egis0575_m_score_ex (probe, &gallery[g], NULL,
                                 EGIS0575_M_SC_POS_TOL_PX,
                                 EGIS0575_M_SC_ANGLE_TOL_DEG) >= EGIS0575_M_AGREE_SCORE)
          relaxed++;

      if (relaxed >= EGIS0575_M_AGREE_FRAMES)
        {
          fp_info ("Second chance: agree %u -> %u with relaxed tolerances (best %d)",
                   agree, relaxed, best);
          agree = relaxed;
        }
    }

  if (best_out)
    *best_out = best;
  return best >= EGIS0575_M_MATCH_THRESHOLD && agree >= EGIS0575_M_AGREE_FRAMES;
}

/* Field diagnostics, counts only: no descriptor, coordinate or image
 * content. They show where a verdict lost its correspondences, next to the
 * forward-NN policy the hardened scorer replaced, and are computed only when
 * debug logging would show them. */
#define SET_DIAG_FMT "n=%d pop=%d/%d/%d zero=%d dup=%d"
#define SET_DIAG_ARGS(s) (s)->n, (s)->pop_min, (s)->pop_mean, (s)->pop_max, (s)->zero, (s)->dup

static gboolean
field_diag_enabled (void)
{
  return !g_log_writer_default_would_drop (G_LOG_LEVEL_DEBUG, G_LOG_DOMAIN);
}

static void
log_pair_diag (const char                    *what,
               guint                          a,
               const char                    *against,
               guint                          b,
               const Egis0575MFeatureSet     *probe,
               const Egis0575MFeatureSet     *gallery,
               const Egis0575MSetDiag        *probe_set,
               const Egis0575MSetDiag        *gallery_set)
{
  Egis0575MDiag d;

  egis0575_m_diag (probe, gallery, &d);
  fp_dbg ("Pair diag: %s %u vs %s %u: " SET_DIAG_FMT " | " SET_DIAG_FMT
          " | NN min=%d <=0:%d <=32:%d <=64:%d <=96:%d <=%d:%d <=150:%d <=200:%d <=256:%d"
          " | strict fwd=%d cand=%d inl=%d good=%d score=%d"
          " | forward-NN inl=%d good=%d score=%d",
          what, a, against, b,
          SET_DIAG_ARGS (probe_set), SET_DIAG_ARGS (gallery_set),
          d.nn_min, d.nn_le[0], d.nn_le[1], d.nn_le[2], d.nn_le[3],
          EGIS0575_M_HAMMING_BUDGET, d.nn_le[4], d.nn_le[5], d.nn_le[6], d.nn_le[7],
          d.n_fwd, d.n_cand, d.n_inl, d.n_good, d.score,
          d.legacy_inl, d.legacy_good, d.legacy_score);
}

/* One full line per (probe, gallery frame) and per (probe, first probe of
 * the same press). Labels are 1-based. */
static void
log_verify_probe_diag (FpDeviceEgis0575        *self,
                       const Egis0575MFeatureSet *fs)
{
  guint index = self->verify_probes->len;
  Egis0575MSetDiag probe_set;

  if (!field_diag_enabled ())
    return;

  egis0575_m_diag_set (fs, &probe_set);

  if (index > 1)
    {
      const Egis0575MFeatureSet *first = g_ptr_array_index (self->verify_probes, 0);
      Egis0575MSetDiag first_set;

      egis0575_m_diag_set (first, &first_set);
      log_pair_diag ("probe", index, "probe", 1, fs, first, &probe_set, &first_set);
    }

  for (guint g = 0; g < self->verify_gallery_n; g++)
    {
      Egis0575MSetDiag frame_set;

      egis0575_m_diag_set (&self->verify_gallery[g], &frame_set);
      log_pair_diag ("probe", index, "gallery", g + 1, fs, &self->verify_gallery[g],
                     &probe_set, &frame_set);
    }
}

/* Structure of the gallery a verify is about to use: each frame, then every
 * cross-frame pair under both policies. Enrolled frames come from separate
 * presses, so a forward-NN score at or above the enrollment same-spot gate
 * would mean two stages captured nearly the same press. */
static void
log_gallery_diag (FpDeviceEgis0575 *self)
{
  guint pairs = 0;
  guint strict_agree = 0, strict_match = 0, forward_agree = 0, forward_match = 0, repeated = 0;
  int strict_max = 0, forward_max = 0;
  gint same_spot = self->enroll_sim_threshold > 0 ?
                   self->enroll_sim_threshold : EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT;

  if (!field_diag_enabled ())
    return;

  for (guint i = 0; i < self->verify_gallery_n; i++)
    {
      Egis0575MSetDiag s;

      egis0575_m_diag_set (&self->verify_gallery[i], &s);
      fp_dbg ("Gallery diag: frame %u: " SET_DIAG_FMT, i + 1, SET_DIAG_ARGS (&s));
    }

  for (guint i = 0; i < self->verify_gallery_n; i++)
    for (guint j = i + 1; j < self->verify_gallery_n; j++)
      {
        Egis0575MDiag d;

        egis0575_m_diag (&self->verify_gallery[i], &self->verify_gallery[j], &d);
        pairs++;
        strict_max = MAX (strict_max, d.score);
        forward_max = MAX (forward_max, d.legacy_score);
        strict_agree += d.score >= EGIS0575_M_AGREE_SCORE;
        strict_match += d.score >= EGIS0575_M_MATCH_THRESHOLD;
        forward_agree += d.legacy_score >= EGIS0575_M_AGREE_SCORE;
        forward_match += d.legacy_score >= EGIS0575_M_MATCH_THRESHOLD;
        repeated += d.legacy_score >= same_spot;
      }

  fp_dbg ("Gallery diag: %u frames, %u cross-frame pairs: strict >=%d: %u, >=%d: %u, max %d | "
          "forward-NN >=%d: %u, >=%d: %u, >=%d: %u, max %d",
          self->verify_gallery_n, pairs,
          EGIS0575_M_AGREE_SCORE, strict_agree, EGIS0575_M_MATCH_THRESHOLD, strict_match, strict_max,
          EGIS0575_M_AGREE_SCORE, forward_agree, EGIS0575_M_MATCH_THRESHOLD, forward_match,
          same_spot, repeated, forward_max);
}

/* Each accepted enrollment frame, and its score against every earlier stage. */
static void
log_enroll_frame_diag (FpDeviceEgis0575        *self,
                       const Egis0575MFeatureSet *fs)
{
  Egis0575MSetDiag frame_set;

  if (!field_diag_enabled ())
    return;

  egis0575_m_diag_set (fs, &frame_set);
  fp_dbg ("Enroll diag: stage %u: " SET_DIAG_FMT, self->enroll_stage, SET_DIAG_ARGS (&frame_set));

  for (guint i = 0; i + 1 < self->enroll_stage; i++)
    {
      Egis0575MSetDiag earlier_set;
      Egis0575MDiag d;

      egis0575_m_diag_set (&self->enroll_feats[i], &earlier_set);
      egis0575_m_diag (fs, &self->enroll_feats[i], &d);
      fp_dbg ("Pair diag: stage %u vs stage %u: " SET_DIAG_FMT " | " SET_DIAG_FMT
              " | NN min=%d <=32:%d <=64:%d <=%d:%d <=150:%d <=256:%d"
              " | strict fwd=%d cand=%d inl=%d good=%d score=%d"
              " | forward-NN inl=%d good=%d score=%d",
              self->enroll_stage, i + 1,
              SET_DIAG_ARGS (&frame_set), SET_DIAG_ARGS (&earlier_set),
              d.nn_min, d.nn_le[1], d.nn_le[2], EGIS0575_M_HAMMING_BUDGET, d.nn_le[4], d.nn_le[5], d.nn_le[7],
              d.n_fwd, d.n_cand, d.n_inl, d.n_good, d.score,
              d.legacy_inl, d.legacy_good, d.legacy_score);
    }
}

/* Experimental verify feedback is disabled by default. When explicitly
 * enabled, a taught probe must itself strictly match the immutable enrolled
 * frames with margin; success by another probe or taught frame is not enough.
 * The in-memory cache survives close but never rewrites stored templates.
 * Deduplication and size caps limit growth, not biometric false-accept risk. */
#define EGIS0575_VERIFY_FEEDBACK_MIN_MARGIN 30
#define EGIS0575_VERIFY_FEEDBACK_MAX_FRAMES 16  /* 12 enrolled + up to 4 taught */
#define EGIS0575_VERIFY_FEEDBACK_MAX_PRINTS 4   /* cached galleries (one per enrolled finger) */

static void
feature_set_free (gpointer data)
{
  secure_wipe (data, sizeof (Egis0575MFeatureSet));
  g_free (data);
}

typedef struct
{
  GBytes              *enrolled_id;  /* serialized enrolled fpi-data: print identity */
  Egis0575MFeatureSet *frames;       /* enrolled frames first, then taught frames */
  guint                n_enrolled;   /* frames[0..n_enrolled) are never evicted */
  guint                n_frames;
  gint64               last_used;    /* LRU anchor for the per-print cache */
} Egis0575FeedbackEntry;

static void
feedback_entry_free (gpointer data)
{
  Egis0575FeedbackEntry *entry = data;

  g_bytes_unref (entry->enrolled_id);
  secure_wipe (entry->frames, entry->n_frames * sizeof (*entry->frames));
  g_free (entry->frames);
  g_free (entry);
}

static Egis0575FeedbackEntry *
feedback_cache_lookup (FpDeviceEgis0575 *self, GBytes *enrolled_id)
{
  if (!self->feedback_cache)
    return NULL;

  for (guint i = 0; i < self->feedback_cache->len; i++)
    {
      Egis0575FeedbackEntry *entry = g_ptr_array_index (self->feedback_cache, i);

      if (g_bytes_equal (entry->enrolled_id, enrolled_id))
        {
          entry->last_used = g_get_monotonic_time ();
          return entry;
        }
    }
  return NULL;
}

/* Cache a copy of the freshly unpacked enrolled gallery so later verifies of
 * the same print can pick up taught frames. Evicts the least-recently-used
 * print's gallery past EGIS0575_VERIFY_FEEDBACK_MAX_PRINTS. */
static Egis0575FeedbackEntry *
feedback_cache_store (FpDeviceEgis0575 *self, GBytes *enrolled_id,
                      const Egis0575MFeatureSet *gallery, guint gallery_n)
{
  Egis0575FeedbackEntry *entry;

  if (!self->feedback_cache)
    self->feedback_cache = g_ptr_array_new_with_free_func (feedback_entry_free);

  if (self->feedback_cache->len >= EGIS0575_VERIFY_FEEDBACK_MAX_PRINTS)
    {
      guint oldest = 0;

      for (guint i = 1; i < self->feedback_cache->len; i++)
        {
          Egis0575FeedbackEntry *e = g_ptr_array_index (self->feedback_cache, i);

          if (e->last_used < ((Egis0575FeedbackEntry *) g_ptr_array_index (self->feedback_cache, oldest))->last_used)
            oldest = i;
        }
      g_ptr_array_remove_index (self->feedback_cache, oldest);
    }

  entry = g_new0 (Egis0575FeedbackEntry, 1);
  entry->enrolled_id = g_bytes_ref (enrolled_id);
  /* Allocate with headroom for taught frames so feedback_teach can append. */
  entry->frames = g_malloc (MAX (gallery_n, EGIS0575_VERIFY_FEEDBACK_MAX_FRAMES) *
                            sizeof (Egis0575MFeatureSet));
  memcpy (entry->frames, gallery, gallery_n * sizeof (Egis0575MFeatureSet));
  entry->n_enrolled = gallery_n;
  entry->n_frames = gallery_n;
  entry->last_used = g_get_monotonic_time ();
  g_ptr_array_add (self->feedback_cache, entry);
  return entry;
}

/* Fold a confidently matched probe into the cached gallery for this print. */
static void
feedback_teach (FpDeviceEgis0575 *self, GBytes *enrolled_id,
                const Egis0575MFeatureSet *probe)
{
  Egis0575FeedbackEntry *entry = feedback_cache_lookup (self, enrolled_id);
  gint dedup_gate = self->enroll_sim_threshold > 0 ?
                    self->enroll_sim_threshold : EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT;
  int best_score = 0;

  if (!entry || !probe_matches_gallery (probe, entry->frames, entry->n_enrolled,
                                        FALSE, &best_score) ||
      best_score < EGIS0575_M_MATCH_THRESHOLD + EGIS0575_VERIFY_FEEDBACK_MIN_MARGIN)
    return;

  /* A hand-crafted enrolled blob can exceed the cap on its own (unpack
   * tolerates up to 64 frames); leave such galleries untouched. */
  if (entry->n_enrolled >= EGIS0575_VERIFY_FEEDBACK_MAX_FRAMES)
    return;

  /* Exact repeats are not independent evidence, even when ambiguous
   * descriptors leave their self-score below the historical similarity gate. */
  for (guint i = 0; i < entry->n_frames; i++)
    if (feature_frames_equal (probe, &entry->frames[i]) ||
        egis0575_m_score (probe, &entry->frames[i], NULL) >= dedup_gate)
      {
        fp_dbg ("Verify feedback: probe duplicates gallery frame %u; skipping", i);
        return;
      }

  if (entry->n_frames >= EGIS0575_VERIFY_FEEDBACK_MAX_FRAMES)
    {
      /* FIFO among taught frames; the enrolled frames stay pinned. */
      guint n_taught = entry->n_frames - entry->n_enrolled;

      if (n_taught > 1)
        memmove (&entry->frames[entry->n_enrolled], &entry->frames[entry->n_enrolled + 1],
                 (n_taught - 1) * sizeof (Egis0575MFeatureSet));
      entry->n_frames--;
    }

  entry->frames[entry->n_frames++] = *probe;
  fp_info ("Verify feedback: taught new frame (score %d, gallery now %u frames, %u taught)",
           best_score, entry->n_frames, entry->n_frames - entry->n_enrolled);
}

static void
clear_background (FpDeviceEgis0575 *self)
{
  g_clear_pointer (&self->background, g_free);
  self->background_warmup_started_at = 0;
}

static gsize
count_finger_pixels_raw (FpiUsbTransfer *transfer)
{
  gsize count = 0;

  for (gsize i = 0; i < transfer->actual_length; i++)
    {
      guint8 val = transfer->buffer[i];
      if (val > 15 && val < 150)
        count++;
    }

  return count;
}

static gsize
count_nonzero_bytes (FpiUsbTransfer *transfer)
{
  gsize nonzero = 0;

  for (size_t i = 0; i < transfer->actual_length; i++)
    if (transfer->buffer[i] != 0)
      nonzero++;

  return nonzero;
}

/* A frame whose every byte is identical (all-0x00 cold, all-0xFF broken
 * imaging) carries no structure. Healthy idle frames have a narrow but
 * non-zero spread, so uniformity is a clean "imaging is broken" signal. */
static gboolean
frame_is_uniform (FpiUsbTransfer *transfer)
{
  if (transfer->actual_length == 0)
    return TRUE;

  for (size_t i = 1; i < transfer->actual_length; i++)
    if (transfer->buffer[i] != transfer->buffer[0])
      return FALSE;

  return TRUE;
}

/* Population standard deviation for the empirical background heuristic;
 * low spread alone does not prove absence of a finger. */
static double
frame_pixel_std (FpiUsbTransfer *transfer)
{
  double sum = 0.0, sq = 0.0;
  gsize n = transfer->actual_length;

  if (n == 0)
    return 0.0;

  for (gsize i = 0; i < n; i++)
    {
      double v = transfer->buffer[i];
      sum += v;
      sq += v * v;
    }

  return sqrt (fmax (sq / n - (sum / n) * (sum / n), 0.0));
}

static void
settle_reference_clear (FpDeviceEgis0575 *self)
{
  if (self->settle_reference)
    {
      secure_wipe (self->settle_reference, EGIS0575_IMGSIZE);
      g_clear_pointer (&self->settle_reference, g_free);
    }
  self->settle_reference_us = 0;
  self->settle_frames = 0;
}

static void
press_samples_clear (FpDeviceEgis0575 *self)
{
  settle_reference_clear (self);
  engine_set_clear (&self->selection.set);
  self->selection = (Egis0575EnrollSelection) { 0 };
}

/* Linux experiment. Compare with the start of a stable run so slow drift
 * accumulates. Bound both whole-frame drift and localized motion. */
static gboolean
press_settled (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer, gint64 elapsed)
{
  guint delta = 0, changed = 0;

  if (elapsed >= self->finger_settle_ms * 1000)
    {
      settle_reference_clear (self);
      return TRUE;
    }
  if (!self->adaptive_settle || !self->engine_mode || self->early_evaluated ||
      fpi_device_get_current_action (FP_DEVICE (self)) != FPI_DEVICE_ACTION_VERIFY)
    return FALSE;
  if (transfer->actual_length != EGIS0575_IMGSIZE ||
      frame_pixel_std (transfer) < EGIS0575_BG_UPDATE_MAX_STD)
    {
      settle_reference_clear (self);
      return FALSE;
    }

  if (self->settle_reference)
    for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
      {
        int diff = ABS (transfer->buffer[i] - self->settle_reference[i]);

        delta += diff;
        changed += diff > 15;
      }
  if (!self->settle_reference || delta > 4 * EGIS0575_IMGSIZE ||
      changed * 100 > EGIS0575_IMGSIZE)
    {
      if (!self->settle_reference)
        self->settle_reference = g_malloc (EGIS0575_IMGSIZE);
      memcpy (self->settle_reference, transfer->buffer, EGIS0575_IMGSIZE);
      self->settle_reference_us = elapsed;
      self->settle_frames = 1;
      return FALSE;
    }
  self->settle_frames++;
  if (elapsed < EGIS0575_EARLY_VERIFY_MS * 1000 ||
      elapsed - self->settle_reference_us < EGIS0575_STABLE_SPAN_MS * 1000 ||
      self->settle_frames < EGIS0575_STABLE_FRAMES)
    return FALSE;

  /* One early quality check at most. A usable probe counts against the
   * normal limit even if it misses. Later frames wait for the fixed window. */
  self->early_evaluated = TRUE;
  settle_reference_clear (self);
  fp_dbg ("Stable press, evaluating one frame at %lld ms", (long long) (elapsed / 1000));
  return TRUE;
}

/* Every refresh, including startup and stuck-presence recovery, must satisfy
 * the same idle gate. Never subtract a held finger's structure from later
 * probes: the resulting negative ridge ghost is not independent evidence. */
static gboolean
update_warm_background (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer)
{
  if (transfer->actual_length != EGIS0575_IMGSIZE || frame_is_uniform (transfer) ||
      !(frame_pixel_std (transfer) < EGIS0575_BG_UPDATE_MAX_STD))
    return FALSE;

  if (!self->background)
    self->background = g_malloc (EGIS0575_IMGSIZE);
  memcpy (self->background, transfer->buffer, EGIS0575_IMGSIZE);
  return TRUE;
}

/* Debug sinks (PGM/raw dumps, metrics log) hold biometric data and can run
 * for hours on a forgotten session: every sink is written 0600 into 0700
 * dirs and capped at EGIS0575_DEBUG_MAX_FILES files (default 5000, ~26 MB
 * of raw frames) so disk usage is bounded. */
#define EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT 5000

static guint
debug_dump_max_files (void)
{
  const gchar *env = g_getenv ("EGIS0575_DEBUG_MAX_FILES");
  guint64 v;

  if (!env || !env[0])
    return EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT;

  v = g_ascii_strtoull (env, NULL, 10);
  return (v > 0 && v <= G_MAXUINT) ? (guint) v : EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT;
}

/* Biometric sinks (frame dumps, verify images, metrics logs) must never be
 * briefly group/world-readable: g_file_set_contents() creates with
 * 0666 & ~umask (typically 0644) and only a later chmod tightens it. Create
 * with an owner-only mode up front and pin it with fchmod() while the file
 * is still empty, so the permissive window never holds fingerprint data. */
static gboolean
write_file_0600 (const gchar *path,
                 gconstpointer data,
                 gsize         len,
                 GError      **error)
{
  const guchar *buf = data;
  int fd = g_open (path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  gsize off = 0;

  if (fd < 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create %s: %s", path, g_strerror (errno));
      return FALSE;
    }

  fchmod (fd, 0600);

  while (off < len)
    {
      ssize_t n = write (fd, buf + off, len - off);

      if (n < 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Failed to write %s: %s", path, g_strerror (errno));
          close (fd);
          return FALSE;
        }
      off += n;
    }

  close (fd);
  return TRUE;
}

/* fopen("a") analogue for the metrics log: the append stream is created
 * owner-only from the very first line. */
static FILE *
append_file_0600 (const gchar *path)
{
  int fd = g_open (path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  FILE *f;

  if (fd < 0)
    return NULL;

  fchmod (fd, 0600);
  f = fdopen (fd, "a");
  if (!f)
    close (fd);
  return f;
}

static void
maybe_write_live_frame_pgm (FpImage *img)
{
  const gchar *path = g_getenv ("EGIS0575_LIVE_FRAME_PATH");
  gchar header[64];
  int header_len;
  gsize data_len;
  g_autofree gchar *buf = NULL;
  g_autoptr(GError) error = NULL;

  if (!path || !path[0])
    return;

  header_len = g_snprintf (header, sizeof (header), "P5 %u %u 255\n", img->width, img->height);
  data_len = (gsize) img->width * img->height;
  buf = g_malloc (header_len + data_len);
  memcpy (buf, header, header_len);
  memcpy (buf + header_len, img->data, data_len);

  if (!write_file_0600 (path, buf, header_len + data_len, &error))
    fp_dbg ("live frame write failed: %s", error->message);
}

static void
dump_frame_if_requested (FpDeviceEgis0575 *self,
                         FpiUsbTransfer    *transfer,
                         gsize              nonzero)
{
  const gchar *dump_dir = g_getenv ("EGIS0575_FRAME_DUMP_DIR");
  g_autofree gchar *path = NULL;
  g_autofree gchar *base = NULL;
  g_autoptr(GError) error = NULL;
  guint cap = debug_dump_max_files ();

  if (!dump_dir || dump_dir[0] == '\0')
    return;

  if (transfer->actual_length != EGIS0575_IMGSIZE)
    return;

  if (self->frame_counter >= cap)
    {
      if (self->frame_counter == cap)
        {
          fp_warn ("EH575 frame dump cap reached (%u files); skipping further frames", cap);
          self->frame_counter++;   /* one-shot latch: warn only once */
        }
      return;
    }

  if (g_mkdir_with_parents (dump_dir, 0700) != 0)
    {
      fp_warn ("Failed to create EH575 frame dump dir: %s", dump_dir);
      return;
    }

  base = g_strdup_printf ("%04u-%s-nonzero-%zu.bin",
                          self->frame_counter++,
                          packet_array_name (self->pkt_array),
                          nonzero);
  path = g_build_filename (dump_dir, base, NULL);

  if (!write_file_0600 (path, transfer->buffer, transfer->actual_length, &error))
    {
      fp_warn ("Failed to dump EH575 frame to %s: %s", path, error->message);
      return;
    }

  fp_dbg ("Dumped EH575 frame to %s", path);
}

static gboolean
write_image_pgm (FpImage     *img,
                 const gchar *path,
                 GError     **error)
{
  gchar header[64];
  int header_len;
  gsize data_len;
  g_autofree gchar *buf = NULL;

  header_len = g_snprintf (header, sizeof (header), "P5 %u %u 255\n", img->width, img->height);
  data_len = (gsize) img->width * img->height;
  buf = g_malloc (header_len + data_len);
  memcpy (buf, header, header_len);
  memcpy (buf + header_len, img->data, data_len);

  return write_file_0600 (path, buf, header_len + data_len, error);
}

static gboolean
pgm_debug_enabled (void)
{
  const gchar *dir = g_getenv ("EGIS0575_PGM_DEBUG_DIR");

  return dir && dir[0];
}

static void dump_verify_image (const gchar *kind, guint index, FpImage *img);
static void close_poll_cb (FpDevice *dev, gpointer user_data);
static void egis0575_finish_close (FpDevice *dev);

static gboolean
pgm_debug_control_active (void)
{
  const gchar *control_path = g_getenv ("EGIS0575_PGM_DEBUG_CONTROL");
  g_autofree gchar *contents = NULL;
  gsize len = 0;

  if (!control_path || !control_path[0])
    return TRUE;

  if (!g_file_get_contents (control_path, &contents, &len, NULL) || len == 0)
    return FALSE;

  return contents[0] == '1' || contents[0] == 'f' || contents[0] == 'F' ||
         g_str_has_prefix (contents, "running");
}

static guint
pgm_debug_interval_ms (void)
{
  const gchar *value = g_getenv ("EGIS0575_PGM_DEBUG_INTERVAL_MS");
  gint64 parsed;

  if (!value || !value[0])
    return 100;

  parsed = g_ascii_strtoll (value, NULL, 10);
  if (parsed < 1)
    return 100;

  return (guint) CLAMP (parsed, 1, 10000);
}

/*
 * ==================== Data processing ====================
 */

static void
calculate_finger_heuristics (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer, int *out_coverage, int *out_intensity)
{
  int coverage_pixels = 0;
  long long intensity_sum = 0;

  if (transfer->actual_length <= 0)
    {
      *out_coverage = 0;
      *out_intensity = 0;
      return;
    }

  for (gssize i = 0; i < transfer->actual_length; i++)
    {
      gint val = transfer->buffer[i];
      gint bg = self->background ? self->background[i] : 0;
      gint diff = self->background ? ABS (val - bg) : val;

      if (diff > 15)
        {
          coverage_pixels++;
          intensity_sum += diff;
        }
    }

  *out_coverage = (coverage_pixels * 100) / transfer->actual_length;
  *out_intensity = coverage_pixels > 0 ? (intensity_sum / coverage_pixels) : 0;
}

static gboolean
finger_detected (FpDeviceEgis0575 *self, FpiUsbTransfer *transfer)
{
  int coverage = 0, intensity = 0;
  gsize raw_finger_pixels;

  calculate_finger_heuristics (self, transfer, &coverage, &intensity);
  raw_finger_pixels = count_finger_pixels_raw (transfer);

  fp_dbg ("finger_detected: coverage=%d%% intensity=%d raw_finger_pixels=%zu",
          coverage, intensity, raw_finger_pixels);
  return coverage >= EGIS0575_PRESENCE_MIN_COVERAGE_PCT &&
         intensity >= EGIS0575_PRESENCE_MIN_INTENSITY &&
         raw_finger_pixels >= EGIS0575_PRESENCE_MIN_RAW_FINGER_PIXELS;
}

/* Normalize the processed image into the polarity NBIS expects before applying
 * the Stage-2 quality gate.  The snapshot images are marked COLORS_INVERTED,
 * so the gate runs on the final resized output geometry that NBIS will
 * actually see. */
static void
normalize_snapshot_image_for_stage2 (FpImage *img)
{
  if (!(img->flags & FPI_IMAGE_COLORS_INVERTED))
    return;

  for (gsize i = 0; i < (gsize) img->width * img->height; i++)
    img->data[i] = 0xff - img->data[i];

  img->flags &= ~FPI_IMAGE_COLORS_INVERTED;
}

static guint
histogram_percentile_value (const guint histogram[256],
                            guint       total,
                            guint       pct)
{
  guint target;
  guint cumulative = 0;

  if (total == 0)
    return 0;

  target = (guint) (((guint64) (total - 1) * pct) / 100);

  for (guint i = 0; i < 256; i++)
    {
      cumulative += histogram[i];
      if (cumulative > target)
        return i;
    }

  return 255;
}

/* Offline testing (EH577) found the ImageMagick-like "stretch5" transform to be
 * the best visibility/minutiae tradeoff so far: map the 5th..99th percentile
 * range of the final normalized snapshot into 20..245. This improves ridge
 * contrast without the heavier local-normalization variants that risk creating
 * synthetic minutiae. The submitted image is intentionally the enhanced image so
 * libfprint/NBIS and saved capture PGMs see the same pixels. Return the
 * post-stretch ridge count using the same histogram and integer mapping. */
static guint
enhance_snapshot_image_stretch5 (FpImage *img,
                                 guint   *out_p5,
                                 guint   *out_p99)
{
  guint histogram[256] = { 0 };
  guint8 lut[256];
  guint total = img->width * img->height;
  guint ridge = 0;
  guint lo, hi;
  guint in_range;
  guint out_range = EGIS0575_ENHANCE_STRETCH_OUT_HI - EGIS0575_ENHANCE_STRETCH_OUT_LO;

  if (total == 0)
    return 0;

  for (gsize i = 0; i < (gsize) total; i++)
    histogram[img->data[i]]++;

  lo = histogram_percentile_value (histogram, total, EGIS0575_ENHANCE_STRETCH_LO_PCT);
  hi = histogram_percentile_value (histogram, total, EGIS0575_ENHANCE_STRETCH_HI_PCT);

  if (out_p5)
    *out_p5 = lo;
  if (out_p99)
    *out_p99 = hi;

  if (hi <= lo || g_strcmp0 (g_getenv ("EGIS0575_DISABLE_STRETCH"), "1") == 0)
    {
      if (hi <= lo)
        fp_dbg ("Skipping stretch5 enhancement due to flat histogram (lo=%u hi=%u)", lo, hi);
      else
        fp_dbg ("Skipping stretch5 enhancement because EGIS0575_DISABLE_STRETCH=1");
      for (guint v = 0; v < EGIS0575_STAGE2_RIDGE_PIXEL_THRESHOLD; v++)
        ridge += histogram[v];
      return ridge;
    }

  in_range = hi - lo;
  for (guint v = 0; v < G_N_ELEMENTS (lut); v++)
    {
      guint offset = CLAMP (v, lo, hi) - lo;

      lut[v] = EGIS0575_ENHANCE_STRETCH_OUT_LO +
               (offset * out_range + in_range / 2) / in_range;
      if (lut[v] < EGIS0575_STAGE2_RIDGE_PIXEL_THRESHOLD)
        ridge += histogram[v];
    }
  for (guint i = 0; i < total; i++)
    img->data[i] = lut[img->data[i]];

  fp_dbg ("Applied stretch5 enhancement: p%u=%u p%u=%u -> %u..%u",
          EGIS0575_ENHANCE_STRETCH_LO_PCT,
          lo,
          EGIS0575_ENHANCE_STRETCH_HI_PCT,
          hi,
          EGIS0575_ENHANCE_STRETCH_OUT_LO,
          EGIS0575_ENHANCE_STRETCH_OUT_HI);
  return ridge;
}

typedef struct
{
  guint8 lo, mid, hi;
} MedianTriple;

static inline MedianTriple
sort_three (guint8 a, guint8 b, guint8 c)
{
  guint8 lo = MIN (a, b), hi = MAX (a, b);
  guint8 mid = MIN (hi, c);

  return (MedianTriple) { MIN (lo, mid), MAX (lo, mid), MAX (hi, c) };
}

/* In three sorted rows, the two smallest row minima and the two largest
 * row maxima can be discarded. Only the middle of the three row medians
 * can affect the result alongside the remaining minimum and maximum. */
static inline guint8
median9 (const guint8 *top, const guint8 *center, const guint8 *bottom)
{
  MedianTriple a = sort_three (top[-1], top[0], top[1]);
  MedianTriple b = sort_three (center[-1], center[0], center[1]);
  MedianTriple c = sort_three (bottom[-1], bottom[0], bottom[1]);
  guint8 lo = MAX (a.lo, MAX (b.lo, c.lo));
  guint8 mid = sort_three (a.mid, b.mid, c.mid).mid;
  guint8 hi = MIN (a.hi, MIN (b.hi, c.hi));

  return sort_three (lo, mid, hi).mid;
}

/* In-place 3x3 median denoise. The press snapshot carries high-frequency
 * speckle that stretch5 then amplifies (a narrow p5..p99 range means a large
 * stretch gain, turning a few grey levels of sensor wobble into >25-level jumps
 * that the grain metric counts as noise). A median filter removes that speckle
 * while preserving ridge edges, so it runs *before* the stretch. Interior
 * pixels only; the 1px border is left untouched (the grain metric ignores it
 * too). Keep two original rows. The next row is still untouched. */
static void
denoise_snapshot_median3x3 (FpImage *img)
{
  guint w = img->width;
  guint h = img->height;
  guint8 rows[2][((EGIS0575_SENSOR_STRIDE_X + 3) / 4 * 4) * EGIS0575_RESIZE];

  if (w < 3 || h < 3)
    return;

  g_return_if_fail (w <= sizeof rows[0]);
  memcpy (rows[0], img->data, w);
  for (guint y = 1; y + 1 < h; y++)
    {
      const guint8 *top = rows[(y - 1) % 2];
      guint8 *center = rows[y % 2];
      guint8 *out = img->data + y * w;
      const guint8 *bottom = out + w;

      memcpy (center, out, w);
      for (guint x = 1; x + 1 < w; x++)
        out[x] = median9 (top + x, center + x, bottom + x);
    }
  secure_wipe (rows, sizeof rows);
}

static guint
stage2_grain_pct_x1000 (FpImage *img)
{
  guint w = img->width, h = img->height;
  guint64 noisy_pixels = 0;
  guint64 interior_pixels;

  if (w < 3 || h < 3)
    return G_MAXUINT;

  interior_pixels = (guint64) (w - 2) * (h - 2);
  for (guint y = 1; y + 1 < h; y++)
    {
      const guint8 *row = img->data + y * w;

      for (guint x = 1; x + 1 < w; x++)
        {
          const guint8 *center = row + x;
          guint8 med = median9 (center - w, center, center + w);

          if (ABS ((gint) *center - med) > EGIS0575_STAGE2_GRAIN_DIFF_THRESHOLD)
            noisy_pixels++;
        }
    }

  return (guint) ((noisy_pixels * 100000ULL) / interior_pixels);
}

static gboolean
stage2_minutiae_count (FpImage *img, guint *out_minutiae)
{
  MINUTIAE *minutiae = NULL;
  g_autofree int *quality_map = NULL;
  g_autofree int *direction_map = NULL;
  g_autofree int *low_contrast_map = NULL;
  g_autofree int *low_flow_map = NULL;
  g_autofree int *high_curve_map = NULL;
  g_autofree unsigned char *binarized = NULL;
  g_autofree LFSPARMS *lfsparms = NULL;
  int map_w = 0, map_h = 0;
  int bw = 0, bh = 0, bd = 0;
  int r;

  lfsparms = g_memdup2 (&g_lfsparms_V2, sizeof (LFSPARMS));
  lfsparms->remove_perimeter_pts = (img->flags & FPI_IMAGE_PARTIAL) ? TRUE : FALSE;

  r = get_minutiae (&minutiae,
                    &quality_map,
                    &direction_map,
                    &low_contrast_map,
                    &low_flow_map,
                    &high_curve_map,
                    &map_w,
                    &map_h,
                    &binarized,
                    &bw,
                    &bh,
                    &bd,
                    img->data,
                    img->width,
                    img->height,
                    8,
                    img->ppmm,
                    lfsparms);
  if (r)
    {
      fp_warn ("Stage-2 minutiae scan failed, code %d", r);
      if (minutiae)
        free_minutiae (minutiae);
      return FALSE;
    }

  *out_minutiae = minutiae ? minutiae->num : 0;
  if (minutiae)
    free_minutiae (minutiae);

  return TRUE;
}

static gboolean
stage2_snapshot_quality_ok (FpDeviceEgis0575 *self,
                            FpImage          *img,
                            guint            *out_grain_pct_x1000,
                            guint            *out_ridge_pixels,
                            guint            *out_minutiae,
                            guint            *out_stretch_p5,
                            guint            *out_stretch_p99)
{
  guint grain_pct_x1000;
  guint ridge_pixels;
  guint minutiae = 0;
  guint stretch_p5 = 0;
  guint stretch_p99 = 0;

  normalize_snapshot_image_for_stage2 (img);
  denoise_snapshot_median3x3 (img);
  ridge_pixels = enhance_snapshot_image_stretch5 (img, &stretch_p5, &stretch_p99);
  grain_pct_x1000 = stage2_grain_pct_x1000 (img);

  if (!stage2_minutiae_count (img, &minutiae))
    {
      if (out_grain_pct_x1000)
        *out_grain_pct_x1000 = grain_pct_x1000;
      if (out_ridge_pixels)
        *out_ridge_pixels = ridge_pixels;
      if (out_minutiae)
        *out_minutiae = 0;
      if (out_stretch_p5)
        *out_stretch_p5 = stretch_p5;
      if (out_stretch_p99)
        *out_stretch_p99 = stretch_p99;
      return FALSE;
    }

  if (out_grain_pct_x1000)
    *out_grain_pct_x1000 = grain_pct_x1000;
  if (out_ridge_pixels)
    *out_ridge_pixels = ridge_pixels;
  if (out_minutiae)
    *out_minutiae = minutiae;
  if (out_stretch_p5)
    *out_stretch_p5 = stretch_p5;
  if (out_stretch_p99)
    *out_stretch_p99 = stretch_p99;

  return grain_pct_x1000 < EGIS0575_STAGE2_GRAIN_PCT_X1000 &&
         minutiae > EGIS0575_STAGE2_MIN_MINUTIAE &&
         minutiae < EGIS0575_STAGE2_MAX_MINUTIAE &&
         ridge_pixels > EGIS0575_STAGE2_MIN_RIDGE_PIXELS;
}

static gboolean
engine_action_path (FpDeviceEgis0575 *self, FpiDeviceAction action)
{
  return (action == FPI_DEVICE_ACTION_VERIFY && self->engine_mode) ||
         (action == FPI_DEVICE_ACTION_ENROLL && self->engine_enroll);
}

static Egis0575EngineInput
engine_action_input (FpDeviceEgis0575 *self, FpiDeviceAction action)
{
  return action == FPI_DEVICE_ACTION_ENROLL ? self->engine_enroll_input :
                                             self->engine_verify_input;
}

static guint8 *prepare_engine_raw (FpDeviceEgis0575 *self, const FpiUsbTransfer *transfer,
                                   Egis0575EngineInput input);

static void
engine_raw_clear (FpDeviceEgis0575 *self)
{
  if (!self->engine_raw)
    return;

  secure_wipe (self->engine_raw, EGIS0575_IMGSIZE);
  g_clear_pointer (&self->engine_raw, g_free);
}

/* Experimental policy routing, not a claim that Windows class 3 is calibrated
 * for Linux enrollment/authentication. Default and legacy paths retain NBIS.
 * Shadow measures every evaluated v5 frame, including Stage-2 rejects, without
 * changing admission; native explicitly replaces that gate, not stacks on it. */
static gboolean
frame_quality_gate (FpDeviceEgis0575 *self, FpiDeviceAction action,
                     FpiUsbTransfer *transfer, FpImage *img,
                     guint *grain, guint *ridge, guint *minutiae,
                     guint *stretch_p5, guint *stretch_p99)
{
  gboolean v5 = engine_action_path (self, action);
  gboolean native = v5 && self->engine_quality == EGIS0575_ENGINE_QUALITY_NATIVE;
  gboolean classify = v5 && self->engine_quality != EGIS0575_ENGINE_QUALITY_OFF &&
                      self->active_width == EGIS0575_SENSOR_ACTIVE_WIDTH_DEFAULT;
  gboolean accepted;

  /* Classification and extraction share the same 103x52 input for this
   * frame. The default path only prepares it after Stage-2 accepts. */
  engine_raw_clear (self);
  self->quality_native_class = EGIS0575_Q_ERROR_ARGUMENT;
  if (classify)
    {
      Egis0575QResult result = { 0 };

      self->engine_raw = prepare_engine_raw (self, transfer, engine_action_input (self, action));
      if (self->engine_raw)
        self->quality_native_class = egis0575_q_classify103 (self->engine_raw, &result);
      fp_dbg ("Engine native quality: mode=%s class=%d model_class=%d accepted_class=%d",
              native ? "native" : "shadow", self->quality_native_class,
              result.model_class, EGIS0575_Q_WINDOWS_ACCEPT_CLASS);
    }
  self->quality_stage2_evaluated = !native;
  if (native)
    {
      *grain = *ridge = *minutiae = *stretch_p5 = *stretch_p99 = 0;
      accepted = self->quality_native_class == EGIS0575_Q_WINDOWS_ACCEPT_CLASS;
    }
  else
    accepted = stage2_snapshot_quality_ok (self, img, grain, ridge, minutiae, stretch_p5, stretch_p99);

  if (!accepted)
    engine_raw_clear (self);
  else if (v5 && !classify)
    self->engine_raw = prepare_engine_raw (self, transfer, engine_action_input (self, action));
  return accepted;
}

static int
extract_engine_probe (FpDeviceEgis0575 *self, const guint8 *raw, Egis0575EFeatureSet *set)
{
  if (self->engine_mode && self->engine_rescue)
    return egis0575_e_extract_live (raw, set);
  return egis0575_e_extract (raw, set);
}

/* Local input policy motivated by Issue #1, not established Windows capture
 * parity. Centering retains both sides of the idle baseline at native 103x52;
 * the engine supplies its own resampling and normalization. Historical raw
 * templates keep their original input. A centered frame needs a baseline. */
static guint8 *
prepare_engine_raw (FpDeviceEgis0575 *self, const FpiUsbTransfer *transfer,
                     Egis0575EngineInput input)
{
  guint8 *raw;

  if (!transfer || transfer->actual_length != EGIS0575_IMGSIZE || !transfer->buffer ||
      (input != EGIS0575_ENGINE_INPUT_RAW && input != EGIS0575_ENGINE_INPUT_CENTERED))
    return NULL;
  if (input == EGIS0575_ENGINE_INPUT_RAW)
    return g_memdup2 (transfer->buffer, EGIS0575_IMGSIZE);
  if (!self->background)
    return NULL;

  raw = g_malloc (EGIS0575_IMGSIZE);
  for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
    raw[i] = CLAMP (128 + (gint) transfer->buffer[i] - self->background[i], 0, 255);
  return raw;
}

static FpImage *
create_background_snapshot (FpDeviceEgis0575 *self,
                            FpiUsbTransfer   *transfer)
{
  g_autoptr(FpImage) img = NULL;

  if (transfer->actual_length != EGIS0575_IMGSIZE || self->active_width == 0 ||
      self->active_width > EGIS0575_SENSOR_STRIDE_X || self->padded_img_width < self->active_width)
    return NULL;

  img = fp_image_new (self->padded_img_width, EGIS0575_SENSOR_STRIDE_Y);
  img->width = self->padded_img_width;
  img->height = EGIS0575_SENSOR_STRIDE_Y;
  img->flags = FPI_IMAGE_COLORS_INVERTED;
  /* ppmm deliberately stays at fp_image_new's 0: the stage-2 gate thresholds
   * were calibrated on hardware against NBIS minutiae behaviour at ppmm=0,
   * and a real sensor pitch would shift that behaviour and invalidate the
   * calibration. CAPTURE consumers therefore get a 0 ppmm and must not
   * scale physical dimensions from the image. */

  for (guint src_y = 0; src_y < EGIS0575_SENSOR_STRIDE_Y; src_y++)
    {
      for (guint src_x = 0; src_x < self->active_width; src_x++)
        {
          gint val = transfer->buffer[src_y * EGIS0575_SENSOR_STRIDE_X + src_x];
          gint bg = self->background ? self->background[src_y * EGIS0575_SENSOR_STRIDE_X + src_x] : 0;

          /* SF314-43 reports presses below the idle baseline as well as
           * above it. Keep both sides instead of clipping dark ridges. */
          img->data[src_y * self->padded_img_width + src_x] =
            self->background ? CLAMP (128 + val - bg, 0, 255) : val;
        }
      for (guint pad_x = self->active_width; pad_x < self->padded_img_width; pad_x++)
        img->data[src_y * self->padded_img_width + pad_x] =
          img->data[src_y * self->padded_img_width + self->active_width - 1];
    }

  return g_steal_pointer (&img);
}

static FpImage *
create_processed_snapshot (FpDeviceEgis0575 *self,
                           FpiUsbTransfer   *transfer)
{
  g_autoptr(FpImage) img = create_background_snapshot (self, transfer);

  if (!img)
    return NULL;

  return fpi_image_resize (img, EGIS0575_RESIZE, EGIS0575_RESIZE);
}

static void
image_basic_stats (FpImage *img,
                   guint   *out_min,
                   guint   *out_max,
                   guint   *out_mean)
{
  gsize n = (gsize) img->width * img->height;
  guint min = 255;
  guint max = 0;
  guint64 sum = 0;

  for (gsize i = 0; i < n; i++)
    {
      guint v = img->data[i];
      min = MIN (min, v);
      max = MAX (max, v);
      sum += v;
    }

  if (out_min)
    *out_min = min;
  if (out_max)
    *out_max = max;
  if (out_mean)
    *out_mean = n ? (guint) (sum / n) : 0;
}

/* Aggregate tone of an accepted frame, numbers only: mean level and the
 * share of pixels pinned at the stretch rails. */
static void
image_tone_stats (FpImage *img,
                  guint   *out_mean,
                  guint   *out_low_rail_x1000,
                  guint   *out_high_rail_x1000)
{
  gsize n = (gsize) img->width * img->height;
  guint64 sum = 0;
  gsize low = 0, high = 0;

  for (gsize i = 0; i < n; i++)
    {
      guint v = img->data[i];

      sum += v;
      low += v <= EGIS0575_ENHANCE_STRETCH_OUT_LO;
      high += v >= EGIS0575_ENHANCE_STRETCH_OUT_HI;
    }

  if (out_mean)
    *out_mean = n ? (guint) (sum / n) : 0;
  if (out_low_rail_x1000)
    *out_low_rail_x1000 = n ? (guint) (low * 1000ULL / n) : 0;
  if (out_high_rail_x1000)
    *out_high_rail_x1000 = n ? (guint) (high * 1000ULL / n) : 0;
}

static void
pgm_debug_maybe_capture (FpDeviceEgis0575 *self,
                         FpiUsbTransfer   *transfer,
                         guint             raw_nonzero)
{
  const gchar *dir = g_getenv ("EGIS0575_PGM_DEBUG_DIR");
  const gchar *log_path = g_getenv ("EGIS0575_PGM_DEBUG_LOG");
  gint64 now;
  guint interval_ms;
  int coverage = 0;
  int intensity = 0;
  guint raw_finger_pixels;
  gboolean present;
  g_autoptr(FpImage) img = NULL;
  guint grain_pct_x1000 = 0;
  guint ridge_pixels = 0;
  guint minutiae = 0;
  guint stretch_p5 = 0;
  guint stretch_p99 = 0;
  guint pixel_min = 0;
  guint pixel_max = 0;
  guint pixel_mean = 0;
  gboolean quality_ok;
  guint seq;
  gint64 t_ms;
  g_autofree gchar *base = NULL;
  g_autofree gchar *path = NULL;
  g_autoptr(GError) error = NULL;
  FILE *logf;
  gboolean need_header = FALSE;

  if (!pgm_debug_enabled () || !pgm_debug_control_active ())
    return;

  now = g_get_monotonic_time ();
  interval_ms = pgm_debug_interval_ms ();
  if (self->pgm_debug_last_capture_time != 0 &&
      now - self->pgm_debug_last_capture_time < (gint64) interval_ms * 1000)
    return;

  if (transfer->actual_length != EGIS0575_IMGSIZE)
    return;

  if (self->pgm_debug_counter >= debug_dump_max_files ())
    {
      if (self->pgm_debug_counter == debug_dump_max_files ())
        {
          fp_warn ("PGM debug cap reached (%u files in %s); skipping further frames",
                   debug_dump_max_files (), dir);
          self->pgm_debug_counter++;   /* one-shot latch: warn only once */
        }
      return;
    }

  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      fp_warn ("PGM debug: failed to create %s", dir);
      return;
    }

  calculate_finger_heuristics (self, transfer, &coverage, &intensity);
  raw_finger_pixels = (guint) count_finger_pixels_raw (transfer);
  present = raw_nonzero > 0 &&
            coverage >= EGIS0575_PRESENCE_MIN_COVERAGE_PCT &&
            intensity >= EGIS0575_PRESENCE_MIN_INTENSITY &&
            raw_finger_pixels >= EGIS0575_PRESENCE_MIN_RAW_FINGER_PIXELS;

  img = create_processed_snapshot (self, transfer);
  quality_ok = stage2_snapshot_quality_ok (self, img,
                                           &grain_pct_x1000,
                                           &ridge_pixels,
                                           &minutiae,
                                           &stretch_p5,
                                           &stretch_p99);
  image_basic_stats (img, &pixel_min, &pixel_max, &pixel_mean);

  self->pgm_debug_last_capture_time = now;
  seq = ++self->pgm_debug_counter;
  t_ms = now / 1000;
  base = g_strdup_printf ("frame-%06u-t%lld.pgm", seq, (long long) t_ms);
  path = g_build_filename (dir, base, NULL);

  if (!write_image_pgm (img, path, &error))
    {
      fp_warn ("PGM debug: failed to write %s: %s", path, error->message);
      return;
    }

  if (!log_path || !log_path[0])
    return;

  need_header = !g_file_test (log_path, G_FILE_TEST_EXISTS);
  logf = append_file_0600 (log_path);   /* per-frame biometric metrics */
  if (!logf)
    {
      fp_warn ("PGM debug: failed to open metrics log %s", log_path);
      return;
    }

  if (need_header)
    fprintf (logf, "seq,pgm,t_ms,raw_nonzero,raw_finger_pixels,presence,coverage_pct,intensity,grain_pct_x1000,grain_pct,ridge_pixels,minutiae,stretch_p5,stretch_p99,pixel_min,pixel_max,pixel_mean,quality_ok\n");

  fprintf (logf,
           "%u,%s,%lld,%u,%u,%d,%d,%d,%u,%u.%03u,%u,%u,%u,%u,%u,%u,%u,%d\n",
           seq,
           base,
           (long long) t_ms,
           raw_nonzero,
           raw_finger_pixels,
           present ? 1 : 0,
           coverage,
           intensity,
           grain_pct_x1000,
           grain_pct_x1000 / 1000,
           grain_pct_x1000 % 1000,
           ridge_pixels,
           minutiae,
           stretch_p5,
           stretch_p99,
           pixel_min,
           pixel_max,
           pixel_mean,
           quality_ok ? 1 : 0);
  fclose (logf);
}

/* Release + re-claim the interface to unwedge the bulk endpoints. Called
 * from transfer-completion callbacks (timeout recovery, sensor-health
 * watchdog); that is safe only because the driver keeps exactly one
 * protocol transfer in flight at a time (capture_transfer_submit +
 * transfer_in_flight): when a completion callback runs, no other URB is
 * outstanding, so the interface is never released from under in-flight
 * traffic — the condition that wedges the firmware (see dev_close). */
static gboolean
recycle_interface_claim (FpDevice *dev,
                         const char *reason,
                         GError **error)
{
  GUsbDevice *usb_dev = fpi_device_get_usb_device (dev);

  fp_dbg ("Releasing interface %d before fresh claim (%s)", EGIS0575_INTERFACE, reason);
  if (!g_usb_device_release_interface (usb_dev,
                                       EGIS0575_INTERFACE,
                                       0,
                                       error))
    return FALSE;

  FPI_DEVICE_EGIS0575 (dev)->cal_state.uploaded_data_generation = 0;
  fp_dbg ("Re-claiming interface %d (%s)", EGIS0575_INTERFACE, reason);
  if (!g_usb_device_claim_interface (usb_dev,
                                     EGIS0575_INTERFACE,
                                     0,
                                     error))
    return FALSE;

  FPI_DEVICE_EGIS0575 (dev)->frame_reads_this_claim = 0;
  return TRUE;
}

/* The frame limit is defensive policy, not an established sensor read ceiling.
 * Share the release/claim restart path with timeout recovery without changing
 * each caller's chosen delay or clearing its full-frame timeout history. */
static void
restart_capture_cycle (FpDeviceEgis0575 *self,
                       FpiSsm           *ssm,
                       FpDevice         *dev,
                       const char       *reason,
                       guint             delay)
{
  g_autoptr(GError) error = NULL;

  if (!recycle_interface_claim (dev, reason, &error))
    {
      fp_dbg ("Failed to recycle EH575 claim: %s", error->message);
      fpi_ssm_mark_failed (ssm, g_steal_pointer (&error));
      return;
    }

  agc_reset_state (self);
  if (self->cal_skip)
    {
      self->has_pre_init_run = FALSE;
      fp_dbg ("Restarting capture cycle from fresh claim in %u ms (%s)", delay, reason);
      fpi_ssm_jump_to_state_delayed (ssm, SM_INIT, delay);
    }
  else
    {
      /* Sensor RAM may not survive the claim recycle: re-upload the cached
       * calibration block (POST_RESET -> enter -> write -> ack) before the
       * next polling cycle. */
      self->has_pre_init_run = TRUE;
      fp_dbg ("Restarting from re-arm (calibration re-upload) in %u ms (%s)", delay, reason);
      fpi_ssm_jump_to_state_delayed (ssm, SM_POST_RESET, delay);
    }
}

static gboolean
claim_needs_recycle (FpDeviceEgis0575 *self)
{
  return self->frame_reads_this_claim >= EGIS0575_MAX_FRAMES_PER_CLAIM;
}

static void
restart_for_next_poll_delayed (FpDeviceEgis0575 *self,
                               FpiSsm           *ssm,
                               FpDevice         *dev,
                               const char       *reason,
                               guint             delay)
{
  if (claim_needs_recycle (self))
    {
      fp_dbg ("Frame-read budget reached on this claim (%u/%u), recycling before next poll",
              self->frame_reads_this_claim,
              EGIS0575_MAX_FRAMES_PER_CLAIM);
      restart_capture_cycle (self, ssm, dev, reason, delay);
      return;
    }

  fp_dbg ("Retrying next capture in %u ms without recycling claim (%s)", delay, reason);
  if (delay)
    fpi_ssm_jump_to_state_delayed (ssm, SM_INIT, delay);
  else
    fpi_ssm_jump_to_state (ssm, SM_INIT);
}

static void
restart_for_next_poll (FpDeviceEgis0575 *self,
                       FpiSsm           *ssm,
                       FpDevice         *dev,
                       const char       *reason)
{
  restart_for_next_poll_delayed (self, ssm, dev, reason, 0);
}

/* Keep a candidate's verdict and score together: another probe's success
 * must never authorize teaching a higher-scoring, nonmatching candidate. */
static const Egis0575MFeatureSet *
select_matching_probe (const GPtrArray *probes,
                       const Egis0575MFeatureSet *gallery, guint gallery_n,
                       gboolean allow_second_chance, int *best_out)
{
  const Egis0575MFeatureSet *selected = NULL;
  int best_matching = 0, best_overall = 0;

  for (guint p = 0; p < probes->len; p++)
    {
      const Egis0575MFeatureSet *probe = g_ptr_array_index (probes, p);
      int best = 0;
      gboolean matches = probe_matches_gallery (probe, gallery, gallery_n,
                                                allow_second_chance, &best);

      best_overall = MAX (best_overall, best);
      if (matches && (!selected || best > best_matching))
        {
          selected = probe;
          best_matching = best;
        }
    }
  if (best_out)
    *best_out = selected ? best_matching : best_overall;
  return selected;
}

static void
engine_state_clear (FpDeviceEgis0575 *self)
{
  if (self->engine_gallery)
    {
      for (guint i = 0; i < self->engine_gallery_n; i++)
        engine_set_clear (&self->engine_gallery[i]);
      g_free (self->engine_gallery);
      self->engine_gallery = NULL;
    }
  if (self->engine_pairs)
    {
      secure_wipe (self->engine_pairs, self->engine_summary.valid_probes * self->engine_gallery_n *
                   sizeof (*self->engine_pairs));
      g_clear_pointer (&self->engine_pairs, g_free);
    }
  self->engine_gallery_n = 0;
  self->engine_summary = (Egis0575EngineMatchSummary) { 0 };
  press_samples_clear (self);
  self->early_evaluated = FALSE;
  engine_raw_clear (self);
  self->engine_mode = FALSE;
  self->engine_verify_input = EGIS0575_ENGINE_INPUT_RAW;
}

#define EGIS0575_ENGINE_MAX_REJECTS 4
#define EGIS0575_ENROLL_SELECT_FRAMES 3
#define EGIS0575_ENROLL_SELECT_MS 180

static const char *
enroll_candidate_result_name (Egis0575EnrollCandidateResult result)
{
  switch (result)
    {
    case EGIS0575_ENROLL_CANDIDATE_ACCEPT: return "accept";
    case EGIS0575_ENROLL_CANDIDATE_STAGE2_REJECT: return "stage2-reject";
    case EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW: return "features-low";
    case EGIS0575_ENROLL_CANDIDATE_FEATURES_HIGH: return "features-high";
    case EGIS0575_ENROLL_CANDIDATE_EXACT_DUPLICATE: return "exact-duplicate";
    case EGIS0575_ENROLL_CANDIDATE_SAME_SPOT: return "same-spot";
    case EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED: return "highly-similar-pooled";
    case EGIS0575_ENROLL_CANDIDATE_ENGINE_EXTRACT_FAILED: return "engine-extract-failed";
    case EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED: return "engine-match-failed";
    case EGIS0575_ENROLL_CANDIDATE_SERIALIZE_FAILED: return "serialize-failed";
    default: g_assert_not_reached ();
    }
}

/* Observation only: no coordinates, descriptors or raw pixels are logged. */
static void
log_enroll_candidate (FpDeviceEgis0575                  *self,
                      const Egis0575EnrollCandidateCheck *check,
                      int                                features,
                      int                                binarize_status)
{
  guint stage = self->enroll_stage;
  guint stage_count = self->engine_enroll ? self->engine_enroll_samples : EGIS0575_ENROLL_FRAMES;
  guint rejects = self->engine_enroll ? self->engine_enroll_rejects : self->enroll_sim_rejects;
  guint limit = self->engine_enroll ? EGIS0575_ENGINE_MAX_REJECTS : EGIS0575_ENROLL_SIM_MAX_REJECTS;
  int threshold = self->engine_enroll ? EGIS0575_E_ENROLL_SAME_SCORE : self->enroll_sim_threshold;

  fp_dbg ("Enroll candidate: action=enroll path=%s stage=%u/%u candidate=%u "

          "reason=%s stage2=%s grain=%u.%03u%% ridge=%u minutiae=%u stretch=%u..%u "
          "features=%d binarize=%d match_score=%d threshold=%d pairs=%u matched_stage=%u rejects=%u/%u attempts=%u pooled=%u",
          self->engine_enroll ? "v5" : "v3", stage + 1, stage_count,
          stage < stage_count ? self->enroll_candidate_counts[stage] : 0,
          enroll_candidate_result_name (check->result),
          self->engine_enroll && self->engine_quality == EGIS0575_ENGINE_QUALITY_NATIVE ?
          "bypassed-native" : self->quality_stage2_ok ? "accept" : "retry",
          self->quality_grain_pct_x1000 / 1000, self->quality_grain_pct_x1000 % 1000,
          self->quality_ridge_pixels, self->quality_minutiae,
          self->quality_stretch_p5, self->quality_stretch_p99,
          features, binarize_status, check->similarity, threshold, check->pairs,
          check->matched_stage, rejects, limit, self->engine_enroll_attempts,
          self->engine_enroll_pooled);
}

static void
enroll_observe_stage2 (FpDeviceEgis0575 *self)
{
  guint stage = self->enroll_stage;

  guint stage_count = self->engine_enroll ? self->engine_enroll_samples : EGIS0575_ENROLL_FRAMES;

  if (stage < stage_count && self->enroll_candidate_counts[stage] < G_MAXUINT)
    self->enroll_candidate_counts[stage]++;
  if (!self->quality_stage2_ok &&
      !(self->engine_enroll && self->engine_quality == EGIS0575_ENGINE_QUALITY_NATIVE))
    {
      Egis0575EnrollCandidateCheck check = { .result = EGIS0575_ENROLL_CANDIDATE_STAGE2_REJECT };

      /* A polled Stage-2 rejection does not consume a rejected-press budget. */
      log_enroll_candidate (self, &check, -1, -1);
    }
}

static void
enroll_reject_candidate (FpDevice                          *dev,
                         const Egis0575EnrollCandidateCheck *check,
                         int                                features,
                         int                                binarize_status,
                         const char                        *message)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint *rejects = self->engine_enroll ? &self->engine_enroll_rejects : &self->enroll_sim_rejects;
  guint limit = self->engine_enroll ? EGIS0575_ENGINE_MAX_REJECTS : EGIS0575_ENROLL_SIM_MAX_REJECTS;

  (*rejects)++;
  log_enroll_candidate (self, check, features, binarize_status);
  self->capture_armed = FALSE;
  self->turn_open = FALSE;
  self->waiting_for_lift = TRUE;
  if (*rejects >= limit)
    {
      self->stop = TRUE;
      self->capture_action = FPI_DEVICE_ACTION_NONE;
      fpi_device_enroll_complete (dev, NULL,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL, "%s", message));
      return;
    }
  fpi_device_enroll_progress (dev, self->enroll_stage, NULL,
                              fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL));
}

/* Apply the model-5 DLL's native enrollment placement predicate against every
 * previously admitted frame. An allocation failure is fail-closed. */
static gboolean
engine_frame_too_similar (FpDeviceEgis0575              *self,
                          const Egis0575EFeatureSet    *candidate,
                          Egis0575EnrollCandidateCheck *check)
{
  Egis0575EFeatureSet *gallery = NULL;
  Egis0575EMatchResult best = { 0 };
  Egis0575EEnrollDecision decision;

  *check = (Egis0575EnrollCandidateCheck) { .result = EGIS0575_ENROLL_CANDIDATE_ACCEPT };
  if (!self->enroll_stage)
    return FALSE;
  gallery = g_try_new0 (Egis0575EFeatureSet, self->enroll_stage);
  if (!gallery)
    {
      check->result = EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED;
      return TRUE;
    }
  for (guint i = 0; i < self->enroll_stage; i++)
    {
      gsize len = 0;
      const guint8 *data;

      if (!self->engine_enroll_payloads[i])
        {
          check->result = EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED;
          goto failed;
        }
      data = g_bytes_get_data (self->engine_enroll_payloads[i], &len);
      if (!engine_set_parse (data, len, &gallery[i]))
        {
          check->result = EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED;
          goto failed;
        }
    }

  decision = egis0575_e_enroll_decide (gallery, (int) self->enroll_stage,
                                       candidate, &best);
  if (decision == EGIS0575_E_ENROLL_MATCH_FAILED)
    {
      check->result = EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED;
      goto failed;
    }
  check->similarity = best.score;
  check->pairs = best.votes;
  for (guint i = 0; i < self->enroll_stage; i++)
    {
      Egis0575EMatchResult match = { 0 };
      int same = egis0575_e_enroll_same_placement (&gallery[i], candidate, &match);

      if (same > 0 && match.score == best.score && match.votes == best.votes)
        {
          check->matched_stage = i + 1;
          break;
        }
    }
  check->result = decision == EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED ?
                  EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED :
                  EGIS0575_ENROLL_CANDIDATE_ACCEPT;

  for (guint i = 0; i < self->enroll_stage; i++)
    engine_set_clear (&gallery[i]);
  g_free (gallery);
  return decision == EGIS0575_E_ENROLL_HIGHLY_SIMILAR_POOLED;

failed:
  for (guint i = 0; i < self->enroll_stage; i++)
    engine_set_clear (&gallery[i]);
  g_free (gallery);
  return TRUE;
}

static Egis0575EnrollCandidateCheck
engine_prepare_enroll_candidate (FpDeviceEgis0575           *self,
                                 const Egis0575EFeatureSet *set,
                                 gboolean                  extracted,
                                 GBytes                  **payload)
{
  Egis0575EnrollCandidateCheck check = { .result = EGIS0575_ENROLL_CANDIDATE_ACCEPT };

  *payload = NULL;
  if (!extracted)
    check.result = EGIS0575_ENROLL_CANDIDATE_ENGINE_EXTRACT_FAILED;
  else if (set->count < EGIS0575_M_MIN_FEATURES)
    check.result = EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW;
  else
    {
      engine_frame_too_similar (self, set, &check);
      if (check.result == EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED)
        return check;
      *payload = engine_set_pack (set);
      if (!*payload)
        check.result = EGIS0575_ENROLL_CANDIDATE_SERIALIZE_FAILED;
    }
  return check;
}

static GVariant *
pack_engine_groups (Egis0575EFeatureSet *groups, int n_groups, Egis0575EngineInput input)
{
  GBytes *payloads[EGIS0575_E_ENROLL_MAX_SAMPLES] = { 0 };
  guint n_payloads = 0;
  GVariant *feats = NULL;

  for (int i = 0; i < n_groups; i++)
    {
      Egis0575EFeatureSet *group = &groups[i];
      Egis0575EFeatureSet stored = *group;

      /* Merging aligns samples into a common coordinate system, and some
       * features can land outside the model-5 image recorded in the payload.
       * Keep only records the verifier can load. Preserve the original count
       * on the owning set so cleanup still wipes the entire allocation. */
      stored.count = 0;
      for (int j = 0; j < group->count; j++)
        {
          const Egis0575EFeature *feature = &group->features[j];

          if (feature->x >= 0 && feature->x < group->width &&
              feature->y >= 0 && feature->y < group->height &&
              feature->angle >= 0 && feature->angle < 360)
            stored.features[stored.count++] = *feature;
        }

      if (stored.count < EGIS0575_ENGINE_STORED_MIN_FEATURES)
        continue;
      payloads[n_payloads] = engine_set_pack (&stored);
      if (!payloads[n_payloads])
        goto out;
      n_payloads++;
    }

  feats = pack_engine_frames (payloads, n_payloads, input);

out:
  for (guint i = 0; i < n_payloads; i++)
    g_bytes_unref (payloads[i]);
  return feats;
}

static GVariant *
engine_enroll_finalize_template (FpDeviceEgis0575 *self)
{
  Egis0575EFeatureSet *frames = NULL, *groups = NULL;
  GVariant *feats = NULL;
  guint n_frames = 0;
  int n_groups = 0;
  gboolean valid = TRUE;

  frames = g_new0 (Egis0575EFeatureSet, self->enroll_stage);
  for (guint i = 0; i < self->enroll_stage; i++)
    {
      gsize len = 0;
      const guint8 *data = g_bytes_get_data (self->engine_enroll_payloads[i], &len);

      if (!engine_set_parse (data, len, &frames[n_frames]))
        {
          valid = FALSE;
          break;
        }
      n_frames++;
    }
  if (valid && egis0575_e_enroll_finalize (frames, (int) n_frames,
                                            &groups, &n_groups) == 0 &&
      n_groups > 0 && n_groups <= EGIS0575_E_ENROLL_MAX_SAMPLES)
    feats = pack_engine_groups (groups, n_groups, self->engine_enroll_input);
  for (guint i = 0; i < n_frames; i++)
    engine_set_clear (&frames[i]);
  g_free (frames);
  for (int i = 0; i < n_groups; i++)
    engine_set_clear (&groups[i]);
  g_free (groups);
  return feats;
}

/* Enrollment with the Windows engine: one press, one serialised payload. */
static void
engine_enroll_candidate (FpDevice *dev, const Egis0575EFeatureSet *set, gboolean extracted)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpPrint *enroll_print = NULL;
  g_autoptr(GBytes) payload = NULL;
  Egis0575EnrollCandidateCheck check;

  fpi_device_get_enroll_data (dev, &enroll_print);
  check = engine_prepare_enroll_candidate (self, set, extracted, &payload);
  self->engine_enroll_attempts++;
  if (check.result != EGIS0575_ENROLL_CANDIDATE_ACCEPT &&
      check.result != EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED)
    {
      const char *message = "EH575 enrollment could not collect enough engine features; retry with a firmer, centered press";

      if (check.result == EGIS0575_ENROLL_CANDIDATE_SAME_SPOT)
        message = "EH575 enrollment kept seeing the same finger position; move the finger to a clearly different spot and retry";
      else if (check.result == EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED)
        message = "EH575 enrollment could not compare this frame with the existing gallery; retry";
      else if (check.result == EGIS0575_ENROLL_CANDIDATE_SERIALIZE_FAILED)
        message = "EH575 enrollment could not serialise the engine features; retry";
      enroll_reject_candidate (dev, &check, extracted ? set->count : -1,
                               extracted ? set->binarize_status : -1, message);
      return;
    }
  self->engine_enroll_rejects = 0;
  log_enroll_candidate (self, &check, set->count, set->binarize_status);
  g_clear_pointer (&self->engine_enroll_payloads[self->enroll_stage], g_bytes_unref);
  self->engine_enroll_payloads[self->enroll_stage] = g_steal_pointer (&payload);
  self->engine_enroll_pooled++;
  self->enroll_stage++;

  fpi_device_enroll_progress (dev, self->enroll_stage, enroll_print, NULL);
  self->capture_armed = FALSE;
  self->turn_open = FALSE;
  self->waiting_for_lift = TRUE;
  fp_info ("Engine enroll stage %u/%u captured (%d features)",
           self->enroll_stage, self->engine_enroll_samples, set->count);

  if (self->enroll_stage < self->engine_enroll_samples)
    return;

  {
    GVariant *feats = engine_enroll_finalize_template (self);

    if (feats)
      {
        fpi_print_set_type (enroll_print, FPI_PRINT_RAW);
        g_object_set (enroll_print, "fpi-data", feats, NULL);
        self->stop = TRUE;
        self->capture_action = FPI_DEVICE_ACTION_NONE;
        fpi_device_enroll_complete (dev, g_object_ref (enroll_print), NULL);
      }
    else
      {
        self->stop = TRUE;
        self->capture_action = FPI_DEVICE_ACTION_NONE;
        fpi_device_enroll_complete (dev,
                                    NULL,
                                    fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                              "EH575 Windows-engine enrollment finalization failed; retry"));
      }
  }
}

static void
engine_enroll_frame (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  Egis0575EFeatureSet set = { 0 };
  gboolean extracted = self->engine_raw && egis0575_e_extract (self->engine_raw, &set) == 0;

  engine_raw_clear (self);
  engine_enroll_candidate (dev, &set, extracted);
  engine_set_clear (&set);
}

/* Local enrollment experiment. A 4x2 grid gives square cells on the 2:1
 * model-5 image. Only oriented features survive serialization. */
static gboolean
enroll_rank_frame (const Egis0575EFeatureSet *set,
                   const guint8              *raw,
                   Egis0575EnrollRank        *rank)
{
  gboolean occupied[2][4] = { { FALSE } };

  if (!set->features || set->count > EGIS0575_E_ENROLL_MAX_FEATURES ||
      set->width != 308 || set->height != 154)
    return FALSE;
  for (int i = 0; i < set->count; i++)
    {
      const Egis0575EFeature *feature = &set->features[i];
      int x, y;

      if (feature->angle < 0)
        continue;
      if (feature->angle >= 360 || feature->x < 0 || feature->x >= set->width ||
          feature->y < 0 || feature->y >= set->height)
        return FALSE;
      x = feature->x * 4 / set->width;
      y = feature->y * 2 / set->height;
      if (!occupied[y][x])
        {
          occupied[y][x] = TRUE;
          rank->spread++;
        }
      rank->features++;
    }
  if (rank->features < EGIS0575_M_MIN_FEATURES)
    return FALSE;
  for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
    rank->clipped += raw[i] == 0 || raw[i] == 255;
  return TRUE;
}

static gboolean
enroll_rank_better (const Egis0575EnrollRank *candidate, const Egis0575EnrollRank *best)
{
  if (candidate->spread != best->spread)
    return candidate->spread > best->spread;
  if (candidate->clipped != best->clipped)
    return candidate->clipped < best->clipped;
  if (candidate->grain != best->grain)
    return candidate->grain < best->grain;
  return candidate->features > best->features;
}

static void
collect_enroll_frame (FpDeviceEgis0575 *self, gint64 now, gboolean quality_ok)
{
  Egis0575EnrollSelection *selection = &self->selection;
  Egis0575EnrollRank rank = { .grain = self->quality_grain_pct_x1000 };
  Egis0575EFeatureSet set = { 0 };

  if (selection->frames++ == 0)
    selection->started_us = now;
  if (!quality_ok)
    return;

  if (self->engine_raw && egis0575_e_extract (self->engine_raw, &set) == 0 &&
      enroll_rank_frame (&set, self->engine_raw, &rank) &&
      (!selection->set.features || enroll_rank_better (&rank, &selection->rank)))
    {
      engine_set_clear (&selection->set);
      selection->set = set;
      set = (Egis0575EFeatureSet) { 0 };
      selection->rank = rank;
      selection->selected = selection->frames;
      selection->ridge_pixels = self->quality_ridge_pixels;
      selection->minutiae = self->quality_minutiae;
      selection->stretch_p5 = self->quality_stretch_p5;
      selection->stretch_p99 = self->quality_stretch_p99;
    }
  engine_raw_clear (self);
  engine_set_clear (&set);
}

static void
poll_after_capture (FpDeviceEgis0575 *self, FpiSsm *ssm, FpDevice *dev)
{
  if (self->stop)
    fpi_ssm_jump_to_state (ssm, SM_DONE);
  else
    restart_capture_cycle (self, ssm, dev, "post-accept poll", EGIS0575_POST_CAPTURE_POLL_DELAY_MS);
}

static void
finish_enroll_selection (FpDeviceEgis0575 *self, FpiSsm *ssm, FpDevice *dev, gboolean lifted)
{
  Egis0575EnrollSelection best = self->selection;

  /* Detach before calling progress handlers. Comparison, serialization and
   * the rejected-press budget apply once, through the normal admission path. */
  self->selection = (Egis0575EnrollSelection) { 0 };
  if (fpi_device_action_is_cancelled (dev))
    {
      engine_set_clear (&best.set);
      fpi_ssm_jump_to_state (ssm, SM_DONE);
      return;
    }
  fp_dbg ("Enroll selection: selected=%u/%u cells=%u clipped=%u features=%d",
          best.selected, best.frames, best.rank.spread, best.rank.clipped, best.rank.features);
  if (best.selected)
    {
      self->quality_stage2_ok = self->quality_stage2_evaluated;
      self->quality_grain_pct_x1000 = best.rank.grain;
      self->quality_ridge_pixels = best.ridge_pixels;
      self->quality_minutiae = best.minutiae;
      self->quality_stretch_p5 = best.stretch_p5;
      self->quality_stretch_p99 = best.stretch_p99;
    }
  engine_enroll_candidate (dev, &best.set, best.selected != 0);
  engine_set_clear (&best.set);
  if (lifted && !self->stop)
    {
      self->waiting_for_lift = FALSE;
      self->waiting_for_lift_since = 0;
      self->capture_armed = TRUE;
      report_finger_status (self, FALSE, "lift during enrollment selection");
    }
  poll_after_capture (self, ssm, dev);
}

static void
engine_record_pair (Egis0575EngineMatchSummary *summary,
                    guint                       gallery_index,
                    Egis0575EnginePair          pair)
{
  summary->max_votes = MAX (summary->max_votes, pair.votes);
  if (pair.score > summary->best_score ||
      (pair.score == summary->best_score && pair.votes > summary->best_votes))
    {
      summary->best_score = pair.score;
      summary->best_votes = pair.votes;
      summary->best_probe_index = summary->valid_probes;
      summary->best_gallery_index = gallery_index;
    }
  if (pair.votes >= EGIS0575_ENGINE_MIN_VOTES && pair.score >= EGIS0575_ENGINE_MATCH_SCORE)
    summary->matched = TRUE;
}

/* Score the entire row once, including galleries after the first hit. The
 * final log needs every pair and the final probe count. No live probe or
 * rescue image needs to survive this call. */
static gboolean
engine_collect_probe (FpDeviceEgis0575          *self,
                      const Egis0575EFeatureSet *probe)
{
  Egis0575EngineMatchSummary *summary = &self->engine_summary;
  Egis0575EnginePair *row;

  if (!probe || !probe->features || probe->count < EGIS0575_M_MIN_FEATURES ||
      !self->engine_gallery || !self->engine_gallery_n ||
      summary->valid_probes >= EGIS0575_VERIFY_PROBE_FRAMES)
    return FALSE;

  if (!self->engine_pairs)
    self->engine_pairs = g_new (Egis0575EnginePair, EGIS0575_VERIFY_PROBE_FRAMES * self->engine_gallery_n);
  row = self->engine_pairs + summary->valid_probes * self->engine_gallery_n;
  summary->valid_probes++;
  for (guint g = 0; g < self->engine_gallery_n; g++)
    {
      row[g].score = egis0575_e_match (&self->engine_gallery[g], probe, &row[g].votes);
      engine_record_pair (summary, g + 1, row[g]);
    }
  return TRUE;
}

static Egis0575EngineVerdict
engine_match_verdict (const Egis0575EngineMatchSummary *summary)
{
  g_return_val_if_fail (summary != NULL, EGIS0575_ENGINE_VERDICT_RETRY);

  if (summary->matched)
    return EGIS0575_ENGINE_VERDICT_MATCH;
  /* Extraction quality is decided before matching. A valid probe that has
   * few correspondences is a biometric no-match, not a capture retry. */
  if (summary->valid_probes == 0)
    return EGIS0575_ENGINE_VERDICT_RETRY;
  return EGIS0575_ENGINE_VERDICT_NO_MATCH;
}

/* Only used when neither matcher has a usable probe. */
static GError *
verify_retry_error (FpDeviceRetry reason)
{
  if (reason == FP_DEVICE_RETRY_TOO_FAST)
    return fpi_device_retry_new_msg (reason, "EH575 touch was too brief. Hold the finger still a little longer.");
  if (reason == FP_DEVICE_RETRY_REMOVE_FINGER)
    return fpi_device_retry_new_msg (reason, "EH575 could not capture usable features. Lift the finger and try again.");
  return fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                   "EH575 could not capture usable features. Press more firmly and keep the finger still.");
}

static void
engine_finalize_verify (FpDeviceEgis0575 *self, FpiSsm *ssm, FpDevice *dev, FpDeviceRetry empty_retry)
{
  const Egis0575EngineMatchSummary *summary = &self->engine_summary;
  guint probes = summary->valid_probes;
  Egis0575EngineVerdict verdict;

  if (fpi_device_get_current_action (dev) != FPI_DEVICE_ACTION_VERIFY)
    {
      fp_warn ("Ignoring stale engine verify state for action %d",
               fpi_device_get_current_action (dev));
      engine_state_clear (self);
      return;
    }

  verdict = engine_match_verdict (summary);
  for (guint p = 0; p < probes; p++)
    for (guint g = 0; g < self->engine_gallery_n; g++)
      {
        const Egis0575EnginePair *pair = &self->engine_pairs[p * self->engine_gallery_n + g];

        fp_info ("Engine match: probe %u/%u gallery %u/%u score=%d votes=%d",
                 p + 1, probes, g + 1, self->engine_gallery_n, pair->score, pair->votes);
      }

  fp_info ("Engine verify: probes=%u best_score=%d best_votes=%d max_votes=%d "
           "best_probe=%u best_gallery=%u => %s",
           probes, summary->best_score, summary->best_votes, summary->max_votes,
           summary->best_probe_index, summary->best_gallery_index,
           verdict == EGIS0575_ENGINE_VERDICT_MATCH ? "MATCH" :
           verdict == EGIS0575_ENGINE_VERDICT_RETRY ? "RETRY" : "NO-MATCH");
  engine_state_clear (self);
  self->stop = TRUE;
  self->capture_action = FPI_DEVICE_ACTION_NONE;
  fpi_ssm_jump_to_state (ssm, SM_DONE);

  if (verdict == EGIS0575_ENGINE_VERDICT_RETRY)
    fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, verify_retry_error (empty_retry));
  else
    fpi_device_verify_report (dev,
                              verdict == EGIS0575_ENGINE_VERDICT_MATCH ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL,
                              NULL, NULL);
  fpi_device_verify_complete (dev, NULL);
}

static guint
verify_probe_count (FpDeviceEgis0575 *self)
{
  if (self->engine_mode)
    return self->engine_summary.valid_probes;
  return self->verify_probes ? self->verify_probes->len : 0;
}

/* Multi-frame verify: verdict when the probe target is reached, the finger
 * is lifted, or the turn times out. */
static void
finalize_verify (FpDeviceEgis0575 *self, FpiSsm *ssm, FpDevice *dev, FpDeviceRetry empty_retry)
{
  FpPrint *verify_print = NULL;
  g_autoptr(GVariant) stored = NULL;
  gboolean match = FALSE;
  int best_overall = 0;
  const Egis0575MFeatureSet *best_probe = NULL;

  if (self->engine_mode)
    {
      engine_finalize_verify (self, ssm, dev, empty_retry);
      return;
    }

  fpi_device_get_verify_data (dev, &verify_print);
  g_object_get (verify_print, "fpi-data", &stored, NULL);

  if (!stored || !self->verify_gallery)
    {
      g_ptr_array_set_size (self->verify_probes, 0);
      self->stop = TRUE;
      self->capture_action = FPI_DEVICE_ACTION_NONE;
      fpi_ssm_jump_to_state (ssm, SM_DONE);
      fpi_device_verify_complete (dev,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                            "no feature gallery in verify print"));
      return;
    }

  if (!self->verify_probes || self->verify_probes->len == 0)
    {
      self->stop = TRUE;
      self->capture_action = FPI_DEVICE_ACTION_NONE;
      fpi_ssm_jump_to_state (ssm, SM_DONE);
      fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, verify_retry_error (empty_retry));
      fpi_device_verify_complete (dev, NULL);
      return;
    }

  match = select_matching_probe (self->verify_probes, self->verify_gallery,
                                  self->verify_gallery_n, self->second_chance,
                                  &best_overall) != NULL;

  fp_info ("Verify (multi-frame): probes=%u best_score=%d/%d => %s",
           self->verify_probes->len, best_overall, EGIS0575_M_MATCH_THRESHOLD,
           match ? "MATCH" : "NO-MATCH");

  /* Template feedback: only a confident match may teach (see the rails on
   * feedback_teach). Runs before verify_probes is truncated. */
  if (match && self->verify_feedback)
    {
      g_autoptr(GBytes) enrolled_id = g_variant_get_data_as_bytes (stored);
      Egis0575FeedbackEntry *entry = feedback_cache_lookup (self, enrolled_id);

      if (entry)
        {
          best_probe = select_matching_probe (self->verify_probes, entry->frames,
                                               entry->n_enrolled, FALSE, NULL);
          if (best_probe)
            feedback_teach (self, enrolled_id, best_probe);
        }
    }

  g_ptr_array_set_size (self->verify_probes, 0);

  self->stop = TRUE;
  self->capture_action = FPI_DEVICE_ACTION_NONE;
  fpi_ssm_jump_to_state (ssm, SM_DONE);
  /* NULL print: our probe template never equals the enrolled one and a
   * non-NULL print makes fprintd warn "scanned print that is not matching". */
  fpi_device_verify_report (dev,
                            match ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL,
                            NULL,
                            NULL);
  fpi_device_verify_complete (dev, NULL);
}

static gboolean
enroll_frame_is_usable (FpDeviceEgis0575                  *self,
                        const Egis0575MFeatureSet        *frame,
                        Egis0575EnrollCandidateCheck     *check)
{
  *check = (Egis0575EnrollCandidateCheck) { .result = EGIS0575_ENROLL_CANDIDATE_ACCEPT };
  if (frame->n < EGIS0575_M_MIN_FEATURES)
    check->result = EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW;
  else if (frame->n > EGIS0575_M_MAX_FEATURES)
    check->result = EGIS0575_ENROLL_CANDIDATE_FEATURES_HIGH;
  else
    {
      for (guint i = 0; i < self->enroll_stage; i++)
        {
          int pairs = 0;
          int score = 0;

          if (feature_frames_equal (frame, &self->enroll_feats[i]))
            {
              check->result = EGIS0575_ENROLL_CANDIDATE_EXACT_DUPLICATE;
              if (!check->matched_stage)
                check->matched_stage = i + 1;
            }
          if (self->enroll_sim_threshold > 0)
            score = egis0575_m_score (frame, &self->enroll_feats[i], &pairs);
          if (score > check->similarity)
            {
              check->similarity = score;
              check->pairs = (guint) pairs;
              check->matched_stage = i + 1;
            }
        }
      if (check->result == EGIS0575_ENROLL_CANDIDATE_ACCEPT &&
          self->enroll_sim_threshold > 0 && check->similarity >= self->enroll_sim_threshold)
        check->result = EGIS0575_ENROLL_CANDIDATE_SAME_SPOT;
    }
  return check->result == EGIS0575_ENROLL_CANDIDATE_ACCEPT;
}

static void
enroll_feature_frame (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpPrint *enroll_print = NULL;
  Egis0575MFeatureSet *fs = &self->enroll_feats[self->enroll_stage];
  Egis0575EnrollCandidateCheck check;

  fpi_device_get_enroll_data (dev, &enroll_print);

  /* Never force a bad or duplicate frame into the template to finish an
   * enrollment. Retry a bounded number of presses, then fail closed. */
  if (!enroll_frame_is_usable (self, fs, &check))
    {
      enroll_reject_candidate (dev, &check, fs->n, -1,
                               "EH575 enrollment repeatedly produced insufficient or duplicate features; retry with distinct finger positions");
      return;
    }

  self->enroll_sim_rejects = 0;
  log_enroll_candidate (self, &check, fs->n, -1);
  self->enroll_stage++;

  /* The enrollment template starts as FPI_PRINT_UNDEFINED and is reused across
   * progress callbacks. Only set the final print type once, right before
   * completion, otherwise repeated fpi_print_set_type() calls trip the internal
   * assertion that the type must still be undefined. */
  fpi_device_enroll_progress (dev, self->enroll_stage, enroll_print, NULL);

  self->capture_armed = FALSE;
  self->turn_open = FALSE;
  self->waiting_for_lift = TRUE;

  fp_info ("Enroll stage %u/%u captured (%d features); waiting for lift",
           self->enroll_stage, EGIS0575_ENROLL_FRAMES, fs->n);
  log_enroll_frame_diag (self, fs);

  if (self->enroll_stage < EGIS0575_ENROLL_FRAMES)
    return;

  GVariant *feats = pack_feature_frames (self->enroll_feats, EGIS0575_ENROLL_FRAMES,
                                         self->calibration);
  fpi_print_set_type (enroll_print, FPI_PRINT_RAW);
  g_object_set (enroll_print, "fpi-data", feats, NULL);

  self->stop = TRUE;
  self->capture_action = FPI_DEVICE_ACTION_NONE;
  fpi_device_enroll_complete (dev, g_object_ref (enroll_print), NULL);
}

static void
on_frame_accepted_enroll (FpDevice *dev,
                          FpImage  *img)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (self->engine_enroll)
    {
      g_object_unref (img);
      engine_enroll_frame (dev);
      return;
    }

  egis0575_m_extract (img->data, img->width, img->height,
                      &self->enroll_feats[self->enroll_stage]);
  g_object_unref (img);
  enroll_feature_frame (dev);
}

/* Single-shot like verify: hand the stage-2-qualifying image straight back to
 * fp_device_capture_finish(). This is the exact resized snapshot the engine matcher
 * sees, so PGM debug tooling stores the same pixels the matcher would.
 * Setting stop=TRUE lets the SSM wind down to SM_DONE after we complete; without
 * it the poll loop would keep running past the completed action. */
static void
on_frame_accepted_capture (FpDevice *dev,
                           FpImage  *img)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  self->stop = TRUE;
  self->capture_action = FPI_DEVICE_ACTION_NONE;
  fpi_device_capture_complete (dev, img, NULL);
}

static void
on_frame_accepted (FpDevice *dev,
                   FpImage  *img)
{
  switch (fpi_device_get_current_action (dev))
    {
    case FPI_DEVICE_ACTION_ENROLL:
      on_frame_accepted_enroll (dev, img);
      break;

    case FPI_DEVICE_ACTION_VERIFY:
      /* handled by the multi-frame probe path in save_img */
      g_object_unref (img);
      break;

    case FPI_DEVICE_ACTION_CAPTURE:
      on_frame_accepted_capture (dev, img);
      break;

    case FPI_DEVICE_ACTION_IDENTIFY:
    case FPI_DEVICE_ACTION_NONE:
    case FPI_DEVICE_ACTION_PROBE:
    case FPI_DEVICE_ACTION_OPEN:
    case FPI_DEVICE_ACTION_CLOSE:
    case FPI_DEVICE_ACTION_LIST:
    case FPI_DEVICE_ACTION_DELETE:
    case FPI_DEVICE_ACTION_CLEAR_STORAGE:
    default:
      g_object_unref (img);
      break;
    }
}

/*
 * save_img: called once per completed post-init sequence with the raw 5356-byte
 * frame in transfer->buffer.  Implements the per-touch turn flow:
 *
 *  1. No finger / zero frame → close any open turn, clear waiting_for_lift if
 *     set, arm for next touch. A lift mid-turn (settle or evaluate window) thus
 *     immediately ends the turn and re-arms.
 *  2. Finger present, waiting_for_lift or not armed → ignore.
 *  3. Once armed, wait for the settle window. Adaptive v5 verification may
 *     evaluate one stable frame early.
 *  4. Run the quality gate per frame. Verification collects probes. Enrollment
 *     uses the first pass by default or selects one frame within this press.
 *  5. A turn deadline ends collection and requires a lift before another turn.
 */
static void
save_img (FpiUsbTransfer *transfer, FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiSsm *ssm = transfer->ssm;
  gsize nonzero = count_nonzero_bytes (transfer);
  gboolean has_valid_data = nonzero > 0;
  gboolean select_enroll = self->engine_enroll && self->enroll_select &&
                           fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_ENROLL;

  /* Small command/ack successes do not prove that imaging recovered. Only
   * a complete raw frame (even an idle one) clears the recovery budget. */
  if (transfer->actual_length == EGIS0575_IMGSIZE)
    self->timeout_recoveries = 0;

  dump_frame_if_requested (self, transfer, nonzero);
  self->frame_reads_this_claim += 1;
  fp_dbg ("Frame reads in current claim: %u/%u",
          self->frame_reads_this_claim,
          EGIS0575_MAX_FRAMES_PER_CLAIM);

  if (self->stop)
    {
      fpi_ssm_jump_to_state (ssm, SM_DONE);
      return;
    }

  /* Do not arm detection until consecutive low-spread idle frames establish
   * a baseline. Startup can occur with a finger already held on the sensor. */
  if (self->background_warmup_remaining > 0)
    {
      gint64 now = g_get_monotonic_time ();

      if (self->background_warmup_started_at == 0)
        self->background_warmup_started_at = now;
      if (now - self->background_warmup_started_at > EGIS0575_PHANTOM_LIFT_TIMEOUT_MS * 1000)
        {
          fpi_ssm_mark_failed (ssm,
                               fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                         "EH575 could not establish an idle background; remove the finger and retry"));
          return;
        }
      /* Check zero frames too: skipping them before this check would leave
       * a failed adoption waiting forever in background warmup. */
      if (self->cal_recovery_adopted && frame_is_uniform (transfer))
        {
          fp_warn ("Adopted calibration produced uniform frames; resuming calibration re-reads (%u/%d)",
                   self->cal_read_recoveries, EGIS0575_CAL_READ_MAX_RECOVERIES);
          calibration_clear_cached (self);
          clear_background (self);
          self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
          fpi_ssm_jump_to_state_delayed (ssm, SM_CAL_START,
                                         EGIS0575_CAL_REREAD_DELAY_MS);
          return;
        }
      if (has_valid_data && update_warm_background (self, transfer))
        {
          if (self->cal_recovery_adopted)
            {
              fp_info ("Adopted calibration produces nonuniform idle frames; recovery complete");
              calibration_mark_vdm_valid (self);
              self->cal_recovery_adopted = FALSE;
            }
          self->background_warmup_remaining--;
          if (self->background_warmup_remaining == 0)
            {
              self->background_warmup_started_at = 0;
              /* The last warmup frame already established idle. A touch on
               * the very next frame must start a usable turn. */
              if (!self->waiting_for_lift && !pgm_debug_enabled ())
                {
                  self->capture_armed = TRUE;
                  report_finger_status (self, FALSE, "background ready");
                }
            }
          fp_dbg ("Background warmup: grabbed idle baseline (%u frame(s) left)",
                  self->background_warmup_remaining);
        }
      else
        {
          g_clear_pointer (&self->background, g_free);
          self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
          fp_dbg ("Background warmup: waiting for nonuniform idle frames; remove the finger");
        }
      restart_for_next_poll (self, ssm, dev, "background warmup");
      return;
    }

  if (pgm_debug_enabled ())
    {
      gboolean present_now;

      pgm_debug_maybe_capture (self, transfer, (guint) nonzero);
      present_now = has_valid_data && finger_detected (self, transfer);
      if (!present_now && has_valid_data)
        update_warm_background (self, transfer);
      report_finger_status (self, present_now, present_now ? "pgm debug present" : "pgm debug absent");
      restart_for_next_poll (self, ssm, dev, "pgm debug poll");
      return;
    }

  /* ---- No-finger path (zero frame or below detection threshold) ---- */
  if (!has_valid_data || !finger_detected (self, transfer))
    {
      gboolean idle_frame = has_valid_data && update_warm_background (self, transfer);

      /* Only a full idle frame confirms a lift. Discard a pending selection
       * on a blank or ambiguous read so it cannot carry into the next press. */
      if (select_enroll && self->selection.frames)
        {
          if (idle_frame)
            {
              finish_enroll_selection (self, ssm, dev, TRUE);
              return;
            }
          press_samples_clear (self);
        }

      /* Lift during a verify turn ends collection: match what we have.
       * The action guard is load-bearing: residual probes from a cancelled
       * verify can still be present here, and finalize_verify on an enroll
       * or capture trips the current-action asserts without ever completing
       * that action (verify-complete hangs the enroll). */
      if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY &&
          (self->turn_open || verify_probe_count (self) > 0))
        {
          /* Only a full idle frame during settling supports a quick-lift
           * hint. A blank or broken read gives no evidence of touch length. */
          gboolean quick_lift = idle_frame && self->turn_open && !self->early_evaluated &&
                                g_get_monotonic_time () - self->finger_first_detected_time <
                                self->finger_settle_ms * 1000;

          fp_dbg ("Lift detected with %u verify probes; finalizing", verify_probe_count (self));
          self->turn_open = FALSE;
          self->capture_armed = FALSE;
          self->waiting_for_lift = TRUE;
          report_finger_status (self, FALSE, "lift (verify finalize)");
          finalize_verify (self, ssm, dev, quick_lift ? FP_DEVICE_RETRY_TOO_FAST : FP_DEVICE_RETRY_GENERAL);
          return;
        }

      /* Any lift clears the "wait for lift" block and arms a fresh turn. */
      if (self->waiting_for_lift)
        {
          self->waiting_for_lift = FALSE;
          self->waiting_for_lift_since = 0;
          fp_dbg ("Lift detected; re-arming for next touch");
        }

      /* Finger absent: dump any open turn so the next touch starts a fresh
       * settle + timeout window anchored on the new finger-present moment.
       * This covers a lift at any point during a turn (settle or evaluate
       * window), not just after a timeout. */
      self->turn_open = FALSE;
      if (has_valid_data && sensor_health_watchdog (self, transfer, ssm, dev))
        return;   /* watchdog redirected the SSM into recovery */
      self->capture_armed = TRUE;
      report_finger_status (self, FALSE, has_valid_data ? "below threshold" : "zero frame");
      /* Duty-cycled idle frame poll */
      restart_for_next_poll_delayed (self, ssm, dev, "idle poll",
                                     idle_frame_delay_ms (self, dev));
      return;
    }

  /* ---- Finger present ---- */
  /* If they haven't lifted yet... */
  if (self->waiting_for_lift)
    {
      if (self->waiting_for_lift_since == 0)
        self->waiting_for_lift_since = g_get_monotonic_time ();

      /* A long press is still a press. Only low-spread idle data can repair
       * a drifted baseline; time alone cannot authorize a background refresh. */
      if (g_get_monotonic_time () - self->waiting_for_lift_since >
          EGIS0575_PHANTOM_LIFT_TIMEOUT_MS * 1000 &&
          update_warm_background (self, transfer))
        {
          fp_warn ("Finger reported present for >%d ms; refreshing from low-spread idle data",
                   EGIS0575_PHANTOM_LIFT_TIMEOUT_MS);
          self->waiting_for_lift = FALSE;
          self->waiting_for_lift_since = 0;
          self->turn_open = FALSE;
          self->capture_armed = TRUE;
          report_finger_status (self, FALSE, "stuck-presence recovery");
          restart_for_next_poll (self, ssm, dev, "stuck-presence recovery");
          return;
        }

      fp_dbg ("Finger still on sensor; waiting for lift before next turn");
      restart_for_next_poll (self, ssm, dev, "waiting for lift");
      return;
    }

  if (!self->turn_open)
    {
      self->finger_first_detected_time = g_get_monotonic_time ();
      self->turn_open = TRUE;
      report_finger_status (self, TRUE, "finger detected");
    }

  {
    gint64 now = g_get_monotonic_time ();
    gint64 elapsed = now - self->finger_first_detected_time;

    /* Check deadlines at frame arrival, before extracting another candidate. */
    if (select_enroll && self->selection.frames &&
        (now - self->selection.started_us >= EGIS0575_ENROLL_SELECT_MS * 1000 ||
         elapsed > EGIS0575_TURN_TIMEOUT_MS * 1000))
      {
        finish_enroll_selection (self, ssm, dev, FALSE);
        return;
      }

    /* Turn timeout: fail, require lift before next attempt. A verify turn
     * with collected probes finalizes instead of discarding them. */
    if (elapsed > EGIS0575_TURN_TIMEOUT_MS * 1000)
      {
        /* Same action guard as the lift path: only a live VERIFY action
         * may consume collected probes; enroll/capture fall through to
         * the plain timeout handling below. */
        if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY)
          {
            fp_dbg ("Turn timed out with %u verify probes; finalizing", verify_probe_count (self));
            self->turn_open = FALSE;
            self->capture_armed = FALSE;
            self->waiting_for_lift = TRUE;
            finalize_verify (self, ssm, dev, FP_DEVICE_RETRY_REMOVE_FINGER);
            return;
          }

        fp_warn ("Turn timed out after %lld ms; waiting for lift before retry",
                 (long long) (elapsed / 1000));
        self->turn_open = FALSE;
        self->capture_armed = FALSE;
        self->waiting_for_lift = TRUE;
        report_finger_status (self, FALSE, "turn timeout");
        restart_for_next_poll (self, ssm, dev, "turn timeout");
        return;
      }

    /* Wait for a lift before arming for the FIRST capture */
    if (!self->capture_armed)
      {
        fp_dbg ("Capture not armed; ignoring finger frame");
        restart_for_next_poll (self, ssm, dev, "not armed");
        return;
      }

    if (!press_settled (self, transfer, elapsed))
      {
        fp_dbg ("Finger settling (%lld ms / %u ms)", (long long) (elapsed / 1000), self->finger_settle_ms);
        restart_for_next_poll (self, ssm, dev, "finger settling");
        return;
      }

    /* Past settle, within turn window: evaluate quality. */
    {
      g_autoptr(FpImage) resized = NULL;
      guint grain_pct_x1000 = 0;
      guint ridge_pixels = 0;
      guint minutiae = 0;
      guint stretch_p5 = 0;
      guint stretch_p99 = 0;
      gboolean quality_ok;

      resized = create_processed_snapshot (self, transfer);
      if (!resized)
        {
          fpi_ssm_mark_failed (ssm,
                               fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                         "EH575 returned invalid frame dimensions"));
          return;
        }

      /* Default/shadow normalise and stretch in-place. Native v5 deliberately
       * skips NBIS Stage-2; extraction below still enforces >=11 features. */
      quality_ok = frame_quality_gate (self, fpi_device_get_current_action (dev),
                                       transfer, resized, &grain_pct_x1000,
                                       &ridge_pixels, &minutiae, &stretch_p5, &stretch_p99);

      self->quality_stage2_ok = self->quality_stage2_evaluated && quality_ok;
      self->quality_grain_pct_x1000 = grain_pct_x1000;
      self->quality_ridge_pixels = ridge_pixels;
      self->quality_minutiae = minutiae;
      self->quality_stretch_p5 = stretch_p5;
      self->quality_stretch_p99 = stretch_p99;
      if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_ENROLL)
        enroll_observe_stage2 (self);
      fp_dbg ("Quality gate=%s native_class=%d at %lld ms: grain=%u.%03u%%/<%u.%03u%% ridge=%u/>%u minutiae=%u (%u..%u) stretch=%u..%u => %s",
               self->quality_stage2_evaluated ? "stage2" : "native",
               self->quality_native_class, (long long) (elapsed / 1000),
               grain_pct_x1000 / 1000, grain_pct_x1000 % 1000,
               EGIS0575_STAGE2_GRAIN_PCT_X1000 / 1000, EGIS0575_STAGE2_GRAIN_PCT_X1000 % 1000,
               ridge_pixels, EGIS0575_STAGE2_MIN_RIDGE_PIXELS,
               minutiae, EGIS0575_STAGE2_MIN_MINUTIAE, EGIS0575_STAGE2_MAX_MINUTIAE,
               stretch_p5, stretch_p99, quality_ok ? "accept" : "retry");

      maybe_write_live_frame_pgm (resized);

      /* The first gate pass opens the window. Count later rejections too,
       * so a noisy press cannot extend collection indefinitely. */
      if (select_enroll && (quality_ok || self->selection.frames))
        {
          collect_enroll_frame (self, now, quality_ok);
          now = g_get_monotonic_time ();
          if (self->selection.frames >= EGIS0575_ENROLL_SELECT_FRAMES ||
              now - self->selection.started_us >= EGIS0575_ENROLL_SELECT_MS * 1000 ||
              now - self->finger_first_detected_time >= EGIS0575_TURN_TIMEOUT_MS * 1000 ||
              claim_needs_recycle (self))
            finish_enroll_selection (self, ssm, dev, FALSE);
          else
            restart_for_next_poll (self, ssm, dev, "enrollment selection");
          return;
        }

      if (quality_ok)
        {
          guint tone_mean, low_rail, high_rail;

          image_tone_stats (resized, &tone_mean, &low_rail, &high_rail);
          fp_dbg ("Frame accepted at %lld ms (tone: mean=%u, low-rail=%u/1000, high-rail=%u/1000)",
                  (long long) (elapsed / 1000), tone_mean, low_rail, high_rail);

          if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY && self->engine_mode)
            {
              Egis0575EFeatureSet probe = { 0 };
              gboolean extracted = self->engine_raw && extract_engine_probe (self, self->engine_raw, &probe) == 0;
              guint collected;

              engine_raw_clear (self);
              if (!extracted || !engine_collect_probe (self, &probe))
                {
                  fp_dbg ("Engine quality: unusable probe, feature count=%d", probe.count);
                  engine_set_clear (&probe);
                  restart_for_next_poll (self, ssm, dev, "insufficient engine features");
                  return;
                }
              collected = self->engine_summary.valid_probes;
              fp_info ("Engine quality: stage2=%s grain=%u.%03u%% ridge=%u minutiae=%u "
                       "stretch=%u..%u features=%d binarize=0x%02x probe=%u/%u gallery=%u",
                       !self->quality_stage2_evaluated ? "bypassed-native" :
                       self->quality_stage2_ok ? "accept" : "retry",
                       self->quality_grain_pct_x1000 / 1000,
                       self->quality_grain_pct_x1000 % 1000,
                       self->quality_ridge_pixels, self->quality_minutiae,
                       self->quality_stretch_p5, self->quality_stretch_p99,
                       probe.count, probe.binarize_status,
                       collected, EGIS0575_VERIFY_PROBE_FRAMES, self->engine_gallery_n);
              fp_info ("Engine probe %u/%u captured (%d features)",
                       collected, EGIS0575_VERIFY_PROBE_FRAMES, probe.count);
              engine_set_clear (&probe);
              if (self->engine_summary.matched)
                fp_info ("Engine probe %u already matches; finalizing early", collected);
              if (self->engine_summary.matched || collected >= EGIS0575_VERIFY_PROBE_FRAMES)
                engine_finalize_verify (self, ssm, dev, FP_DEVICE_RETRY_GENERAL);
              else
                restart_for_next_poll (self, ssm, dev, "engine probe collection");
              return;
            }

          if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY &&
              self->verify_probes)
            {
              /* Multi-frame verify: keep collecting qualifying frames within
               * the turn; finalize on target count, lift, or turn timeout.
               * turn_open/capture_armed stay set so the settle window is not
               * repeated per probe. */
              Egis0575MFeatureSet *fs = g_new (Egis0575MFeatureSet, 1);

              egis0575_m_extract (resized->data, resized->width, resized->height, fs);
              if (fs->n < EGIS0575_M_MIN_FEATURES || fs->n > EGIS0575_M_MAX_FEATURES)
                {
                  feature_set_free (fs);
                  restart_for_next_poll (self, ssm, dev, "insufficient verify features");
                  return;
                }
              g_ptr_array_add (self->verify_probes, fs);
              dump_verify_image ("probe", self->verify_probes->len - 1, resized);
              fp_info ("Verify probe %u/%u captured (%d features)",
                       self->verify_probes->len, EGIS0575_VERIFY_PROBE_FRAMES, fs->n);
              log_verify_probe_diag (self, fs);

              /* Early exit: a probe that already clears the verdict needs no
               * further collection — keeps a successful press under ~2s. */
              if (self->verify_gallery &&
                  probe_matches_gallery (fs, self->verify_gallery,
                                         self->verify_gallery_n, self->second_chance, NULL))
                {
                  fp_info ("Verify probe %u already matches; finalizing early",
                           self->verify_probes->len);
                  finalize_verify (self, ssm, dev, FP_DEVICE_RETRY_GENERAL);
                }
              else if (self->verify_probes->len >= EGIS0575_VERIFY_PROBE_FRAMES)
                finalize_verify (self, ssm, dev, FP_DEVICE_RETRY_GENERAL);
              else
                restart_for_next_poll (self, ssm, dev, "verify probe collection");
              return;
            }

          self->turn_open = FALSE;
          self->capture_armed = FALSE;
          on_frame_accepted (dev, g_steal_pointer (&resized));
          poll_after_capture (self, ssm, dev);
          return;
        }
    }

    restart_for_next_poll (self, ssm, dev, "quality gate pending");
  }
}

/*
 * ==================== IO ====================
 */

/* Only confirmed ACK families use this predicate; byte 5 is data/progress,
 * not success, and raw frames have no SIGE header. */
static gboolean
ack_response_is_valid (const guint8 *response, gssize length, gssize expected_length)
{
  return response && expected_length >= 7 && length == expected_length &&
         memcmp (response, "SIGE", 4) == 0 && response[6] == 1;
}

static gboolean
packet_response_is_valid (const Packet *pkt, const guint8 *response, gssize length)
{
  if (!pkt || !pkt->sequence || pkt->length < 5 || !response ||
      pkt->response_length <= 0 || length != pkt->response_length)
    return FALSE;

  switch (pkt->sequence[4])
    {
    case 0x60:
    case 0x61:
    case 0x73:
      return ack_response_is_valid (response, length, 7);

    case 0x62:
      if (pkt->length >= 7 && pkt->sequence[5] == 0x67 && pkt->sequence[6] == 0x03)
        return ack_response_is_valid (response, length, 10);
      break;

    case 0x63:
      return ack_response_is_valid (response, length, pkt->response_length);

    case 0x64:
    case 0x72:
      return length == EGIS0575_IMGSIZE;

    default:
      break;
    }

  /* 97 has a revision field, and the 71 response fields remain unconfirmed.
   * Do not apply the ACK success predicate to either. */
  return TRUE;
}

static GError *
packet_response_error (const Packet *pkt, gssize length)
{
  return fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                  "Invalid EH575 response to command %02x (%" G_GSSIZE_FORMAT " bytes, expected %d)",
                                  pkt->sequence[4], length, pkt->response_length);
}

/* All capture-loop transfers funnel through this wrapper so the driver knows
 * whether a transfer is still in flight. The cancel watchdog must not free
 * the SSM while one is: fpi_ssm_mark_failed() frees synchronously, and the
 * completed transfer's callback would then run on released memory.
 * (The real callback travels in gpointer user_data: function-pointer/object
 * pointer conversion is guaranteed by POSIX dlsym and by GCC/Clang, which
 * libfprint requires anyway.) */
static void
capture_transfer_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiUsbTransferCallback real_cb = user_data;

  self->transfer_in_flight = FALSE;
  real_cb (transfer, dev, NULL, error);
}

/* Capture uses the originating action's retained token. Cleanup has its own
 * token: an already-cancelled action must not turn every shutdown packet into
 * an immediate cancellation, nor may a later action cancel an old shutdown. */
static void
capture_transfer_submit (FpDeviceEgis0575       *self,
                         FpiUsbTransfer         *transfer,
                         FpDevice               *dev,
                         FpiUsbTransferCallback  callback)
{
  GCancellable *cancellable = self->shutdown_started ? self->shutdown_cancellable :
                                                     self->capture_action_cancellable;

  g_assert (!self->transfer_in_flight);
  self->transfer_in_flight = TRUE;
  fpi_usb_transfer_submit (transfer, EGIS0575_TIMEOUT, cancellable,
                           capture_transfer_cb, callback);
}

/* Timeout during a capture cycle: recycle the claim and restart, but only a
 * bounded number of times per action — a sensor that never produces a frame
 * is wedged and must fail cleanly (a completed frame resets the counter in
 * save_img). Returns TRUE if the SSM was failed. */
static gboolean
timeout_recover_or_fail (FpDeviceEgis0575 *self,
                         FpiSsm           *ssm,
                         FpDevice         *dev)
{
  press_samples_clear (self);
  self->timeout_recoveries++;
  if (self->timeout_recoveries > EGIS0575_TIMEOUT_RECOVERY_MAX)
    {
      fp_warn ("Sensor wedged mid-action (%u consecutive timeout recoveries); failing cleanly",
               self->timeout_recoveries);
      fpi_ssm_mark_failed (ssm,
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "EH575 stopped responding mid-action; unplug and replug the sensor, then retry"));
      return TRUE;
    }

  fp_dbg ("Timeout at %s[%d], recycling claim and restarting capture (%u/%u)",
          packet_array_name (self->pkt_array),
          self->current_index,
          self->timeout_recoveries,
          EGIS0575_TIMEOUT_RECOVERY_MAX);
  restart_capture_cycle (self, ssm, dev, "timeout recovery", 0);
  return FALSE;
}

static void
resp_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  const Packet *pkt;

  if (self->stop)
    {
      /* Preserve save_img's claim accounting without parsing a cancelled
       * frame or turning its bytes into a protocol error. */
      if (!error && self->pkt_array && self->current_index == self->pkt_array_len - 1 &&
          self->pkt_array[self->current_index].response_length == EGIS0575_IMGSIZE)
        {
          self->frame_reads_this_claim++;
          if (transfer->buffer && transfer->actual_length == EGIS0575_IMGSIZE)
            self->timeout_recoveries = 0;
          self->current_index = 0;
        }
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }

  if (error)
    {
      if (g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT))
        {
          timeout_recover_or_fail (self, transfer->ssm, dev);
          g_error_free (error);
          return;
        }

      fp_dbg ("Error occurred at index %d of %s array",
              self->current_index,
              packet_array_name (self->pkt_array));
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  pkt = &self->pkt_array[self->current_index];
  if (!packet_response_is_valid (pkt, transfer->buffer, transfer->actual_length))
    {
      fpi_ssm_mark_failed (transfer->ssm, packet_response_error (pkt, transfer->actual_length));
      return;
    }

  fp_dbg ("RX complete for %s[%d]: actual=%zd first-bytes=%02x %02x %02x %02x %02x %02x %02x",
          packet_array_name (self->pkt_array),
          self->current_index,
          transfer->actual_length,
          transfer->actual_length > 0 ? transfer->buffer[0] : 0,
          transfer->actual_length > 1 ? transfer->buffer[1] : 0,
          transfer->actual_length > 2 ? transfer->buffer[2] : 0,
          transfer->actual_length > 3 ? transfer->buffer[3] : 0,
          transfer->actual_length > 4 ? transfer->buffer[4] : 0,
          transfer->actual_length > 5 ? transfer->buffer[5] : 0,
          transfer->actual_length > 6 ? transfer->buffer[6] : 0);

  /* AGC telemetry rides the `62 67 03` / `60 0f` packets already in the
   * table; the parse is a no-op unless EGIS0575_AGC=1. */
  agc_parse_response (self, pkt, transfer);

  if (self->current_index == self->pkt_array_len - 1)
    {
      if (self->pkt_array[self->current_index].response_length == 5356)
        {
          /* Frame-capturing array complete (POST_CAL or POST_INIT): the last
           * packet's 5356-byte response is a raw frame. save_img evaluates it
           * and either accepts it or recycles the claim for another poll. */
          fp_dbg ("Completed %s sequence, passing frame to save_img",
                  packet_array_name (self->pkt_array));
          self->current_index = 0;
          save_img (transfer, dev);
          return;
        }
      else if (self->pkt_array == EGIS0575_PRE_INIT_PACKETS)
        {
          /* Pre-init complete — switch to post-init for the frame capture
           * (calibration-skip path only). */
          fp_dbg ("Completed pre-init sequence, switching to post-init");
          self->has_pre_init_run = TRUE;
          self->pkt_array = EGIS0575_POST_INIT_PACKETS;
          self->pkt_array_len = EGIS0575_POST_INIT_PACKETS_LENGTH;
          self->current_index = 0;
        }
    }
  else if (self->pkt_array == EGIS0575_POST_INIT_PACKETS &&
           self->current_index == 1 &&
           transfer->actual_length >= 7 &&
           transfer->buffer[4] == 0x01 &&
           transfer->buffer[5] == 0x01 &&
           transfer->buffer[6] == 0x01)
    {
      /*
       * EH575 semantics (Animeshz capture analysis): SIGE 01 01 01 at
       * POST_INIT[1] (the 60 01 fc poll) means "pre initialization required" —
       * the sensor lost its armed state.  Rerun the full pre-init sequence
       * instead of continuing the post-init array.
       */
      fp_dbg ("Pre-initialization required; switching back to pre-init");
      self->has_pre_init_run = FALSE;
      self->pkt_array = EGIS0575_PRE_INIT_PACKETS;
      self->pkt_array_len = EGIS0575_PRE_INIT_PACKETS_LENGTH;
      self->current_index = 0;
    }
  else
    {
      self->current_index += 1;
    }

  fpi_ssm_jump_to_state (transfer->ssm, SM_REQ);
}

static void
recv_resp (FpiSsm *ssm, FpDevice *dev, int response_length)
{
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  fp_dbg ("Submitting bulk IN for %s[%d], expecting %d bytes",
          packet_array_name (self->pkt_array),
          self->current_index,
          response_length);

  fpi_usb_transfer_fill_bulk (transfer, EGIS0575_EPIN, response_length);

  transfer->ssm = ssm;
  transfer->short_is_error = TRUE;

  capture_transfer_submit (self, transfer, dev, resp_cb);
}

static void
req_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  gboolean first_preinit = self->pkt_array == EGIS0575_PRE_INIT_PACKETS &&
                           self->current_index == 0 &&
                           !self->has_pre_init_run;

  if (error)
    {
      if (!self->stop &&
          g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT))
        {
          if (first_preinit)
            {
              if (self->startup_timeout_retries < EGIS0575_STARTUP_TIMEOUT_RECOVERY_MAX)
                {
                  self->startup_timeout_retries++;
                  fp_warn ("Timeout sending first pre-init packet; recycling claim and retrying startup (%u/%u)",
                           self->startup_timeout_retries,
                           EGIS0575_STARTUP_TIMEOUT_RECOVERY_MAX);
                  restart_capture_cycle (self,
                                         transfer->ssm,
                                         dev,
                                         "startup timeout recovery",
                                         EGIS0575_STARTUP_TIMEOUT_RECOVERY_DELAY_MS);
                  g_error_free (error);
                  return;
                }

              /* Claim-recycle retries exhausted; the device is transport-wedged.
               * Fail cleanly — the reliable recovery is unplug/replug. */
              fp_warn ("EH575 not responding to init after %u claim recycles; sensor is transport-wedged — unplug and replug it, then retry",
                       EGIS0575_STARTUP_TIMEOUT_RECOVERY_MAX);
              fpi_ssm_mark_failed (transfer->ssm,
                                   fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                             "EH575 did not respond to init (transport-wedged); unplug and replug the sensor, then retry"));
              g_error_free (error);
              return;
            }

          timeout_recover_or_fail (self, transfer->ssm, dev);
          g_error_free (error);
          return;
        }

      fp_dbg ("Error occurred sending packet at index %d of %s array",
              self->current_index,
              packet_array_name (self->pkt_array));
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  if (first_preinit && self->startup_timeout_retries > 0)
    {
      fp_dbg ("Recovered startup after %u claim retr%s",
              self->startup_timeout_retries,
              self->startup_timeout_retries == 1 ? "y" : "ies");
      self->startup_timeout_retries = 0;
    }

  fpi_ssm_next_state (transfer->ssm);
}

static void
send_req (FpiSsm *ssm, FpDevice *dev, const Packet *pkt)
{
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  fp_dbg ("Submitting bulk OUT for %s[%d/%d]: %02x %02x %02x len=%d expect=%d",
          packet_array_name (self->pkt_array),
          self->current_index,
          self->pkt_array_len,
          pkt->sequence[4],
          pkt->sequence[5],
          pkt->sequence[6],
          pkt->length,
          pkt->response_length);

  fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPOUT, pkt->sequence, pkt->length, NULL);

  transfer->ssm = ssm;
  transfer->short_is_error = TRUE;

  capture_transfer_submit (self, transfer, dev, req_cb);
}

/*
 * ==================== Calibration helpers ====================
 */

static void
cal_packet_ssm_resp_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  const Packet *pkt = &self->cal_pkt_array[self->cal_pkt_index];

  if (self->stop)
    {
      g_clear_error (&error);
      /* Completing the child lets the parent's stop guard enter SM_DONE. */
      fpi_ssm_mark_completed (transfer->ssm);
      return;
    }
  if (error)
    {
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }
  if (!packet_response_is_valid (pkt, transfer->buffer, transfer->actual_length))
    {
      fpi_ssm_mark_failed (transfer->ssm, packet_response_error (pkt, transfer->actual_length));
      return;
    }

  self->cal_pkt_index++;
  fpi_ssm_next_state (transfer->ssm);
}

static void
cal_packet_ssm_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiUsbTransfer *transfer;
  const Packet *pkt;

  fpi_ssm_silence_debug (ssm);
  if (self->stop)
    {
      fpi_ssm_mark_completed (ssm);
      return;
    }

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case PACKET_SSM_REQ:
      pkt = &self->cal_pkt_array[self->cal_pkt_index];
      transfer = fpi_usb_transfer_new (dev);

      fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPOUT, pkt->sequence, pkt->length, NULL);

      transfer->ssm = ssm;
      transfer->short_is_error = TRUE;

      capture_transfer_submit (self, transfer, dev, fpi_ssm_usb_transfer_cb);
      break;

    case PACKET_SSM_RESP:
      transfer = fpi_usb_transfer_new (dev);

      fpi_usb_transfer_fill_bulk (transfer, EGIS0575_EPIN,
                                  self->cal_pkt_array[self->cal_pkt_index].response_length);

      transfer->ssm = ssm;
      transfer->short_is_error = TRUE;

      capture_transfer_submit (self, transfer, dev, cal_packet_ssm_resp_cb);
      break;

    case PACKET_SSM_LOOP:
      if (self->cal_pkt_index == self->cal_pkt_len)
        fpi_ssm_mark_completed (ssm);
      else
        fpi_ssm_jump_to_state (ssm, PACKET_SSM_REQ);
      break;

    default:
      g_assert_not_reached ();
    }
}

static void
start_cal_packet_array (FpDeviceEgis0575 *self,
                        FpiSsm           *ssm,
                        const Packet     *array,
                        int               len)
{
  self->cal_pkt_array = array;
  self->cal_pkt_len = len;
  self->cal_pkt_index = 0;

  fpi_ssm_start_subsm (ssm,
                       fpi_ssm_new_full (FP_DEVICE (self),
                                         cal_packet_ssm_run_state,
                                         PACKET_SSM_DONE,
                                         PACKET_SSM_DONE,
                                         "egis0575-cal-packets"));
}

/* Best-effort variant for the shutdown sequence: transfer errors are ignored
 * so a wedged sensor cannot fail an action that already completed. */
static void
shutdown_ignoring_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (!error && !self->shutdown_aborted && transfer->endpoint == EGIS0575_EPIN)
    {
      const Packet *pkt = &self->cal_pkt_array[self->cal_pkt_index];

      if (!packet_response_is_valid (pkt, transfer->buffer, transfer->actual_length))
        fp_dbg ("Ignoring invalid shutdown response to %02x (%" G_GSSIZE_FORMAT " bytes)",
                pkt->sequence[4], transfer->actual_length);
    }
  g_clear_error (&error);
  /* The completion wrapper has drained the outstanding URB. At a close
   * deadline finish the child now, rather than submitting cancelled packets
   * or freeing its parent while it is still live. */
  if (self->shutdown_aborted)
    fpi_ssm_mark_completed (transfer->ssm);
  else
    {
      if (transfer->endpoint == EGIS0575_EPIN)
        self->cal_pkt_index++;
      fpi_ssm_next_state (transfer->ssm);
    }
}

static void
shutdown_packet_ssm_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiUsbTransfer *transfer;
  const Packet *pkt;

  fpi_ssm_silence_debug (ssm);

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case PACKET_SSM_REQ:
      pkt = &self->cal_pkt_array[self->cal_pkt_index];
      transfer = fpi_usb_transfer_new (dev);
      fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPOUT, pkt->sequence, pkt->length, NULL);
      transfer->ssm = ssm;
      capture_transfer_submit (self, transfer, dev, shutdown_ignoring_cb);
      break;

    case PACKET_SSM_RESP:
      transfer = fpi_usb_transfer_new (dev);
      fpi_usb_transfer_fill_bulk (transfer, EGIS0575_EPIN,
                                  self->cal_pkt_array[self->cal_pkt_index].response_length);
      transfer->ssm = ssm;
      capture_transfer_submit (self, transfer, dev, shutdown_ignoring_cb);
      break;

    case PACKET_SSM_LOOP:
      if (self->cal_pkt_index == self->cal_pkt_len)
        fpi_ssm_mark_completed (ssm);
      else
        fpi_ssm_jump_to_state (ssm, PACKET_SSM_REQ);
      break;

    default:
      g_assert_not_reached ();
    }
}

/* Calibration-chain submit helpers. Known trade-off: unlike the capture
 * loop's req/resp callbacks (which route USB timeouts through
 * timeout_recover_or_fail), any error here — including a transient timeout —
 * fails the whole action. Accepted because the calibration chain runs once
 * at action start; the recovery is simply the user re-running the action. */
static void
cal_send (FpiSsm                *ssm,
          FpDevice              *dev,
          const unsigned char   *sequence,
          int                    length,
          FpiUsbTransferCallback callback)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

  fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPOUT, (unsigned char *) sequence, length, NULL);

  transfer->ssm = ssm;
  transfer->short_is_error = TRUE;

  capture_transfer_submit (self, transfer, dev, callback);
}

static void
cal_read (FpiSsm                *ssm,
          FpDevice              *dev,
          int                    length,
          FpiUsbTransferCallback callback)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

  fpi_usb_transfer_fill_bulk (transfer, EGIS0575_EPIN, length);

  transfer->ssm = ssm;
  transfer->short_is_error = TRUE;

  capture_transfer_submit (self, transfer, dev, callback);
}

static void
cal_block_read_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (self->stop)
    {
      if (error || !packet_response_is_valid (&EGIS0575_CAL_READ_REQ_PACKET,
                                              transfer->buffer, transfer->actual_length))
        calibration_clear_active (self);
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (!error && !packet_response_is_valid (&EGIS0575_CAL_READ_REQ_PACKET,
                                            transfer->buffer, transfer->actual_length))
    error = packet_response_error (&EGIS0575_CAL_READ_REQ_PACKET, transfer->actual_length);

  /* The transfer does not own this buffer. A near-complete partial read can
   * pass the tail heuristic, but must never replace the previous fallback. */
  if (error)
    calibration_clear_active (self);

  fpi_ssm_usb_transfer_cb (transfer, dev, user_data, error);
}

static void
cal_upload_ack_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (self->stop)
    {
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (error)
    {
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }
  if (!packet_response_is_valid (&EGIS0575_CAL_ENTER_PACKET,
                                 transfer->buffer, transfer->actual_length))
    {
      fpi_ssm_mark_failed (transfer->ssm,
                           packet_response_error (&EGIS0575_CAL_ENTER_PACKET, transfer->actual_length));
      return;
    }

  self->cal_state.upload_generation++;
  self->cal_state.uploaded_data_generation = self->cal_state.active.generation;
  self->last_full_init_time = g_get_monotonic_time ();
  fpi_ssm_next_state (transfer->ssm);
}

/* Status-poll responses: wait until resp[5] reaches the phase-specific value
 * (bounded by EGIS0575_CAL_POLL_MAX_ITERS so a wedged sensor fails cleanly). */
static void
cal_status_poll_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  /* Once the outstanding transfer has drained, a stop must not submit another
   * poll or delayed retry. Wind down through SM_DONE like save_img does. */
  if (self->stop)
    {
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (error)
    {
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }
  if (!ack_response_is_valid (transfer->buffer, transfer->actual_length, 7))
    {
      fpi_ssm_mark_failed (transfer->ssm,
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "Invalid EH575 calibration poll response"));
      return;
    }

  if (self->cal_poll_iters++ > EGIS0575_CAL_POLL_MAX_ITERS)
    {
      /* Same bounded patience as broken calibration reads: post-session
       * states can stall the phase polls entirely (observed 2026-09-15/16
       * after rapid session clusters); re-running the chain after a pause
       * recovers. An adopted block is retained across this retry, but every
       * restart still runs the register phases and reset polls. */
      if (self->cal_read_recoveries < EGIS0575_CAL_READ_MAX_RECOVERIES)
        {
          self->cal_read_recoveries++;
          self->cal_poll_iters = 0;
          fp_warn ("Calibration status poll did not converge; retrying chain (%u/%d)",
                   self->cal_read_recoveries, EGIS0575_CAL_READ_MAX_RECOVERIES);
          fpi_ssm_jump_to_state_delayed (transfer->ssm, SM_CAL_START,
                                         EGIS0575_CAL_REREAD_DELAY_MS);
          return;
        }
      fpi_ssm_mark_failed (transfer->ssm,
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "calibration status poll did not converge"));
      return;
    }

  switch (fpi_ssm_get_cur_state (transfer->ssm))
    {
    case SM_CAL_POLL_2_RESP:
      if (transfer->buffer[5] != 0x05)
        fpi_ssm_jump_to_state (transfer->ssm, SM_CAL_POLL_2_REQ);
      else
        fpi_ssm_next_state (transfer->ssm);
      break;

    case SM_CAL_POLL_4_RESP:
      if (transfer->buffer[5] != 0x00)
        fpi_ssm_jump_to_state (transfer->ssm, SM_CAL_POLL_4_REQ);
      else
        fpi_ssm_next_state (transfer->ssm);
      break;

    case SM_PRE_CAL_POLL_RESP:
    case SM_RESET_POLL_RESP:
      if (transfer->buffer[5] == 0x00)
        fpi_ssm_jump_to_state (transfer->ssm,
                               fpi_ssm_get_cur_state (transfer->ssm) == SM_PRE_CAL_POLL_RESP ?
                               SM_PRE_CAL_POLL_REQ : SM_RESET_POLL_REQ);
      else
        fpi_ssm_next_state (transfer->ssm);
      break;

    default:
      fpi_ssm_mark_failed (transfer->ssm,
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "calibration poll callback in wrong state"));
      break;
    }
}

/*
 * ==================== AGC (et5xx_fetch_dynamic_intensity port) ====================
 */

/* Telemetry parse, called from resp_cb for packets already in the capture
 * tables. The `62 67 03` block read returns 10 bytes: the 7-byte header
 * plus 3 measurement bytes (b0 = bright measure, b1 = inverted dark
 * measure, semantics per the DLL); the `60 0f 03` single read returns the
 * sensor's current intensity level in resp[5]. When a fresh level lands
 * after a fresh measurement, evaluate the rail condition (the DLL's own
 * branch structure) and arm the adjustment for SM_INIT. Byte 5 of the
 * detect-mode `71` block (shutdown tail) tracks the measurement, replacing
 * the compiled-in 0xb9 the way the Windows loop feeds its context value. */
static void
agc_reset_state (FpDeviceEgis0575 *self)
{
  self->agc_b0 = self->agc_b1 = self->agc_level = 0;
  self->agc_meas_fresh = self->agc_level_valid = self->agc_pending = FALSE;
  self->agc_mode = AGC_RAISE;
  memset (self->agc_write_seq, 0, sizeof (self->agc_write_seq));
  for (guint i = 0; i < EGIS0575_SHUTDOWN_PACKETS_LENGTH; i++)
    {
      self->shutdown_packets[i] = EGIS0575_SHUTDOWN_PACKETS[i];
      self->shutdown_packets[i].sequence = self->shutdown_seqs[i];
      memcpy (self->shutdown_seqs[i], EGIS0575_SHUTDOWN_PACKETS[i].sequence,
              EGIS0575_SHUTDOWN_PACKETS[i].length);
    }
}

static void
agc_parse_response (FpDeviceEgis0575 *self, const Packet *pkt, FpiUsbTransfer *transfer)
{
  if (!self->agc_enabled || pkt->length < 6)
    return;

  if (pkt->sequence[4] == 0x62 && pkt->sequence[5] == 0x67 &&
      pkt->length >= 7 && pkt->sequence[6] == 0x03)
    {
      /* Start a new snapshot: never decide using the previous cycle's level,
       * including after a short measurement or a recycled claim. */
      self->agc_pending = self->agc_meas_fresh = self->agc_level_valid = FALSE;
      if (!packet_response_is_valid (pkt, transfer->buffer, transfer->actual_length))
        return;
      self->agc_b0 = transfer->buffer[7];
      self->agc_b1 = transfer->buffer[8];
      self->agc_meas_fresh = TRUE;
      return;
    }
  if (pkt->sequence[4] != 0x60 || pkt->sequence[5] != 0x0f || !self->agc_meas_fresh)
    return;

  self->agc_meas_fresh = FALSE;   /* exactly one level read per measurement */
  if (!packet_response_is_valid (pkt, transfer->buffer, transfer->actual_length) ||
      transfer->buffer[5] > 0x40)
    return;
  self->agc_level = transfer->buffer[5];
  self->agc_level_valid = TRUE;

  fp_dbg ("AGC: b0=%02x b1=%02x level=%02x", self->agc_b0, self->agc_b1,
          self->agc_level);
  /* The 71-block provenance is unresolved; retain the separate opt-in, and
   * patch only after receiving a coherent measurement/readback pair. */
  if (self->agc_patch_71)
    self->shutdown_packets[EGIS0575_SHUTDOWN_PACKETS_LENGTH - 1].sequence[8] = self->agc_b0;

  /* Rail conditions only — the DLL adjusts nothing while the reading sits
   * mid-range, which keeps the common-case cost of this port at zero. */
  if (self->agc_b0 == 0 && self->agc_b1 == 0xff)
    self->agc_mode = AGC_DECR_ROW;
  else if (self->agc_b1 == 0xff)
    self->agc_mode = AGC_LOWER;
  else if (self->agc_b0 == 0)
    self->agc_mode = AGC_RAISE;
  else
    return;

  fp_dbg ("AGC: rail condition (mode %d); adjustment queued", self->agc_mode);
  self->agc_pending = TRUE;
}

static const guint8 agc_row_read_seq[7] = {0x45, 0x47, 0x49, 0x53, 0x60, 0x12, 0x00};

/* Send-side counterpart of the read callbacks' degrade rule: a failed AGC
 * transfer skips the adjustment and returns to the capture loop instead of
 * failing the action — the feature is auxiliary. */
static void
agc_send_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (self->stop)
    {
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (error)
    {
      fp_dbg ("AGC: transfer failed (%s); skipping adjustment", error->message);
      g_error_free (error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
      return;
    }
  fpi_ssm_next_state (transfer->ssm);
}

/* Response to the `60 12` table-row read: run the walk (scaled measurement
 * vs the 16-level table, row selected by register 0x12) and either queue
 * the `61` write or fall straight back to the capture loop. AGC failures
 * degrade to "skip this adjustment" instead of failing the action — the
 * feature is auxiliary and the main loop's own recovery paths own wedge
 * handling. */
static void
agc_12_read_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint8 seq[7] = {0x45, 0x47, 0x49, 0x53, 0x61, 0, 0};
  guint k, level;
  guint32 x;

  if (self->stop)
    {
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (error)
    {
      fp_dbg ("AGC: row read failed (%s); continuing without adjustment", error->message);
      g_error_free (error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
      return;
    }

  if (!ack_response_is_valid (transfer->buffer, transfer->actual_length, 7))
    {
      fp_dbg ("AGC: invalid row response; skipping adjustment");
      fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
      return;
    }

  if (!self->agc_level_valid)
    {
      /* No 60 0f readback seen yet (or a stale pending): nothing to walk. */
      fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
      return;
    }

  k = transfer->buffer[5];
  if (k >= G_N_ELEMENTS (agc_intensity_table))
    k = G_N_ELEMENTS (agc_intensity_table) - 1;
  level = self->agc_level;

  switch (self->agc_mode)
    {
    case AGC_DECR_ROW:
      if (k <= 1)
        {
          fp_dbg ("AGC: row register already at 1; nothing to do");
          fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
          return;
        }
      seq[5] = 0x12;
      seq[6] = (guint8) (k - 1);
      break;

    case AGC_LOWER:
      x = (guint32) self->agc_b0 << 10;
      while (level > 0 && x >= agc_intensity_table[k])
        {
          x -= agc_intensity_table[k];
          level--;
        }
      if (level == self->agc_level)
        {
          fp_dbg ("AGC: lower walk converged without a level change");
          fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
          return;
        }
      seq[5] = 0x0f;
      seq[6] = (guint8) level;
      break;

    case AGC_RAISE:
    default:
      x = (guint32) (0xff - self->agc_b1) << 10;
      while (level < 0x40 && x >= agc_intensity_table[k])
        {
          x -= agc_intensity_table[k];
          level++;
        }
      if (level == self->agc_level)
        {
          fp_dbg ("AGC: raise walk converged without a level change");
          fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
          return;
        }
      seq[5] = 0x0f;
      seq[6] = (guint8) level;
      break;
    }

  memcpy (self->agc_write_seq, seq, sizeof (seq));
  self->agc_level = (guint8) level;
  fp_info ("AGC: writing 61 %02x %02x (mode %d, row %u)", seq[5], seq[6],
           self->agc_mode, k);
  fpi_ssm_next_state (transfer->ssm);   /* -> SM_AGC_WRITE */
}

static void
agc_ack_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (self->stop)
    {
      g_clear_error (&error);
      fpi_ssm_jump_to_state (transfer->ssm, SM_DONE);
      return;
    }
  if (error)
    {
      fp_dbg ("AGC: adjustment ack failed (%s); continuing", error->message);
      g_error_free (error);
    }
  else if (!ack_response_is_valid (transfer->buffer, transfer->actual_length, 7))
    fp_dbg ("AGC: invalid adjustment ack; continuing without adjustment");
  fpi_ssm_jump_to_state (transfer->ssm, SM_INIT);
}

/*
 * ==================== SSM loopback ====================
 */

static void
ssm_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  /* Delayed retries land here without a transfer to cancel. Stop at this
   * safe boundary, never by force-freeing an SSM with an active child or a
   * pending delayed transition. */
  if (self->stop && fpi_ssm_get_cur_state (ssm) < SM_DONE)
    {
      fpi_ssm_jump_to_state (ssm, SM_DONE);
      return;
    }

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case SM_CAL_START:
      agc_reset_state (self);
      if (self->stop)
        {
          fpi_ssm_jump_to_state (ssm, SM_DONE);
          break;
        }
      /* A full restart needs a fresh idle baseline even when calibration
       * upload is disabled. Keep the touch prompt off until warmup ends. */
      press_samples_clear (self);
      self->capture_armed = FALSE;
      report_finger_status (self, FALSE, "calibration");
      clear_background (self);
      self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
      if (self->cal_skip)
        {
          fp_dbg ("Calibration skipped (EGIS0575_SKIP_CALIBRATION=1)");
          /* Anchor the idle-reinit watchdog at open time: last_full_init_time
           * is otherwise only written by the full-calibration path
           * (SM_CAL_ACK), so in skip mode it stays 0 and the first valid
           * empty frame after >10 min of host uptime would fire one spurious
           * preventive re-init. */
          self->last_full_init_time = g_get_monotonic_time ();
          self->has_pre_init_run = FALSE;
          fpi_ssm_jump_to_state (ssm, SM_INIT);
        }
      else
        {
          /* Cached upload-only re-arm can leave subsequent actions blank.
           * Keep a validated copy only as fallback, then run the full chain.
           * An adopted block survives a poll retry until its frame self-check. */
          if (!self->cal_recovery_adopted)
            stash_calibration (self);
          fp_dbg ("Running full calibration chain%s",
                  self->cal_recovery_adopted ? " with adopted block" : " with fresh read");
          self->cal_poll_iters = 0;
          fpi_ssm_next_state (ssm);
        }
      break;

    case SM_PRE_CAL_RESET:
      start_cal_packet_array (self, ssm,
                              EGIS0575_PRE_RESET_PACKETS,
                              EGIS0575_PRE_RESET_PACKETS_LENGTH);
      break;

    case SM_PRE_CAL_POLL_REQ:
      cal_send (ssm, dev, EGIS0575_RESET_POLL_PACKET.sequence, EGIS0575_RESET_POLL_PACKET.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_PRE_CAL_POLL_RESP:
      cal_read (ssm, dev, 7, cal_status_poll_cb);
      break;

    case SM_CAL_PHASE_1:
      start_cal_packet_array (self, ssm,
                              EGIS0575_CAL_PHASE_1_PACKETS,
                              EGIS0575_CAL_PHASE_1_PACKETS_LENGTH);
      break;

    case SM_CAL_POLL_2_REQ:
      cal_send (ssm, dev, EGIS0575_CAL_POLL_2.sequence, EGIS0575_CAL_POLL_2.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_CAL_POLL_2_RESP:
      cal_read (ssm, dev, 7, cal_status_poll_cb);
      break;

    case SM_CAL_PHASE_3:
      start_cal_packet_array (self, ssm,
                              EGIS0575_CAL_PHASE_3_PACKETS,
                              EGIS0575_CAL_PHASE_3_PACKETS_LENGTH);
      break;

    case SM_CAL_POLL_4_REQ:
      cal_send (ssm, dev, EGIS0575_CAL_POLL_4.sequence, EGIS0575_CAL_POLL_4.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_CAL_POLL_4_RESP:
      cal_read (ssm, dev, 7, cal_status_poll_cb);
      break;

    case SM_CAL_PHASE_5:
      start_cal_packet_array (self, ssm,
                              EGIS0575_CAL_PHASE_5_PACKETS,
                              EGIS0575_CAL_PHASE_5_PACKETS_LENGTH);
      break;

    case SM_CAL_READ_REQ:
      /* Adopted-calibration recovery: the register phases have run and the
       * fallback block is already in place, so skip the sensor read (it would
       * return the invalidated all-zero block and overwrite the good copy)
       * and continue with the 97 reset + upload half of the chain. */
      if (self->cal_recovery_adopted)
        {
          fpi_ssm_jump_to_state (ssm, SM_PRE_RESET);
          break;
        }
      cal_send (ssm, dev, EGIS0575_CAL_READ_REQ_PACKET.sequence, EGIS0575_CAL_READ_REQ_PACKET.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_CAL_READ_RESP:
      {
        FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

        calibration_clear_active (self);
        self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
        self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
        fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPIN, self->calibration,
                                         EGIS0575_IMGSIZE, NULL);

        transfer->ssm = ssm;
        transfer->short_is_error = TRUE;

        capture_transfer_submit (self, transfer, dev, cal_block_read_cb);
      }
      break;

    case SM_CAL_CHECK:
      {
        /* A broken read leaves a long run of identical trailing bytes (topni1
         * measured 0x3f); discard the block and fail the action cleanly. */
        unsigned char last_byte = self->calibration[EGIS0575_IMGSIZE - 1];
        gboolean broken = calibration_block_is_broken (self->calibration);

        /* Head/tail fingerprint of every read: a stale idle frame misread as
         * the calibration block (FIFO residue) has a frame-like head, a
         * firmware-side invalid block does not — the bytes tell them apart. */
        fp_dbg ("Calibration block: head %02x %02x %02x %02x %02x %02x, tail %02x %02x %02x %02x%s",
                self->calibration[0], self->calibration[1], self->calibration[2],
                self->calibration[3], self->calibration[4], self->calibration[5],
                self->calibration[EGIS0575_IMGSIZE - 4], self->calibration[EGIS0575_IMGSIZE - 3],
                self->calibration[EGIS0575_IMGSIZE - 2], last_byte,
                broken ? " (broken)" : "");

        if (broken)
          {
            fp_warn ("Calibration block broken (tail run of 0x%02x; head %02x %02x %02x %02x %02x %02x)",
                     last_byte,
                     self->calibration[0], self->calibration[1], self->calibration[2],
                     self->calibration[3], self->calibration[4], self->calibration[5]);
            calibration_clear_active (self);

            /* Same stop rule as cal_status_poll_cb: never arm delayed
             * re-reads while winding down. */
            if (self->stop)
              {
                fpi_ssm_jump_to_state (ssm, SM_DONE);
                return;
              }

            self->cal_read_recoveries++;

            /* Attempt 1: an immediate re-read absorbs transient corruption. */
            if (self->cal_read_recoveries == 1)
              {
                fp_warn ("Recovering: immediate re-read (1/%d)",
                         EGIS0575_CAL_READ_MAX_RECOVERIES);
                fpi_ssm_jump_to_state_delayed (ssm, SM_CAL_START,
                                               EGIS0575_STARTUP_TIMEOUT_RECOVERY_DELAY_MS);
                return;
              }

            /* Attempt 2: adopt the verify template's embedded VDM block
             * (current v3 prints), a VDM-only fallback carried through
             * fprintd's print storage. Runs the full open chain with
             * the sensor-side read replaced by the embedded copy (the
             * register phases and the 97 reset are required: the bare
             * claim-recycle re-arm path uploads onto a healthy sensor, which
             * this one is not — observed 2026-09-15: POST_RESET+upload alone
             * produced all-0xFF frames). The first captured frame is checked
             * for structure (save_img) so a failed adoption falls back to
             * the patient re-reads below instead of hanging the action. */
            if (self->cal_read_recoveries == 2 &&
                (self->embedded_cal || self->last_session_cal))
              {
                const guint8 *fallback = self->embedded_cal ? self->embedded_cal : self->last_session_cal;

                fp_warn ("Recovering: uploading the %s calibration block",
                         self->embedded_cal ? "template-embedded" : "previous-session");
                self->calibration = g_memdup2 (fallback, EGIS0575_IMGSIZE);
                if (self->embedded_cal)
                  {
                    self->cal_state.active.source = EGIS0575_CAL_SOURCE_TEMPLATE;
                    self->cal_state.active.generation = ++self->cal_state.data_generation;
                  }
                else
                  {
                    self->cal_state.active = self->cal_state.last_good;
                    self->cal_state.active.source = EGIS0575_CAL_SOURCE_PREVIOUS_SESSION;
                    if (!self->cal_state.active.generation)
                      self->cal_state.active.generation = ++self->cal_state.data_generation;
                  }
                self->cal_recovery_adopted = TRUE;
                self->cal_poll_iters = 0;
                fpi_ssm_jump_to_state (ssm, SM_PRE_CAL_RESET);
                return;
              }

            /* Further attempts: the firmware rebuild takes seconds; keep
             * re-reading at 1 Hz until the block is back (bounded). */
            if (self->cal_read_recoveries <= EGIS0575_CAL_READ_MAX_RECOVERIES)
              {
                fp_warn ("Recovering: waiting for firmware self-calibration, re-read (%u/%d)",
                         self->cal_read_recoveries, EGIS0575_CAL_READ_MAX_RECOVERIES);
                fpi_ssm_jump_to_state_delayed (ssm, SM_CAL_START,
                                               EGIS0575_CAL_REREAD_DELAY_MS);
                return;
              }

            fp_warn ("Calibration read still broken after %d recoveries; retry later",
                     EGIS0575_CAL_READ_MAX_RECOVERIES);
            fpi_ssm_mark_failed (ssm,
                                 fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                           "broken calibration block, retry later"));
            return;
          }

        self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
        calibration_mark_vdm_valid (self);
        fp_dbg ("Calibration block read OK");
        fpi_ssm_next_state (ssm);
      }
      break;

    case SM_PRE_RESET:
      start_cal_packet_array (self, ssm,
                              EGIS0575_PRE_RESET_PACKETS,
                              EGIS0575_PRE_RESET_PACKETS_LENGTH);
      break;

    case SM_RESET_POLL_REQ:
      cal_send (ssm, dev, EGIS0575_RESET_POLL_PACKET.sequence, EGIS0575_RESET_POLL_PACKET.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_RESET_POLL_RESP:
      cal_read (ssm, dev, 7, cal_status_poll_cb);
      break;

    case SM_POST_RESET:
      start_cal_packet_array (self, ssm,
                              EGIS0575_POST_RESET_PACKETS,
                              EGIS0575_POST_RESET_PACKETS_LENGTH);
      break;

    case SM_CAL_ENTER_REQ:
      self->cal_state.uploaded_data_generation = 0;
      cal_send (ssm, dev, EGIS0575_CAL_ENTER_PACKET.sequence, EGIS0575_CAL_ENTER_PACKET.length,
                fpi_ssm_usb_transfer_cb);
      break;

    case SM_CAL_WRITE:
      {
        FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

        fpi_usb_transfer_fill_bulk_full (transfer, EGIS0575_EPOUT, self->calibration,
                                         EGIS0575_IMGSIZE, NULL);

        transfer->ssm = ssm;
        transfer->short_is_error = TRUE;

        capture_transfer_submit (self, transfer, dev, fpi_ssm_usb_transfer_cb);
      }
      break;

    case SM_CAL_ACK:
      cal_read (ssm, dev, 7, cal_upload_ack_cb);
      break;

    case SM_INIT:
      /* A previous action may have succeeded on the claim's final frame. */
      if (claim_needs_recycle (self))
        {
          restart_capture_cycle (self, ssm, dev, "capture-start frame budget", 0);
          break;
        }
      /* A rail condition was seen in the previous cycle's telemetry: run
       * the adjustment before arming the next capture cycle. The pending
       * flag is consumed here so the AGC chain always falls back to
       * SM_INIT exactly once. */
      if (self->agc_enabled && self->agc_pending)
        {
          self->agc_pending = FALSE;
          fp_dbg ("Running AGC adjustment before next capture cycle");
          fpi_ssm_next_state (ssm);   /* -> SM_AGC_REQ */
          break;
        }
      /* No incomplete telemetry snapshot may cross a capture-table boundary. */
      self->agc_meas_fresh = self->agc_level_valid = FALSE;
      fp_dbg ("Starting capture");
      if (!self->cal_skip)
        {
          /* Calibration path: poll with the post-calibration table directly.
           * Its trailing 64 14 ec frame read feeds save_img (first pass is a
           * warm-up frame for the background baseline). */
          self->pkt_array = EGIS0575_POST_CALIBRATION_PACKETS;
          self->pkt_array_len = EGIS0575_POST_CALIBRATION_PACKETS_LENGTH;
          self->has_pre_init_run = TRUE;
        }
      else if (self->has_pre_init_run)
        {
          self->pkt_array = EGIS0575_POST_INIT_PACKETS;
          self->pkt_array_len = EGIS0575_POST_INIT_PACKETS_LENGTH;
        }
      else
        {
          self->pkt_array = EGIS0575_PRE_INIT_PACKETS;
          self->pkt_array_len = EGIS0575_PRE_INIT_PACKETS_LENGTH;
        }
      self->current_index = 0;

      fp_dbg ("Initial packet array: %s (claim_frames=%u/%u, active_width=%u, stage2: grain<%u.%03u%% minutiae=%u..%u ridge>%u)",
              packet_array_name (self->pkt_array),
              self->frame_reads_this_claim,
              EGIS0575_MAX_FRAMES_PER_CLAIM,
              self->active_width,
              EGIS0575_STAGE2_GRAIN_PCT_X1000 / 1000,
              EGIS0575_STAGE2_GRAIN_PCT_X1000 % 1000,
              EGIS0575_STAGE2_MIN_MINUTIAE,
              EGIS0575_STAGE2_MAX_MINUTIAE,
              EGIS0575_STAGE2_MIN_RIDGE_PIXELS);
      if (!self->has_pre_init_run && self->pkt_array == EGIS0575_PRE_INIT_PACKETS && self->current_index == 0)
        {
          fp_dbg ("Applying %u ms startup settle delay before first pre-init packet",
                  EGIS0575_STARTUP_SETTLE_DELAY_MS);
          fpi_ssm_jump_to_state_delayed (ssm, SM_START, EGIS0575_STARTUP_SETTLE_DELAY_MS);
        }
      else
        {
          /* Jump explicitly: SM_AGC_* sits between SM_INIT and SM_START,
           * so next_state would fall into the AGC chain. */
          fpi_ssm_jump_to_state (ssm, SM_START);
        }
      break;

    case SM_AGC_REQ:
      cal_send (ssm, dev, agc_row_read_seq, 7, agc_send_cb);
      break;

    case SM_AGC_RESP:
      cal_read (ssm, dev, 7, agc_12_read_cb);
      break;

    case SM_AGC_WRITE:
      cal_send (ssm, dev, self->agc_write_seq, 7, agc_send_cb);
      break;

    case SM_AGC_ACK:
      cal_read (ssm, dev, 7, agc_ack_cb);
      break;

    case SM_START:
      if (self->stop)
        {
          /* Route through SM_DONE like every other stop path: completing
           * here directly would skip the capture-burst shutdown and leave
           * the sensor in continuous-capture mode (EGIS0575_SHUTDOWN_PACKETS). */
          fp_dbg ("Stopping; winding down through capture-burst shutdown");
          fpi_ssm_jump_to_state (ssm, SM_DONE);
        }
      else
        {
          fpi_ssm_next_state (ssm);
        }
      break;

    case SM_REQ:
      fp_dbg ("SSM_REQ using %s[%d/%d]",
              packet_array_name (self->pkt_array),
              self->current_index,
              self->pkt_array_len);

      send_req (ssm, dev, &self->pkt_array[self->current_index]);
      break;

    case SM_RESP:
      fp_dbg ("SSM_RESP waiting on %s[%d/%d]",
              packet_array_name (self->pkt_array),
              self->current_index,
              self->pkt_array_len);
      recv_resp (ssm, dev, self->pkt_array[self->current_index].response_length);
      break;

    case SM_DONE:
      self->shutdown_started = TRUE;
      if (self->shutdown_aborted)
        {
          fpi_ssm_jump_to_state (ssm, SM_SHUTDOWN);
          break;
        }
      fp_dbg ("Capture loop stopping; shutting sensor down");
      /* Mutable per-device copy: with the AGC enabled its last packet's
       * intensity byte carries the measured value instead of the static
       * 0xb9 (agc_parse_response keeps it fresh). */
      self->cal_pkt_array = self->shutdown_packets;
      self->cal_pkt_len = EGIS0575_SHUTDOWN_PACKETS_LENGTH;
      self->cal_pkt_index = 0;
      fpi_ssm_start_subsm (ssm,
                           fpi_ssm_new_full (FP_DEVICE (dev),
                                             shutdown_packet_ssm_run_state,
                                             PACKET_SSM_DONE,
                                             PACKET_SSM_DONE,
                                             "egis0575-shutdown"));
      break;

    case SM_SHUTDOWN:
      /* shutdown subsm completed (best-effort); finish the loop */
      fpi_ssm_jump_to_state (ssm, SM_FINISH);
      break;

    case SM_FINISH:
      fpi_ssm_mark_completed (ssm);
      break;

    default:
      g_assert_not_reached ();
    }
}

static void
loop_complete (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiDeviceAction action = fpi_device_get_current_action (dev);
  gboolean owns_action = self->capture_action != FPI_DEVICE_ACTION_NONE &&
                         action == self->capture_action &&
                         self->capture_action_cancellable == fpi_device_get_cancellable (dev);
  g_autoptr(GError) cancelled = NULL;

  g_assert (!self->transfer_in_flight);
  if (owns_action && self->capture_action_cancellable)
    g_cancellable_set_error_if_cancelled (self->capture_action_cancellable, &cancelled);

  press_samples_clear (self);
  self->running = FALSE;
  self->capture_ssm = NULL;
  self->capture_action = FPI_DEVICE_ACTION_NONE;
  self->cancel_watchdog_armed = FALSE;
  g_clear_pointer (&self->cancel_watchdog_source, g_source_destroy);
  g_clear_object (&self->capture_action_cancellable);
  g_clear_object (&self->shutdown_cancellable);

  /* A completed action may already have been followed by CLOSE or a new
   * capture action. This old loop owns neither of them, even if its old
   * token is cancelled or its shutdown reported an error. Deferred close's
   * poll is the sole owner of interface release and close completion. */
  if (!owns_action)
    {
      /* Wake the existing waiter on its own context. Its callback still
       * checks cancellation and owns starting the next action or closing. */
      if (self->close_poll_source)
        g_source_set_ready_time (self->close_poll_source, 0);
      else if (self->action_start_source)
        g_source_set_ready_time (self->action_start_source, 0);

      if (error)
        fp_dbg ("Ignoring old capture loop error after action completion: %s", error->message);
      g_clear_error (&error);
      return;
    }
  if (cancelled)
    {
      g_clear_error (&error);
      fpi_device_action_error (dev, g_steal_pointer (&cancelled));
    }
  else if (error)
    fpi_device_action_error (dev, error);
  else
    fp_dbg ("Capture loop completed cleanly");
}

/*
 * ==================== Top-level command callback & meta-data ====================
 */

static void
reset_action_state (FpDeviceEgis0575 *self)
{
  stash_calibration (self);
  press_samples_clear (self);
  self->early_evaluated = FALSE;
  self->stop = FALSE;
  self->finger_reported = FALSE;
  self->capture_armed = FALSE;
  self->waiting_for_lift = FALSE;
  self->waiting_for_lift_since = 0;
  /* frame_counter/pgm_debug_counter deliberately persist across actions:
   * the debug-dump caps (EGIS0575_DEBUG_MAX_FILES) bound the whole process,
   * not one action — a resident fprintd must not accumulate N × cap
   * biometric dumps. File numbering also stays unique per process. */
  self->pgm_debug_last_capture_time = 0;
  /* The read budget belongs to the USB claim, not to an action. */
  self->turn_open = FALSE;
  self->has_pre_init_run = FALSE;
  self->enroll_sim_rejects = 0;
  self->engine_enroll_rejects = 0;
  self->engine_enroll_attempts = 0;
  self->engine_enroll_pooled = 0;
  memset (self->enroll_candidate_counts, 0, sizeof (self->enroll_candidate_counts));
  self->quality_stage2_ok = FALSE;
  self->quality_stage2_evaluated = FALSE;
  self->quality_native_class = EGIS0575_Q_ERROR_ARGUMENT;
  self->quality_grain_pct_x1000 = 0;
  self->quality_ridge_pixels = 0;
  self->quality_minutiae = 0;
  self->quality_stretch_p5 = 0;
  self->quality_stretch_p99 = 0;
  self->startup_timeout_retries = 0;
  self->timeout_recoveries = 0;
  self->transfer_in_flight = FALSE;
  self->cal_poll_iters = 0;
  self->cal_read_recoveries = 0;
  self->cal_recovery_adopted = FALSE;
  agc_reset_state (self);
  self->weak_press_events = 0;
  self->weak_press_window_start = 0;
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  clear_background (self);

  /* Cancel does not touch verify state while the old capture SSM winds down.
   * Preserve a gallery prepared by the current VERIFY action, but discard any
   * stale engine state before ENROLL or CAPTURE can consume it. */
  if (self->verify_probes)
    g_ptr_array_set_size (self->verify_probes, 0);
  if (fpi_device_get_current_action (FP_DEVICE (self)) != FPI_DEVICE_ACTION_VERIFY)
    engine_state_clear (self);
}

static void start_capture_action_cb (FpDevice *dev, gpointer user_data);

static void
start_capture_action (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiSsm *ssm;

  if (self->running)
    {
      /* The previous action's capture loop is still running its SM_DONE
       * shutdown chain (actions complete while it drains). Two live loops
       * would share cal_pkt_array/transfer_in_flight/capture_ssm and
       * corrupt each other, so wait for the old loop to wind down — but
       * only up to EGIS0575_ACTION_START_WAIT_MAX_MS; a loop that never
       * drains must surface as an error, not an unbounded wait. */
      if (self->action_start_wait_since == 0)
        self->action_start_wait_since = g_get_monotonic_time ();

      if (g_get_monotonic_time () - self->action_start_wait_since >
          (gint64) EGIS0575_ACTION_START_WAIT_MAX_MS * 1000)
        {
          fp_warn ("Previous capture loop still draining after %d ms; failing action",
                   EGIS0575_ACTION_START_WAIT_MAX_MS);
          self->action_start_wait_since = 0;
          g_clear_object (&self->action_start_cancellable);
          fpi_device_action_error (dev,
                                   fpi_device_error_new_msg (FP_DEVICE_ERROR_BUSY,
                                                             "previous capture loop did not wind down"));
          return;
        }

      if (!self->action_start_cancellable)
        self->action_start_cancellable = g_object_ref (fpi_device_get_cancellable (dev));
      if (!self->action_start_source)
        self->action_start_source = fpi_device_add_timeout (dev, 50, start_capture_action_cb, NULL, NULL);
      return;
    }

  self->action_start_wait_since = 0;
  g_clear_object (&self->action_start_cancellable);

  ssm = fpi_ssm_new_full (dev, ssm_run_state, SM_STATES_NUM, SM_DONE,
                          "egis0575-capture");
  /* An action can return while shutdown drains. Keep the device and its
   * buffers alive until the SSM itself has been freed. */
  fpi_ssm_set_data (ssm, g_object_ref (dev), g_object_unref);
  reset_action_state (self);
  self->capture_action = fpi_device_get_current_action (dev);
  self->capture_action_cancellable = g_object_ref (fpi_device_get_cancellable (dev));
  self->shutdown_cancellable = g_cancellable_new ();
  self->shutdown_started = self->shutdown_aborted = FALSE;
  self->last_finger_activity_ms = g_get_monotonic_time () / 1000;
  self->capture_ssm = ssm;
  self->running = TRUE;
  fpi_ssm_start (ssm, loop_complete);
}

static void
start_capture_action_cb (FpDevice *dev, gpointer user_data)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiDeviceAction action = fpi_device_get_current_action (dev);

  self->action_start_source = NULL;
  /* Action kind alone is insufficient: another VERIFY may already be live. */
  if ((action != FPI_DEVICE_ACTION_ENROLL &&
       action != FPI_DEVICE_ACTION_VERIFY &&
       action != FPI_DEVICE_ACTION_CAPTURE) ||
      self->action_start_cancellable != fpi_device_get_cancellable (dev))
    {
      self->action_start_wait_since = 0;
      g_clear_object (&self->action_start_cancellable);
      return;
    }
  if (g_cancellable_is_cancelled (self->action_start_cancellable))
    {
      self->action_start_wait_since = 0;
      g_clear_object (&self->action_start_cancellable);
      fpi_device_action_error (dev, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                        "EH575 action cancelled while waiting for shutdown"));
      return;
    }

  start_capture_action (dev);
}

static void
dev_cancel (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  fp_dbg ("Cancel requested (running=%d stop=%d)", self->running, self->stop);
  self->stop = TRUE;
  press_samples_clear (self);
  if (self->action_start_cancellable &&
      self->action_start_cancellable == fpi_device_get_cancellable (dev))
    {
      g_clear_pointer (&self->action_start_source, g_source_destroy);
      g_clear_object (&self->action_start_cancellable);
      self->action_start_wait_since = 0;
      fpi_device_action_error (dev, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                        "EH575 action cancelled while waiting for shutdown"));
    }
  if (self->capture_action_cancellable)
    g_cancellable_cancel (self->capture_action_cancellable);
  if (self->running && !self->cancel_watchdog_armed)
    {
      self->cancel_watchdog_armed = TRUE;
      self->cancel_watchdog_source =
        fpi_device_add_timeout (dev, EGIS0575_CANCEL_WATCHDOG_MS, cancel_watchdog_cb, NULL, NULL);
    }
}

/* Keep cancellation armed until the loop drains. A no-transfer instant may
 * still have a delayed transition or active child, so force-failing the parent
 * is not safe either. Transfer cancellation plus the state-boundary stop guard
 * owns progress; shutdown retains its independent, best-effort deadline. */
static void
cancel_watchdog_cb (FpDevice *dev, gpointer user_data)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  /* The firing timeout is one-shot and gets destroyed on return; drop our
   * reference so loop_complete never destroys a stale source. */
  self->cancel_watchdog_source = NULL;

  if (!self->cancel_watchdog_armed)
    return;

  if (self->running && self->capture_ssm)
    {
      self->stop = TRUE;
      if (self->capture_action_cancellable)
        g_cancellable_cancel (self->capture_action_cancellable);
      fp_dbg ("Cancel watchdog: awaiting capture/shutdown drain (in_flight=%d)",
              self->transfer_in_flight);
      self->cancel_watchdog_source =
        fpi_device_add_timeout (dev, EGIS0575_CANCEL_WATCHDOG_MS, cancel_watchdog_cb, NULL, NULL);
      return;
    }
  self->cancel_watchdog_armed = FALSE;
}

static void
open_settle_cb (FpDevice *dev, gpointer user_data)
{
  fpi_device_open_complete (dev, NULL);
}

static void
dev_open (FpDevice *dev)
{
  GError *error = NULL;
  GUsbDevice *usb_dev = fpi_device_get_usb_device (dev);

  fp_dbg ("Opening EH575 device (active_width=%u)", FPI_DEVICE_EGIS0575 (dev)->active_width);
  fp_dbg ("Claiming interface %d", EGIS0575_INTERFACE);
  if (!g_usb_device_claim_interface (usb_dev,
                                     EGIS0575_INTERFACE,
                                     0,
                                     &error))
    {
      fpi_device_open_complete (dev, error);
      return;
    }

  FPI_DEVICE_EGIS0575 (dev)->frame_reads_this_claim = 0;
  FPI_DEVICE_EGIS0575 (dev)->cal_state.uploaded_data_generation = 0;

  /* Keep open lightweight; startup hardening happens via a short settle delay
   * before the first pre-init packet and claim-recycle on timeout. The settle
   * is asynchronous so the device thread's main context stays responsive. */
  fp_dbg ("Settling %u ms after claim before first action", EGIS0575_STARTUP_SETTLE_DELAY_MS);
  fpi_device_add_timeout (dev, EGIS0575_STARTUP_SETTLE_DELAY_MS, open_settle_cb, NULL, NULL);
}

static void
dev_close (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  g_assert (!self->close_pending);
  self->close_pending = TRUE;
  self->stop = TRUE;
  self->close_poll_retries = 0;
  g_clear_pointer (&self->action_start_source, g_source_destroy);
  g_clear_object (&self->action_start_cancellable);
  self->action_start_wait_since = 0;
  if (self->capture_action_cancellable)
    g_cancellable_cancel (self->capture_action_cancellable);

  if (self->running || self->capture_ssm || self->transfer_in_flight)
    {
      fp_dbg ("Close while capture loop running; deferring interface release");
      self->close_poll_source =
        fpi_device_add_timeout (dev, EGIS0575_CLOSE_POLL_INTERVAL_MS, close_poll_cb, NULL, NULL);
      return;
    }

  egis0575_finish_close (dev);
}

/* A deadline requests cancellation, not permission to release the interface.
 * Even after it fires, wait for the transfer callback and child/parent SSMs
 * to drain. Only this close path completes CLOSE; loop_complete never does. */
static void
close_poll_cb (FpDevice *dev, gpointer user_data)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  self->close_poll_source = NULL;
  if (!self->close_pending)
    return;
  if (self->running || self->capture_ssm || self->transfer_in_flight)
    {
      if (!self->shutdown_aborted &&
          ++self->close_poll_retries >= EGIS0575_CLOSE_POLL_MAX_RETRIES)
        {
          fp_warn ("Close: shutdown deadline reached; cancelling transfers and waiting for drain");
          self->shutdown_aborted = TRUE;
          if (self->capture_action_cancellable)
            g_cancellable_cancel (self->capture_action_cancellable);
          if (self->shutdown_cancellable)
            g_cancellable_cancel (self->shutdown_cancellable);
        }
      self->close_poll_source =
        fpi_device_add_timeout (dev, EGIS0575_CLOSE_POLL_INTERVAL_MS, close_poll_cb, NULL, NULL);
      return;
    }

  egis0575_finish_close (dev);
}

/* All heap buffers the driver keeps across an action. Used by the close
 * path and by dispose, so a device dropped without a clean close (client
 * killed, test harness) cannot leak the ~110 KB enroll gallery et al.
 * The calibration blocks survive close as host-side fallbacks. A new action
 * stashes the validated active block and attempts a fresh read through the
 * full chain; it never uses an upload-only shortcut at startup. The watchdog,
 * failed adoption, and dispose discard the cache.
 * The verify-feedback cache likewise survives close (it only
 * pays off across actions within the fprintd process) and is dropped by
 * dispose. */
/* Wipe and free the enroll template gallery (12 frame feature sets). */
static void
wipe_enroll_feats (FpDeviceEgis0575 *self)
{
  if (self->enroll_feats)
    secure_wipe (self->enroll_feats,
                 (gsize) EGIS0575_ENROLL_FRAMES * sizeof (*self->enroll_feats));
  g_clear_pointer (&self->enroll_feats, g_free);
}

/* Wipe and free the active verify gallery (feature template frames). */
static void
wipe_verify_gallery (FpDeviceEgis0575 *self)
{
  if (self->verify_gallery)
    secure_wipe (self->verify_gallery,
                 (gsize) self->verify_gallery_n * sizeof (*self->verify_gallery));
  g_clear_pointer (&self->verify_gallery, g_free);
  self->verify_gallery_n = 0;
}

static void
egis0575_release_buffers (FpDeviceEgis0575 *self)
{
  clear_background (self);
  /* verify_probes elements are wiped by feature_set_free */
  g_clear_pointer (&self->verify_probes, g_ptr_array_unref);
  wipe_verify_gallery (self);
  calibration_block_clear (&self->embedded_cal);
  for (guint i = 0; i < G_N_ELEMENTS (self->engine_enroll_payloads); i++)
    g_clear_pointer (&self->engine_enroll_payloads[i], g_bytes_unref);
  engine_state_clear (self);
  wipe_enroll_feats (self);
}

static void
egis0575_finish_close (FpDevice *dev)
{
  GError *error = NULL;
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  g_assert (self->close_pending);
  g_assert (!self->running && !self->capture_ssm && !self->transfer_in_flight);
  self->close_pending = FALSE;
  g_clear_pointer (&self->close_poll_source, g_source_destroy);
  egis0575_release_buffers (self);
  fp_dbg ("Releasing interface %d", EGIS0575_INTERFACE);
  g_usb_device_release_interface (fpi_device_get_usb_device (dev),
                                  EGIS0575_INTERFACE,
                                  0,
                                  &error);
  self->cal_state.uploaded_data_generation = 0;

  fpi_device_close_complete (dev, error);
}

static void
dev_enroll (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  fp_dbg ("Enroll requested");
  fpi_device_set_nr_enroll_stages (dev,
                                   self->engine_enroll ? self->engine_enroll_samples :
                                   EGIS0575_ENROLL_FRAMES);
  wipe_enroll_feats (self);
  if (self->active_width != EGIS0575_SENSOR_ACTIVE_WIDTH_DEFAULT)
    {
      fpi_device_enroll_complete (dev, NULL,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED,
                                                            "EH575 experimental active width is capture-only; v3 enrollment requires the default geometry"));
      return;
    }
  self->enroll_feats = g_new0 (Egis0575MFeatureSet, EGIS0575_ENROLL_FRAMES);
  self->enroll_stage = 0;
  self->engine_enroll_rejects = 0;
  self->engine_enroll_attempts = 0;
  self->engine_enroll_pooled = 0;
  for (guint i = 0; i < G_N_ELEMENTS (self->engine_enroll_payloads); i++)
    g_clear_pointer (&self->engine_enroll_payloads[i], g_bytes_unref);

  start_capture_action (dev);
}

/* Dump verify-time probes and the stored gallery to PGM files for offline
 * matcher analysis (EGIS0575_VERIFY_DUMP_DIR). */
static void
dump_verify_image (const gchar *kind, guint index, FpImage *img)
{
  const gchar *dir = g_getenv ("EGIS0575_VERIFY_DUMP_DIR");
  g_autofree gchar *path = NULL;
  g_autoptr(GError) error = NULL;

  if (!dir || !dir[0])
    return;

  g_mkdir_with_parents (dir, 0700);

  path = g_strdup_printf ("%s/%s-%03u.pgm", dir, kind, index);
  if (!write_image_pgm (img, path, &error))
    fp_warn ("verify dump: failed to write %s: %s", path, error->message);
}

static void
dump_verify_gallery (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  if (!g_getenv ("EGIS0575_VERIFY_DUMP_DIR"))
    return;

  for (guint i = 0; i < self->verify_gallery_n; i++)
    fp_dbg ("gallery frame %u: %d features", i, self->verify_gallery[i].n);
}

static void
dev_verify (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpPrint *verify_print = NULL;
  g_autoptr(GVariant) stored = NULL;

  fp_dbg ("Verify requested (multi-frame probes)");
  if (self->active_width != EGIS0575_SENSOR_ACTIVE_WIDTH_DEFAULT)
    {
      fpi_device_verify_complete (dev,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED,
                                                            "EH575 experimental active width is capture-only; v3 verification requires the default geometry"));
      return;
    }
  g_clear_pointer (&self->verify_probes, g_ptr_array_unref);
  wipe_verify_gallery (self);

  fpi_device_get_verify_data (dev, &verify_print);
  g_object_get (verify_print, "fpi-data", &stored, NULL);
  calibration_block_clear (&self->embedded_cal);
  engine_state_clear (self);

  /* Template version 5 carries the engine records and optional input policy. */
  if (stored && (g_variant_is_of_type (stored, G_VARIANT_TYPE ("(yaay)")) ||
                 g_variant_is_of_type (stored, G_VARIANT_TYPE ("(yyaay)"))))
    {
      if (!unpack_engine_frames (stored, &self->engine_gallery, &self->engine_gallery_n,
                                 &self->engine_verify_input))
        {
          fp_warn ("Engine print is invalid (type %s); re-enroll", g_variant_get_type_string (stored));
          fpi_device_verify_complete (dev,
                                      fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                                "the enrolled print carries invalid Windows-engine features; re-enroll manually"));
          return;
        }
      self->engine_mode = TRUE;
      fp_info ("Engine verify: %u gallery frames (final matcher, input=%s)",
               self->engine_gallery_n,
               self->engine_verify_input == EGIS0575_ENGINE_INPUT_CENTERED ? "centered" : "raw");
      start_capture_action (dev);
      return;
    }

  if (!stored || !unpack_feature_frames (stored, &self->verify_gallery,
                                         &self->verify_gallery_n,
                                         &self->embedded_cal))
    {
      /* Fail fast: running a whole capture turn only to report a bad
       * template afterwards wastes seconds and confuses the user. */
      fp_warn ("Verify print has no valid feature gallery; re-enroll");
      fpi_device_verify_complete (dev,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                            "enrolled print is incompatible or invalid; EH575 v3 preprocessing and matcher identity is required; re-enroll manually"));
      return;
    }

  /* The match verdict needs at least EGIS0575_M_AGREE_FRAMES gallery frames
   * scoring above AGREE_SCORE; fewer can never match (enroll always pools
   * EGIS0575_ENROLL_FRAMES frames, so this only catches hand-crafted
   * fpi-data blobs). Fail fast instead of failing every verify silently. */
  if (self->verify_gallery_n < EGIS0575_M_AGREE_FRAMES)
    {
      fp_warn ("Verify print has only %u gallery frame(s); minimum is %d; re-enroll",
               self->verify_gallery_n, EGIS0575_M_AGREE_FRAMES);
      fpi_device_verify_complete (dev,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                            "enrolled print has too few EH575 frames to ever match; delete it and re-enroll"));
      return;
    }

  /* Template feedback: swap in the adapted gallery if this print has one
   * cached, otherwise seed the cache from the enrolled template so later
   * verifies pick up taught frames. */
  if (self->verify_feedback)
    {
      g_autoptr(GBytes) enrolled_id = g_variant_get_data_as_bytes (stored);
      Egis0575FeedbackEntry *entry = feedback_cache_lookup (self, enrolled_id);

      if (entry)
        {
          wipe_verify_gallery (self);
          self->verify_gallery = g_malloc (entry->n_frames * sizeof (Egis0575MFeatureSet));
          memcpy (self->verify_gallery, entry->frames,
                  entry->n_frames * sizeof (Egis0575MFeatureSet));
          self->verify_gallery_n = entry->n_frames;
          if (entry->n_frames > entry->n_enrolled)
            fp_info ("Verify using feedback-adapted gallery (%u enrolled + %u taught frames)",
                     entry->n_enrolled, entry->n_frames - entry->n_enrolled);
        }
      else
        {
          feedback_cache_store (self, enrolled_id,
                                self->verify_gallery, self->verify_gallery_n);
        }
    }

  self->verify_probes = g_ptr_array_new_with_free_func (feature_set_free);
  dump_verify_gallery (dev);
  log_gallery_diag (self);

  start_capture_action (dev);
}

static void
dev_capture (FpDevice *dev)
{
  fp_dbg ("Capture requested");
  start_capture_action (dev);
}

static const FpIdEntry id_table[] = {
  { .vid = 0x1c7a, .pid = 0x0575, },
  { .vid = 0,      .pid = 0, },
};

static void
fpi_device_egis0575_init (FpDeviceEgis0575 *self)
{
  const gchar *env = g_getenv ("EGIS0575_ACTIVE_WIDTH");

  self->cal_skip = (g_strcmp0 (g_getenv ("EGIS0575_SKIP_CALIBRATION"), "1") == 0);
  self->active_width = EGIS0575_SENSOR_ACTIVE_WIDTH_DEFAULT;
  self->enroll_sim_threshold = EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT;

  if (env && env[0])
    {
      gint64 parsed = g_ascii_strtoll (env, NULL, 10);

      if (parsed >= 1 && parsed <= EGIS0575_SENSOR_STRIDE_X)
        self->active_width = (guint) parsed;
      else
        fp_warn ("Ignoring EGIS0575_ACTIVE_WIDTH=%s (must be 1..%d)",
                 env, EGIS0575_SENSOR_STRIDE_X);
    }

  env = g_getenv ("EGIS0575_ENROLL_SIM_THRESHOLD");
  if (env && env[0])
    {
      gint64 parsed = g_ascii_strtoll (env, NULL, 10);

      if (parsed >= 0 && parsed <= G_MAXINT)
        self->enroll_sim_threshold = (gint) parsed;
      else
        fp_warn ("Ignoring EGIS0575_ENROLL_SIM_THRESHOLD=%s (must be 0..%d)",
                 env, G_MAXINT);
    }

  self->finger_settle_ms = EGIS0575_FINGER_SETTLE_MS_DEFAULT;
  env = g_getenv ("EGIS0575_FINGER_SETTLE_MS");
  self->adaptive_settle = (!env || !env[0]) &&
                          g_strcmp0 (g_getenv ("EGIS0575_ADAPTIVE_SETTLE"), "1") == 0;
  if (env && env[0])
    {
      gint64 parsed = g_ascii_strtoll (env, NULL, 10);

      if (parsed >= 0 && parsed <= EGIS0575_TURN_TIMEOUT_MS)
        self->finger_settle_ms = (guint) parsed;
      else
        fp_warn ("Ignoring EGIS0575_FINGER_SETTLE_MS=%s (must be 0..%d)",
                 env, EGIS0575_TURN_TIMEOUT_MS);
    }

  env = g_getenv ("EGIS0575_ENGINE");
  self->engine_enroll = g_strcmp0 (env, "0") != 0;
  if (env && env[0] && g_strcmp0 (env, "0") != 0 && g_strcmp0 (env, "1") != 0)
    fp_warn ("Ignoring EGIS0575_ENGINE=%s (must be 0 or 1; using v5)", env);
  self->engine_enroll_samples = EGIS0575_E_ENROLL_SAMPLES;
  env = g_getenv ("EGIS0575_ENGINE_SAMPLES");
  if (env && env[0])
    {
      gint64 parsed = g_ascii_strtoll (env, NULL, 10);

      if (parsed >= EGIS0575_E_ENROLL_MIN_SAMPLES && parsed <= EGIS0575_E_ENROLL_MAX_SAMPLES)
        self->engine_enroll_samples = (guint) parsed;
      else
        fp_warn ("Ignoring EGIS0575_ENGINE_SAMPLES=%s (must be %d..%d; using %d)",
                 env, EGIS0575_E_ENROLL_MIN_SAMPLES, EGIS0575_E_ENROLL_MAX_SAMPLES,
                 EGIS0575_E_ENROLL_SAMPLES);
    }
  env = g_getenv ("EGIS0575_ENGINE_INPUT");
  self->engine_enroll_input = g_strcmp0 (env, "raw") == 0 ? EGIS0575_ENGINE_INPUT_RAW :
                                                         EGIS0575_ENGINE_INPUT_CENTERED;
  if (env && env[0] && g_strcmp0 (env, "raw") != 0 && g_strcmp0 (env, "centered") != 0)
    fp_warn ("Ignoring EGIS0575_ENGINE_INPUT=%s (must be raw or centered; using centered)", env);

  /* Opt-in only: historical replay results do not validate these acceptance-
   * expanding features under the current preprocessing and matcher policy. */
  self->verify_feedback = (g_strcmp0 (g_getenv ("EGIS0575_VERIFY_FEEDBACK"), "1") == 0);
  self->second_chance = (g_strcmp0 (g_getenv ("EGIS0575_SECOND_CHANCE"), "1") == 0);
  self->engine_rescue = (g_strcmp0 (g_getenv ("EGIS0575_ENGINE_RESCUE"), "1") == 0);
  self->enroll_select = (g_strcmp0 (g_getenv ("EGIS0575_ENROLL_SELECT"), "1") == 0);
  env = g_getenv ("EGIS0575_ENGINE_QUALITY");
  self->engine_quality = g_strcmp0 (env, "native") == 0 ? EGIS0575_ENGINE_QUALITY_NATIVE :
                         g_strcmp0 (env, "shadow") == 0 ? EGIS0575_ENGINE_QUALITY_SHADOW :
                         EGIS0575_ENGINE_QUALITY_OFF;
  /* Off by default until live-verified on more units: the rail-condition
   * gating keeps the common case inert, but the `61 0f`/`61 12` writes and
   * the measured 71-block byte are new traffic whose sensor-side effect is
   * only black-box understood (docs/windows-agc-threshold.md §2.4). */
  self->agc_enabled = (g_strcmp0 (g_getenv ("EGIS0575_AGC"), "1") == 0);
  self->agc_patch_71 = (g_strcmp0 (g_getenv ("EGIS0575_AGC_71"), "1") == 0);

  /* Per-device mutable shutdown array, restored at every new action/re-arm. */
  agc_reset_state (self);

  self->padded_img_width = ((self->active_width + 3) / 4) * 4;
}

static void
fpi_device_egis0575_constructed (GObject *object)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (object);

  G_OBJECT_CLASS (fpi_device_egis0575_parent_class)->constructed (object);
  fpi_device_set_nr_enroll_stages (FP_DEVICE (self),
                                   self->engine_enroll ? self->engine_enroll_samples :
                                   EGIS0575_ENROLL_FRAMES);
}

static void
fpi_device_egis0575_dispose (GObject *object)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (object);

  g_clear_pointer (&self->action_start_source, g_source_destroy);
  g_clear_pointer (&self->close_poll_source, g_source_destroy);
  g_clear_pointer (&self->cancel_watchdog_source, g_source_destroy);
  g_clear_object (&self->action_start_cancellable);
  g_clear_object (&self->capture_action_cancellable);
  g_clear_object (&self->shutdown_cancellable);
  calibration_clear_cached (self);
  memset (&self->cal_state, 0, sizeof (self->cal_state));
  g_clear_pointer (&self->feedback_cache, g_ptr_array_unref);
  egis0575_release_buffers (self);

  G_OBJECT_CLASS (fpi_device_egis0575_parent_class)->dispose (object);
}

static void
fpi_device_egis0575_class_init (FpDeviceEgis0575Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->constructed = fpi_device_egis0575_constructed;
  object_class->dispose = fpi_device_egis0575_dispose;

  dev_class->id = "egis0575";
  dev_class->full_name = "LighTuning Technology Inc. EgisTec EH575";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = EGIS0575_E_ENROLL_SAMPLES;
  dev_class->temp_hot_seconds = -1;

  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->cancel = dev_cancel;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_verify;
  dev_class->capture = dev_capture;

  fpi_device_class_auto_initialize_features (dev_class);
  dev_class->features &= ~FP_DEVICE_FEATURE_IDENTIFY;
}
