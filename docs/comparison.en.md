# Four Implementations Compared & EH575 Driver Architecture Decisions

> **SECURITY / 安全: the historical false-accept report supersedes old conclusions.**
> A user reported `fprintd verify-match` with a different/un-enrolled finger on
> local `0.2.2-1.1`. The exact cause is unproven; treat that build as unsafe and
> do not rely on it for authentication. This supersedes “research concluded”,
> KDE-grade, or “security verified” global claims. **The user currently has
> `0.2.4-2` installed and reports a good experience.** Success/no-match logs lack
> per-attempt identity labels: this is a limited local experience check, not
> FAR/FRR or security acceptance. **This release targets `0.2.5-1` (tag
> `egis0575-v0.2.5`); independent hardware/security acceptance after system
> installation of this version is not available.** Earlier independent v5 `build-check` checks
> recorded host `0.2.2-10`, with `0.2.3` not system-installed and the system
> library/PAM untouched. Those are historical snapshots, not the current state
> or the version of the false-accept report; see
> [local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks).
> Acceptance remains incomplete. Historical statistics do not apply to the new
> preprocessing/matcher, and re-enrollment is not proof of safety.
>
> **Current boundary**: the matcher, enrollment/background gates, legacy/v3 policy,
> and v5 engine payload are implemented. Driver, legacy-matcher, engine extraction/
> matcher/rescue, native-quality, offline-evaluator, and Python synthetic policy
> suites pass; unit suites also have recorded ASan/UBSan passes. Synthetic
> regressions and limited local v5 checks are not Windows parity, SF314-43/-59
> acceptance, or legacy/v3 validation. Legacy/v3 retains 335/150/650 without
> recalibration; v5 keeps 5/660. Image-resampling rescue uses only live verify-time
> probe images without changing templates. Rescue, shadow/native, AGC, feedback
> and second chance default off. The two included Linux experiments (selection
> for new enrollment only and adaptive settling for v5 verify only) also default
> off; any nonempty fixed settle setting takes precedence. Default NBIS and
> 250 ms settling remain unchanged.
> This preserves the historical decision chain of
> [cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575)
> (`libfprint/` subtree), not acceptance of the new repair.
> [中文版](comparison.md)

## 1. Architecture overview

| Dimension | topni1 egis0575 | Animeshz patch (2021) | championswimmer egis0577 (b19955e) | python |
|---|---|---|---|---|
| libfprint class | `FpImageDevice` | `FpImageDevice` | **`FpDevice` (pure device)** | none (open-fprintd D-Bus) |
| Scan model | swipe (10-frame stitching) | swipe (8 frames) | **press (single frame/touch)** | press (single frame) |
| Matcher | NBIS Bozorth3 (bz3=15) | NBIS Bozorth3 (bz3=15) | custom NCC (12-frame gallery) | OpenCV |
| Init | calibration read+upload (5 phases) | PRE_INIT/POST_INIT tables | PRE_INIT/POST_INIT tables | a third, equivalent sequence |
| Hardware status | EH575 works (poor accuracy) | unfinished | EH577 works (enroll/verify/KDE unlock) | semi-stable |

**This driver** = championswimmer's press-architecture base + topni1's
calibration init + the EH575 protocol tables + a port of the vendor Windows
engine matcher (§6).

## 2. Why the swipe model has poor accuracy

1. The sensor is 103×52; swipe stitching relies on motion estimation between
   small strips — motion-estimation error is amplified and stitching
   distortion destroys minutiae extraction outright
2. Bozorth3 is unreliable on images this small anyway (the EH577 author's
   own conclusion: NBIS unusable, match scores unstable)
3. Swipe asks the user to "drag the whole fingertip across" a sensor the
   size of a power button — terrible UX, and speed/angle/skew all affect
   frame assembly

## 3. EH577 mechanisms and current changes pending validation

### Capture (new-action initialization versus same-action polling/re-arm)
- PRE_INIT(29) → POST_INIT(18) is the EH577/old route. Every new action now
  saves the old valid block as a `last_session_cal` fallback and runs full
  reset/poll/read/reset/upload (protocol.en.md §4A/§4C), not direct cached
  startup re-upload. This does not mean re-reading calibration on every poll
- Claim recycling: reaching the current claim's cumulative local read-frame
  budget triggers release + re-claim, which may still only re-upload calibration
  (200 frames/claim on EH575, §7.1). The counter persists across actions and resets
  only after a successful initial claim or re-claim, never on action reset
- Startup hardening: 150 ms settle after claim; first-packet timeout →
  ≤2 claim-recycle retries → clean failure; uniform 2000 ms timeouts

### Finger presence (software)
- Warm-background baseline: the repair requires 3 consecutive full, nonuniform
  idle frames with std<10 (BACKGROUND_WARMUP_FRAMES=3). Its 4-second deadline
  fails cleanly with a remove-finger/retry error. Even after 4 seconds,
  stuck-presence recovery must not absorb structured press frames and must keep
  waiting for lift/an idle baseline, not timeout-driven background learning
  (regression validation pending)
- Rolling baseline: only qualifying no-finger frames may overwrite it;
  refresh gate std<10 (EH577's raw<200 gate is always false on EH575)
- Criteria: `calculate_finger_heuristics` uses `ABS(val-bg)` with a
  background, otherwise the original value; only values `>15` contribute to
  coverage/intensity. The three gates remain coverage ≥18% AND intensity ≥10
  AND raw_finger_pixels ≥800. The original EH575 dataset's clean margin is a
  historical result, not hardware revalidation of this change (protocol.en.md §6)

### Per-touch (turn) state machine
- Default fixed settling remains 250 ms (formerly 400 ms), with a 1400 ms turn
  timeout checked on lift or in frame callbacks. The included
  `EGIS0575_ADAPTIVE_SETTLE=1` experiment defaults off and applies only to v5
  verify; any nonempty fixed `EGIS0575_FINGER_SETTLE_MS` takes precedence
- **On the default path (selection off)**, frames passing the quality gate are
  immediately passed to candidate processing (fast exit); failing frames are
  discarded and retried within the turn window. Explicit
  `EGIS0575_ENROLL_SELECT=1` instead chooses one candidate within a same-press
  window for new v5 enrollment, not immediate submission of every frame. Existing
  templates are unchanged; this included experiment defaults off
- After each accepted enrollment frame the waiting_for_lift state bit is
  set; re-arming happens only on a detected genuine lift (event-driven
  lockout, not a timer)
- The 4-second stuck-presence watchdog does not authorize unconditional
  background replacement; recovery must obey the gate above
- Repair policy: legacy/v3 rejected low-feature/duplicate enrollment candidates
  do not advance a stage; the first three consecutive rejections request a retry
  and the fourth fails enrollment, never forces acceptance. V5 targets 10 samples
  by default (override 8..20 with `EGIS0575_ENGINE_SAMPLES`); candidates that pass
  engine extraction/serialization remain pooled and advance progress even when the
  placement helper reports high similarity, then the target pool is finalized through
  the directed merge path. Only real extraction, comparison, or serialization failures
  reject a v5 candidate. Legacy/v3 matcher sets require 11..120 features; see
  windows-enrollment §6.1 for v5 boundaries.
- v5 verify completes successfully as soon as any valid probe/gallery pair meets
  `votes >= 5 && score >= 660`; otherwise it collects at most 6 probes. An opened
  press turn finalizes on lift or when a frame callback detects the 1400 ms turn
  timeout: a valid probe without a passing pair (including zero/low votes) means
  `NO_MATCH`; no valid probe means `RETRY`. Untouched idle verify keeps waiting.
  The 1400 ms turn limit is not a whole-action deadline

### Image pipeline (in order)
1. Full 103×52 width (EH575 has no dead columns, decision §4)
2. Warm-background centering (`CLAMP(128+val-bg,0,255)`; keep the original
   value without a background). Replaces the old one-sided clipping
   `val > bg+2 ? val-bg : 0`, preserving both brighter and darker ridge signals
3. Copy each row's last pixel to pad the width to a multiple of 4 (104)
   → `fpi_image_resize` 2x → 208×104
4. 3×3 median denoise (kills high-frequency speckle, keeps edges)
5. stretch5 contrast stretch: p5..p99 → 20..245
6. Default Stage-2 NBIS quality gate (all must pass; except experimental v5 native routing):
   - grain < 6.000% (share of pixels with median-filter residual >25,
     stored ×1000)
   - 0 < minutiae < 10 (NBIS get_minutiae; the cap prevents noise from
     minting fake minutiae)
   - ridge pixels > 4000 (below threshold 180 counts as ridge)
   - Historical genuine-finger pass rate 86% (48/56); all failures had
     minutiae=0 (blurry frames correctly rejected). Re-evaluation after this
     background/padding repair is pending. Only explicit v5
     `EGIS0575_ENGINE_QUALITY=native` replaces this gate with model-5 class 3
     plus basic guards; `shadow` observes only. Both default off and do not
     establish hardware quality or security acceptance.

## 4. Historical EH575 porting decisions (security policy needs revalidation)

| Decision | Outcome | Basis |
|---|---|---|
| Base architecture | championswimmer press | the only capture route proven on a real small-image sensor |
| Init | **topni1 calibration flow (required)** | hardware-verified: no calibration → all-zero frames (protocol.md §4B) |
| Active width | **full 103, no dead zone** | settled by 600-frame column-activity analysis; EH577's 33 dead columns don't exist on EH575 |
| swipe/press | press | §2 |
| Claim budget/recycle | ported, budget relaxed to 200 | deadlock prevention; pushing harder hangs the firmware (§7) |
| settle/turn timing | defaults 250/1400 ms (formerly 400/1400 ms) | Default timing is retained; adaptive settling is a default-off v5 verify experiment, overridden by a nonempty fixed settle setting |
| Stage-2 gate | ported + retuned on EH575 data | old-pipeline 86% pass rate; new pipeline awaits evaluation |
| Matcher | v5 function-level DLL port; legacy/v3 coefficient-based scheme with reciprocal-unique hardening | Separate paths; §6's old small sample is not security acceptance, and new policy awaits validation |

## 5. Matcher experiment history: why seven schemes all failed (2026-09-12)

On a single dataset (same person's left/right index fingers,
position-varied galleries, multi-frame probes), every classic matching
scheme failed to separate genuine from impostor:

| Matcher | Genuine best | Impostor best | Conclusion |
|---|---|---|---|
| NCC (±30 window, multi-frame best) | 0.36–0.96 | 0.38–0.80 | overlapping; impostors reach 0.80 |
| Masked NCC (non-zero union) | 0.36–0.67 | 0.38–0.70 | no difference from plain NCC |
| Bozorth3 (2x, 4–10 minutiae) | ~0 | 0–7 | too few minutiae, consensus matching fails |
| Bozorth3 (4x, 54 minutiae) | 0 | 0–7 | minutiae are enhancement artifacts, not repeatable across presses |
| POC / BLPOC | 0.05–0.29 | 0.04–0.34 | complete overlap |
| Orientation field (structure-tensor block) | 0.023–0.026 | 0.019–0.026 | complete overlap |
| SigFM (SIFT+Lowe+geometric voting) | — | — | cross-press Lowe passes only 2–4 pairs (<5 floor); 350M self-match votes proved the port correct |

**Root cause (measured on raw frames)**: raw gray std of a press frame is
only 3.0 (empty frame 2.7) — ridge visibility is entirely synthesized by
the driver pipeline (background subtraction + stretching); the raw signal
SNR is extremely low. Descriptors that rely on "natural texture
repeatability" (SIFT/minutiae) have no raw material; global correlation
(NCC/POC) drowns in the structural similarity of the same person's
fingers.

Note: the EH577 author's NCC matcher very likely has the same FAR problem
(no same-person cross-finger test data published).

## 6. The Windows-engine port: the endgame

**“The endgame” is a historical title, not a security conclusion.** The historical
local `0.2.2-1.1` cross-finger `verify-match` report has no proven full root
cause. A **synthetic-feature** reproducer in the actual C matcher shows many
probe points reusing one gallery feature can score **390 > 335**, even with
second chance off. This is not a complete NBIS-extraction + USB-capture
false-accept proof; neither full causality nor safety from disabling second
chance alone follows.

Historical timeline: architecture recovered from decompilation (2026-09-13, from the
Animeshz Ghidra archive) → coefficient tables extracted from
EgisTouchFPEngine0575.dll (signature scanning, see
windows-engine-tables.md) → Python replica iterated to perfect offline
separation → ported to C in the driver (`egis0575-matcher.c`, pure C, no
GLib, independently testable).

### Legacy/v3 coefficient-based pipeline and local hardening (not the v5 DLL pipeline)
1. Flat-field normalization → **11-orientation ridge matched-filter FIR
   bank** (taps extracted from the DLL) → enhanced image + orientation map
2. Strict local maxima of filter response as interest points + density NMS
   (52% cross-press geometric repeatability)
3. 512-bit top-tier descriptor: 4×4 regions × 32 orientation bins, DLL
   pyramid weights, main orientation = winning filter orientation
4. New policy before clustering: require **11..120** features in both sets;
   Hamming matching (budget 115/512, no Lowe) keeps only reciprocal **unique**
   nearest neighbors, rejecting ties in probe→gallery and gallery→probe, with
   no gallery-feature reuse. Then apply 8 px translation buckets and angle
   voting. This local conservative hardening is not claimed as proven DLL
   behavior; matcher regressions and end-to-end validation remain pending
5. Scoring Σ(128−hamming) − unmatched-feature penalty (h/2)
6. Retain dual-frame agreement, best **335**, agreement **150**, and enrollment
   same-spot reject **650**, without lowering thresholds. None has been
   recalibrated for the new signed-centered pipeline/matcher

### Historical validation numbers (inapplicable to the new pipeline/matcher)
- **Offline** (Python replica; verdict = single-frame best ≥244 AND ≥2
  gallery frames agreeing ≥150): genuine A/C all pass, impostor A/C all
  rejected (including a 438-score impostor killed by the 1-frame agreement
  rule) — FRR 0% (6/6), FAR 0% (0/12)
- **C-port calibration**: the C engine's descriptor bits differ slightly
  from the Python reference (flat-field border handling plus the
  interpolation path in the oriented filter), so the score scale differs.
  **Recalibrated 2026-09-13** (after the orientation-4 kernel and
  tie-break fixes; 23 verify-run datasets, 125 probes, run-level best
  single-frame score): confident-genuine runs bottomed at 349,
  confident-impostor runs peaked at 288 (321 including ambiguous runs) →
  **threshold 335 (gap midpoint)**, agreement ≥2 frames × ≥150 unchanged.
  (Pre-fix engine: genuine 336–470 / impostor 127–280 / threshold 300 —
  superseded.)
- **On-hardware integration acceptance** (2026-09-13, pre-fix engine + v0
  templates): right index ×3 = 622/404/381, all MATCH (early-exit verdict
  ~2 s); left-index impostor = 285, correctly rejected. A re-run with restored
  orientation in v1 was already required then. This repair separately requires
  user-decided manual v3 re-enrollment and new positive/negative tests, not yet
  completed; these historical results cannot substitute for them
- **System level** (full fprintd chain; pre-fix engine + old threshold
  300 — the current threshold is 335, see §9; to be re-measured):
  `probes=1 best_score=1086/300 => MATCH`

**Evidence strength**: the numbers above are a small-sample, single-machine
validation — 6 genuine press sets / 12 impostor comparisons, threshold
tuned on the same corpus, one EH575 unit; no held-out set, no multi-device
coverage, no FAR@FRR/EER curves. Read them as "passed a small-sample
check", not as a statistical FRR/FAR claim. Wider evaluation (with
de-identified test vectors and the eval scripts) is open item §9.

### Legacy/v3 differences from the original Windows engine
The `335/150` rules below apply only to legacy/v3; v5 uses fixed
`votes >= 5 && score >= 660`, not the Windows adaptive session policy. The
original uses threshold 660 (adaptive −80/+60, capped at 1.5×); legacy/v3 uses
a fixed 335 plus dual-frame agreement (2 frames × ≥150) because the C port's
score scale differs. The 2026-10-04 decision not to port adaptive
thresholds used the old calibration (anti-hammering hysteresis, not leniency;
old genuine margin 14 points, see
[windows-agc-threshold.en.md](windows-agc-threshold.en.md) §3.3), not a new
calibration result.

**Repair policy (implemented; synthetic regressions pass, hardware validation
pending)**: low-vote second chance and in-memory feedback both default **OFF**.
Only exact `EGIS0575_SECOND_CHANCE=1` / `EGIS0575_VERIFY_FEEDBACK=1` enables
each, without lowering thresholds. Second chance re-matches with doubled
tolerances when best passes but agreement is short. The old 36-run replay
rescuing one genuine with zero impostor flips is historical, not evidence that
the new policy or installed version is safe.

Teaching requires the **same probe** to pass strict matching against the
**original `n_enrolled` frames**, including their agreement, and its own best
**≥365 (335+30)**. Another probe's action success cannot authorize teaching,
and taught frames cannot authorize one another. Deduplication now also rejects
order-independent exact repeats, so repeated descriptors cannot lower a probe's
self-score below 650 and bypass the same-placement gate; verify logs report the
actual passing/selected probe's score. Original enrolled frames stay anchored.
The 16-frame cap (12 original + 4 taught), deduplication and taught-only FIFO
memory design remain, but their FAR impact is unvalidated. Old 47/77-point
“margins” do not apply to the new pipeline/matcher; a resident fprintd is not
recommended for unvalidated feedback.

**Template boundary**: v3 keeps tuple `(yaa(qqyay)ay)` with version **3** tagging
the signed-centered pipeline and new matcher policy, fixed default geometry,
and calibration fallback. Loading rejects out-of-range per-frame feature counts,
order-independent duplicate frames, duplicate coordinates, invalid orientations,
and out-of-image coordinates. Nondefault `EGIS0575_ACTIVE_WIDTH` is capture-only;
enroll/verify return `NOT_SUPPORTED` (validation pending). Old v1/v2 lack a
preprocessing tag and are incompatible: reject with
`DATA_INVALID`, never auto-delete/migrate or read users' raw data. The offline
evaluator likewise reads v3 only and rejects legacy formats, out-of-range
features, and duplicate frames; the Python replica's correspondence policy is
locked by a synthetic `--self-test`, and its CLI defaults to the driver's
six-probe/first-success replay (`--all-probes` explicitly evaluates all). Manual
deletion and re-enrollment require the user's decision and still need new
positive/negative tests; re-enrollment is not proof of safety.

**0.2.5 engine template boundary**: new v6 `(yyaay)` stores the `raw`/default
`centered` input tag and finalized merged groups, still containing feature records.
Historical v5 is read as raw; legacy/v3 verifies by its own policy. **Downgrading to
`0.2.3` may make new v6 unreadable.** Upgrading requires no migration, deletion or
re-enrollment of readable templates. Valid stored v5/v6 gallery groups parse with
at least 5 records; live engine candidates/probes still need 11, and the same-pair
660 score/5 votes gate is unchanged. Each probe/gallery pair is computed once and
reused for early exit, final verdict and logs. Synthetic coverage and the current
limited 0.2.4-2 experience do not establish 0.2.5 hardware acceptance.

## 7. Stability engineering (historical hardware observations, new fixes pending validation)

1. The calibration chain (read → reset → upload → POST_CAL polling)
   produces stable imagery
2. Claim-budget recycling + calibration re-upload: budget relaxed from 6
   to 200 frames/claim (stress of one re-upload per 130 ms — 1865 in
   3.5 min — hangs the firmware; 200 is a safe working point)
3. End-of-capture shutdown sequence (topni1 POST_REPEAT, incl. the
   AGC/exposure `71` family): prevents the sensor being stranded in
   continuous-capture mode where presses stop registering (reproduced
   twice)
4. Historical phantom-presence recovery used std<10 background refresh and a
   4-second stuck-presence watchdog. This repair applies that gate to warmup
   and recovery too, refusing structured frames and requiring lift/an idle
   baseline; validation pending
5. Graceful shutdown (interface release deferred to the end of the
   capture loop) + SIGINT-friendly test scripts
6. USBDEVFS_RESET soft reset (scripts/reset-sensor.sh) recovers from
   endpoint residue/hangs
7. Frame-read hangs where the 2 s timeout doesn't fire and the SIGINT
   chain fails → only kill -9 + reset; root cause is firmware fatigue,
   the shutdown sequence (item 3) is the main mitigation
8. Long-session progressive desensitization (>10 min polling, coverage
   50%→2–5%) → **in-driver watchdog shipped with v0.2.0**: 10-minute
   prophylactic full re-init + weak-press degradation detection (≥8 frames
   in an 8 s window, lowered from 20 on 2026-09-16 so mildly desensitized
   intermittent re-presses also trigger) → claim recycle + calibration-chain re-run; the hard
   hang case of item 7 still needs the manual USBDEVFS_RESET script
9. **Firmware death by USB runtime autosuspend (production incident
   2026-10-11, enumeration level)**: ~1.5 h idle → wake failure → libusb
   open EIO + disconnect + enumeration -110 storm; port power-cycling and
   warm reboots ineffective, only a full cold start recovered it. Root
   cause is the firmware's suspend/resume path (inferred); the fix is
   entirely in power management (the driver protocol layer cannot
   intervene — the failure precedes libusb open): from v0.2.3-3 this
   package's hwdb drops the ID_AUTOSUSPEND marking for 0575
   (`fprint-list-udev-hwdb.c` denylist), with three host-side backstops
   (hwdb override / udev rule / TLP denylist). Full checklist in
   protocol §8 item 7

## 8. Upstream issues found

- (Retracted after verification) topni1's `egis0575.c` was recorded here
  as containing the typo `FPI_DEVICE_Egis0575` (should be all-caps
  `FPI_DEVICE_EGIS0575`). Re-checked 2026-09-13: grepping every commit in
  that fork's history finds no such string and the current code is
  correct — the earlier record was mistaken; nothing to report.

## 9. Open items

1. `0.2.4-2` is now system-installed and the user reports a good experience, but
   success/no-match logs lack per-attempt identity labels and are not FAR/FRR or
   security acceptance. `0.2.5-1` lacks independent hardware/security acceptance
   after system installation; earlier v5 build-check results do not replace new-version or legacy/v3
   acceptance. Upgrading requires no re-enrollment of readable templates; wider
   checks require separate user authorization. No full root-cause or safety claim
   follows. Identify (1:N) safety and gallery-size limits remain untested.
2. **Historical calibration to replace**: preserve the old 47-point margin
   (288 vs 335) and ambiguous runs verify-run-154913-1(299), 194308-4(307),
   195936-2(321), 195936-4(316), 20260916-112953-2(311) for traceability;
   labels remain pending. The 2026-09-26 36-run/4-session feedback replay's
   unchanged 321→321 peak describes that old corpus only, not “FAR neutrality”
   or the new pipeline/matcher; see
   [verify-feedback-eval.txt](verify-feedback-eval.txt). Thresholds 335/150/650
   are not recalibrated; independent, wider evaluation is needed.
3. Automatic USBDEVFS_RESET for hard frame-read hangs (2 s timeouts don't
   even fire, SIGINT chain dead — §7 item 7); the desensitization watchdog
   is already in-driver (§7 item 8), and broken calibration reads
   (including the all-zero-block form observed 2026-09-14/15: the firmware
   rebuilds it in the background over seconds-to-minutes) are now covered
   by a recovery path (first immediate re-read → on the second corrupt read,
   prefer template-embedded, otherwise previous-session calibration → bounded
   1 Hz re-reads; the cap remains 7 recoveries). An adopted block's first
   all-0/all-FF warmup clears current+last caches and resumes re-reads. Synthetic
   cases cover short/zero reads, fallback selection, failed adoption and
   cancel/dispose; independent hardware recovery validation remains open
   (protocol §8 item 3). The hard frame-read hang still needs the manual
   scripts/reset-sensor.sh
4. Long-run adaptive thresholds (Windows has them): the 2026-10-04 decision
   against porting used the old calibration (anti-hammering hysteresis, not
   FRR leniency; windows-agc-threshold §3.3), not a new calibration. No
   threshold lowering in this repair; second chance defaults off and awaits
   validation (§6)
5. Upstream patch preparation (separate matcher file + protocol docs),
   targeting [libfprint upstream](https://gitlab.freedesktop.org/libfprint/libfprint)
