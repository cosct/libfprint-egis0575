# Windows-Side Enrollment Mechanics

> 中文版：[windows-enrollment.md](windows-enrollment.md)
>
> Sources: static analysis of acerdrv v3.7.1.1 (EgisTouchFPEngine0575.dll),
> cross-checked against the 2021-era Ghidra dump in external reference repo
> `refs/EgisTec-EH575` (not distributed with this repo) and
> the on-hardware EngineAdapter/SensorAdapter traces. Every claim carries
> its evidence; items marked "inferred" are decompilation interpretation,
> not instruction-level verification.
>
> The Linux comparison describes published release **`0.2.5-1` (tag
> `egis0575-v0.2.5`)**. Independent post-install hardware and FAR/FRR security
> acceptance remain incomplete (historical local checks live in
> [local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)).
> Windows evidence remains limited to the recorded v3.7.1.1/2021 material and
> does not establish complete parity.

## 1. Architectural position: the WBF engine adapter

On Windows the WinBio framework (WinBio.dll) drives three adapters:
Sensor (capture), Engine (feature extraction & matching), Storage (template
database). EgisTouchFPEngine0575.dll exports exactly one symbol,
`WbioQueryEngineInterface`; every other entry point — including the whole
enrollment family — is handed out through the `WINBIO_ENGINE_INTERFACE`
struct:

| WBF entry point | Egis impl (CTouchSensor::) | Role |
|---|---|---|
| EngineAdapterCreateEnrollment | EngineAdapterCreateEnrollment | create enrollment ctx, set target count |
| EngineAdapterAcceptSampleData | AcceptSampleData | per-frame extraction + quality gate (Purpose=4 enroll; 2 verify) |
| EngineAdapterUpdateEnrollment | EngineAdapterUpdateEnrollment | similarity/redundancy verdict, pool admission |
| EngineAdapterGetEnrollmentStatus | (reads ctx status fields) | completeness / more-samples-needed |
| EngineAdapterCommitEnrollment | (serialize + StorageAddRecord) | finalize template into storage |
| EngineAdapterQueryExtendedEnrollmentStatus | — | extended progress query |

The on-hardware trace (EngineAdapter.txt, 2021-era DLL) confirms the verify
call sequence: `PushDataToEngine → AcceptSampleData (Purpose=2, "Extract
Finish, iResult=0, quality") → IdentifyFeatureSet → Verify: result=0,930 →
GetEnrollmentFeature → Update(commit, size=169959→169959)` — the last step
is verification-time template update/write-back. That length is the merged
feature-template payload; it must not be labelled as the AE adaptive-state blob.
The AE state block is a separate configuration/state serialization path (header
`0x4541`, fixed state fields), and its complete persistence handoff is still not
reproduced end to end on Linux.

## 2. Target sample count: three overlay layers

The sample count is not a constant; it is layered configuration:

1. **Per-sensor-model default** (compiled in): a model query (virtual call
   +0x98) selects parameters — model 5 → 10 frames; models 7/8 → 16 frames;
   others → 16 frames with a different policy bit (parameter ids
   0x4bf/0x4bd/0x4cd/0x4b4; inferred to be MIN_ENROLL_COUNT and policy
   toggles).
2. **WinBio registry override**: DWORD `Minimum Fingerprint Samples` under
   `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\WinBio` — accepted only
   in 8..20, clamped back to 16 otherwise, then **−2** (normal mode) or
   **−1** (alternate mode). Field name `m_MinEnrollFingerCount` (printed by
   the exit log). If the value is absent, the layer-1 default stands.
3. **Device-parameter override**: opens the device-specific registry key
   (name from virtual call +0xa8 — the `EgisFP\FPParameters` family seen in
   the Attach log) and enumerates values against the 20 `ENROLL_CTX_*`
   names (SetEnrollConfig; a match injects the value by id).

## 3. Per-frame gating (AcceptSampleData → UpdateEnrollment)

For each press:

1. **Standalone feature extraction**: `Extract Finish, iResult=%d,
   quality=%d`. iResult != 0 → RejectDetail 9 or 7 (WinBio BAD_CAPTURE,
   user retries, does not consume a slot); iResult ∈ {−6,−3} → E_FAIL.
2. **Image-type check** (conditional, not universal or PBA-only): after
   successful extraction, the retained Windows caller requires
   `ProcessIdToSessionId` to succeed and the current process session to equal
   `WTSGetActiveConsoleSessionId()` before applying
   `count_image_type_identifier() != 3` → RejectDetail 5 (BAD_CAPTURE).
   This caller predicate alone is not a proven cause of real-input divergence;
   for the v5 native class-3 applicability gap and limited local observations,
   see [local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks).
3. **UpdateEnrollment verdict** (engine core; return code decides fate):
   - `1 = IMAGE_OK`: feature pooled, CurrentEnrollNum+1;
   - `3 = HIGHLY_SIMILARITY`: similar to a pooled frame. A ten-sample deterministic
     run against the pinned DLL showed that this return code still pools the frame
     and increments the pool count; code 3 alone cannot be treated as rejection.
   - `4 = REDUNDANT_ACCEPT`: redundancy policy (`REDUNDANT_*` family); the complete
     parameter and total-attempt behavior remains unverified;
   - `2`: special path through a merge/finalize thunk that records the merged size.
4. Debug builds can dump `Enroll_Skeleton_%02d` / `Enroll_Orininal_%02d`
   per frame (`EnrollmentCount=[%d], FSize=[%d]`) — supporting the
   interpretation that the **template retains a pooled sequence of per-frame
   features**, rather than only a fused single template. The comparison with
   this driver's v5 finalized merged feature groups is structural, not format or policy
   equivalence; legacy/v3 remains the local 12-stage path.

## 4. Completion and commit

- **Variable-length enrollment**: `MIN_ENROLL_COUNT`/`MAX_ENROLL_COUNT`
  bracket the accepted-frame count; `MAX_ENROLL_TRY` caps total attempts;
  `ENROLL_PROGRESS_THRESHOLD` drives progress. GetEnrollmentStatus reads
  the completion HRESULT + RejectDetail straight from the context.
- **CommitEnrollment**: serializes the enrollment context into the
  template blob → `WbioStorageAddRecord`; capacity is checked first
  (GetRecordCount vs cap; full → `WINBIO_E_DATABASE_FULL`).
- The context is cleared after commit (ClearEnrollment).

## 5. ENROLL_CTX_* tunables (v3.7.1.1, 20 names at .rdata 0x2e6f0+)

| Parameter | Inferred meaning |
|---|---|
| ENROLL_POLICY | master policy switch |
| MAX_ENROLL_ROTATION | max tolerated inter-frame rotation |
| EXTRACT_SKELETON | skeleton extraction mode |
| MIN_MINUTIAE_COUNT | min minutiae per frame (quality gate) |
| MAX_CANDIDATE_COUNT | candidate-frame cap |
| MAX_ENROLL_TRY | total attempt cap |
| MIN_ENROLL_COUNT / MAX_ENROLL_COUNT | accepted-frame bounds (variable length) |
| REDUNDANT_CHECK_START | frame index where redundancy checks begin |
| REDUNDANT_CONTINUOUS_BOUND | consecutive-redundancy bound |
| EXTRACT_THRESHOLD | extraction quality threshold |
| SELECT_COUNT_THRESHOLD | frames selected into the final template |
| GENERALIZATION_THRESHOLD | template generalization/merge threshold |
| ENROLL_PROGRESS_THRESHOLD | progress advance threshold |
| SIMILARITY_THRESHOLD | HIGHLY_SIMILARITY gate |
| DUPLICATE_THRESHOLD | duplicate-frame gate |
| REDUNDANT_INPUT_THRESHOLD / _TRYCOUNT_POLICY / _THRESHOLD / _IMAGE_POLICY | redundancy policy family |

Defaults are set per sensor model in the engine-core constructor
(§2 layer 1); the registry overrides them item by item.

## 6. Comparison with this driver, and portable improvements

New 0.2.5 engine templates use v6 `(yyaay)` to tag `raw`/default `centered` input.
Verification follows the stored type and policy, retaining support for historical
v5 (raw) and legacy/v3. **Downgrading to `0.2.3` may make new v6 templates
unreadable.** Upgrading requires no automatic migration, deletion or re-enrollment
of readable templates, and there is no automatic engine/legacy fallback. This is
a Linux local-template boundary, not Windows-storage compatibility.

| Windows behavior | This driver today | Assessment |
|---|---|---|
| Target 10/16 frames (model default + registry) | v5 defaults to 10 samples; `EGIS0575_ENGINE_SAMPLES` accepts 8..20; legacy/v3 remains 12 stages | The model-5 default and bounded override are implemented; the full WinBio registry and total-attempt policy are not reproduced |
| Per-frame extraction quality gate (iResult + RejectDetail) | Default Stage-2 NBIS gate (grain/ridge/minutiae, stretch); v5 engine extraction runs only after it passes. Explicit `EGIS0575_ENGINE_QUALITY=shadow/native` adds native model-5 observation/experimental replacement | Both have per-frame gates, but synthetic DLL agreement is not real-device quality or liveness acceptance |
| **HIGHLY_SIMILARITY: pinned-DLL run keeps it pooled and advances the pool** | v5 keeps extracted/serialized similar candidates in the pool and records `highly-similar-pooled`; genuine extraction/match/serialization failures still reject | Pool/finalize behavior is covered by deterministic DLL/C fixtures; complete REDUNDANT policy and total-attempt state remain unported |
| Variable-length enrollment (MIN/MAX + MAX_TRY) | v5 target is configurable 8..20; legacy/v3 remains 12; four consecutive rejected candidates end either path | libfprint dynamic-stage API is used for the selected v5 target. This is not equivalent to Windows' full total-attempt policy |
| Template retains pooled per-frame features | v6 stores one or more finalized merged feature groups after the v5 pool, still containing feature records; historical v5 stores per-frame payloads | The merged synthetic group matches the pinned DLL fixture; this does not establish identical encrypted Windows storage or policy |
| Storage capacity check before commit | managed by fprintd | N/A |
| Verification-time template feedback/update | Legacy/v3 has an in-process memory approximation (default **OFF**, enabled only by exact `EGIS0575_VERIFY_FEEDBACK=1`); v5 does not use it, and Windows' persisted template plus AE-state handoff is not ported | Not a complete Windows feedback port; 169959 B is the merged-template length in the trace, not the AE-state size. A resident fprintd is not recommended for unvalidated feedback, see comparison §6 |
| Registry-tunable 20-parameter surface | A subset of driver env vars | The full Windows configuration and enrollment policy surface is not reproduced |

### 6.1 Current candidate admission and failure boundaries

**Development branch experiment:** `EGIS0575_ENROLL_DIVERSITY=1` requests a
retry for a repeated position during model-5 enrollment. The first highest-scoring
same-placement stage wins ties. The driver stops after four consecutive rejections
or twice the target number of submitted candidates. Completing enrollment on the
last attempt is allowed. This Linux policy is opt-in. The default still pools
similar frames as described below. Each [v7 selection window](eh575-runtime.md)
submits at most one candidate.

By default both paths first pass the Stage-2 NBIS gate. Legacy/v3 retains
**12 stages**, keeping at each stage the first candidate that passes that path's
quality, deduplication, and serialization checks. V5 targets **10 samples by
default** (override 8..20 with `EGIS0575_ENGINE_SAMPLES`), keeps candidates that
pass engine extraction and serialization even when the DLL-derived placement
helper labels them highly similar, and finalizes the accepted pool into merged
feature groups. Explicit `EGIS0575_ENGINE_QUALITY=native` replaces Stage-2 with
native model-5 class 3 for v5 only; `shadow` observes without changing admission.
Both default off. Finalization uses the DLL-derived directed pool/merge path.

Live engine candidates/probes still require **11** features. Valid stored v5/v6
gallery groups parse with **5** or more feature records to support valid merged
groups; size, channel, length, coordinate and orientation checks remain. This does
not lower live quality requirements: verification still requires the same pair to
meet `votes >= 5 && score >= 660`.

`EGIS0575_ENROLL_SELECT=1` enables an included, default-off Linux experiment
for **future v5 enrollment only; existing templates are unchanged**. The first
frame that passes the quality gate
starts a window of up to 3 frames from the same press. Later quality failures
count toward that limit. Among frames that pass the gate and yield enough
usable features, the driver compares the following criteria in order.

1. Prefer more cells occupied by oriented features in a 4×2 grid. This measures
   coverage within a single frame.
2. Prefer fewer pixels at 0 or 255 in the engine input.
3. Prefer lower Stage-2 `grain`. In `native` mode this metric is unavailable
   and all frames tie on it.
4. Prefer more oriented features. Keep the earliest frame on an exact tie.

A confirmed lift, a 180 ms window or turn deadline observed during frame
processing, or a pending USB interface recycle ends selection early. The
existing comparison and serialization path receives at most one candidate.
A window with no usable features incurs one rejection. Blank frames, ambiguous
loss of contact, USB timeouts and cancellation discard the pending selection.
The template format and decision thresholds stay the same. Recognition rates
on hardware remain unmeasured for this policy.

The independent `EGIS0575_ADAPTIVE_SETTLE=1` experiment also defaults off and
applies **only to v5 verify**, not enrollment selection. Any nonempty fixed
`EGIS0575_FINGER_SETTLE_MS` takes precedence. Neither experiment lowers live
quality or the 660/5 gate, and neither has hardware latency or FAR/FRR acceptance.

- **Legacy / v3**: compares against enrolled frames with `egis0575_m_score`,
  using a default similarity gate of 650. `EGIS0575_ENROLL_SIM_THRESHOLD`
  tunes it; 0 disables only this score gate. A separate order-insensitive
  exact-duplicate check compares feature positions, orientations, and
  descriptors, and still rejects exact repeats when the score gate is off.
  Feature counts outside the allowed range are also rejected.
- **Engine / v5**: calls the DLL-differential-tested Windows model-5
  same-placement predicate (`FUN_18000d110` → `FUN_18000ab80`) for every
  admitted frame. The port retains matcher score/votes/rotation/translation and
  uses the confirmed gates: `score >= 240`, `votes >= 2`, `abs(dx) < 20`,
  `abs(dy) < 20`, and rotation strictly near zero (`rotation < 20` or
  `rotation > 340`). This is not the v5 verify `660/5` gate and no longer uses
  the old local translation-bucket/650 approximation; the helper now diagnoses
  high-similarity pooling and protects genuine failure paths. Candidates that
  pass engine extraction and serialization enter the v5 pool; comparison or
  serialization failure is fail-closed, and extraction failure, too few features,
  and candidate-payload serialization failure reject the candidate. The target
  pool is then passed through the directed pool/merge/finalize path.
- **Consecutive-rejection budget**: legacy's
  `EGIS0575_ENROLL_SIM_MAX_REJECTS` and v5's `EGIS0575_ENGINE_MAX_REJECTS`
  are local limits of 4. A genuinely rejected post-Stage-2 candidate is neither
  pooled nor counted as a completed stage. The first three rejections report
  `FP_DEVICE_RETRY_GENERAL` through `fpi_device_enroll_progress`;
  **the fourth ends enrollment with `FP_DEVICE_ERROR_GENERAL`**, without
  relaxing a gate or forcing acceptance. A v5 `highly-similar-pooled` candidate
  remains in the pool and advances progress, so it does not consume this budget.
  Acceptance resets that path's consecutive-rejection counter. Stage-2 failures
  are polled again and do not consume this budget. It is therefore neither the
  Stage-2 evaluation count nor a cap on total presses for an enrollment.

**Historical calibration scope**: `enroll-sim-calibration.txt` records an
old legacy dataset of 23 presses / 130 frames: same-press p10=1889 over
312 pairs, and a maximum of 642 over 39 same-finger cross-press pairs;
650 rejected 0/39 of those cross-press pairs. These are historical,
dataset-local observations, not real FAR/FRR, proof of current matcher
security or coverage gains, or calibration of the v5 overlap score.

### 6.2 Main-implementation enrollment diagnostics (observation only)

With selection enabled, `selected=i/n` in `Enroll selection:` identifies frame
i in a window of n frames. A zero index means no usable frame. `cells`,
`clipped` and `features` report occupied cells, saturated pixels and usable
features. `Enroll candidate:` reports cumulative evaluation counts for the
stage and the candidate decision.

| Field | Meaning and limits |
|---|---|
| `action=enroll`, `path=v3/v5/v7`, `stage` | Path and current stage (1-based; legacy/v3 out of 12, model-5 out of 10 by default; v7 is experimental) |
| `candidate` | v3/v5 count individual frames evaluated at this stage, including failed quality checks. v7 counts completed selection windows. |
| `reason` | `stage2-reject`, `features-low`, `features-high`, `exact-duplicate`, `same-spot`, `highly-similar-pooled`, `engine-extract-failed`, `engine-match-failed`, `serialize-failed`, or `accept`. v7 also reports `profile-down-failed` for unconfirmed contact and `profile-repair-failed` for a failed transform of the selected image. |
| `stage2`, `grain`, `ridge`, `minutiae`, `stretch` | Stage-2 outcome (`accept/retry`), grain percentage, ridge-pixel count, NBIS minutiae count, and p5..p99 stretch endpoints; not a DLL-native quality verdict |
| `features`, `binarize` | Candidate feature count and, where applicable, engine binarize status; -1 means unavailable or not applicable, not zero features or binarization failure |
| `match_score`, `threshold`, `pairs`, `matched_stage` | Path-specific overlap score, gate, pair count, and overlapping or duplicate stage (1-based, 0 means no match recorded). Zero values before evaluation do not establish candidate independence. The two paths use different score scales. |
| `rejects` | Consecutive rejected submissions / limit 4. v3/v5 polling failures do not count. A completed v7 window rejected at Stage-2 counts once. An accepted submission resets the counter. |
| `attempts`, `pooled` | For model-5, total submissions to the candidate check and samples already in the pool before adding this candidate. Each completed selection window counts as one submission. Only the diversity experiment uses `attempts` to enforce a total submission limit. |

`features-high` and `exact-duplicate` are legacy-branch reasons;
`highly-similar-pooled`, `engine-extract-failed`, `engine-match-failed`, and
`serialize-failed` are engine-branch reasons.
The v5 score and pairs come from the DLL-differential-tested matcher and
same-placement path. The `binarize` status is observational, not a new quality
gate. `highly-similar-pooled` means the candidate remains in the v5 pool; it is
not a rejection. `accept` is logged after the rejection budget is reset and means
admission under the current rules, not the best-quality candidate among all observations. This diagnostic dumps
no raw images or descriptors; **the metrics may still be sensitive and are not an anonymity
or privacy guarantee**. This does not change the scope of separate debug-dump
features. New logging alone is not on-hardware interoperability or security
acceptance evidence.

## 7. Evidence index

- Export table has a single symbol (WbioQueryEngineInterface): v3.7.1.1 PE
  export directory.
- Three-layer sample count: 2021 dump `EngineAdapterCreateEnrollment`
  (RegOpenKeyExA "SOFTWARE\\...\\WinBio" + "Minimum Fingerprint Samples",
  8≤v<21 else 16, −1/−2 adjustment; model 5/7/8 branches set 0x4bf/0x4bd
  params; device-key SetEnrollConfig).
- Per-frame gating: dump `CTouchSensor::AcceptSampleData` (iResult→
  RejectDetail 9/7; after extraction succeeds, the class-3/RejectDetail-5 check
  requires successful `ProcessIdToSessionId` and current process session ==
  `WTSGetActiveConsoleSessionId()`, not a universal or PBA-only gate; Purpose==4
  enroll branch, Enroll_Skeleton_%02d dumps) and `EngineAdapterUpdateEnrollment`
  (IMAGE_OK/HIGHLY_SIMILARITY/REDUNDANT_ACCEPT tri-state + CurrentEnrollNum).
- 20 parameter names: v3.7.1.1 .rdata string cluster, RVA 0x2e6f0–0x2e988.
- Verify call sequence and feedback: `logs/EngineAdapter.txt` /
  `SensorAdapter.txt` on-hardware traces.
- Current Linux admission, budgets, and diagnostics:
  `libfprint/libfprint/drivers/egis0575/egis0575.c`, specifically
  `enroll_frame_is_usable`, `engine_prepare_enroll_candidate`,
  `engine_frame_too_similar`, `enroll_reject_candidate`,
  `enroll_observe_stage2`, and `log_enroll_candidate`; the v5 helper is
  `egis0575_e_enroll_same_placement`.
- Dynamic enrollment-stage API: `fpi_device_set_nr_enroll_stages()` in
  `libfprint/libfprint/fpi-device.c`; historical legacy dataset scope:
  [enroll-sim-calibration.txt](enroll-sim-calibration.txt).
