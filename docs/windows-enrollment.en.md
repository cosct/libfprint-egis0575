# Windows-Side Enrollment Mechanics

> 中文版：[windows-enrollment.md](windows-enrollment.md)
>
> Sources: static analysis of acerdrv v3.7.1.1 (EgisTouchFPEngine0575.dll),
> cross-checked against the 2021-era Ghidra dump in refs/EgisTec-EH575 and
> the on-hardware EngineAdapter/SensorAdapter traces. Every claim carries
> its evidence; items marked "inferred" are decompilation interpretation,
> not instruction-level verification.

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
being the already-documented **verification-time template feedback**
(encrypted registry blob 'AE', 169959 bytes).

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
   This caller predicate alone is not a proven cause of real-input divergence.
3. **UpdateEnrollment verdict** (engine core; return code decides fate):
   - `1 = IMAGE_OK`: feature pooled, CurrentEnrollNum+1;
   - `3 = HIGHLY_SIMILARITY`: too similar to a pooled frame (governed by
     `SIMILARITY_THRESHOLD`) — **not pooled but the count still advances**,
     effectively "move your finger and press again";
   - `4 = REDUNDANT_ACCEPT`: redundancy policy (`REDUNDANT_*` family);
   - `2`: special path through a merge/finalize thunk that records the
     merged size.
4. Debug builds can dump `Enroll_Skeleton_%02d` / `Enroll_Orininal_%02d`
   per frame (`EnrollmentCount=[%d], FSize=[%d]`) — supporting the
   interpretation that the **template retains a pooled sequence of per-frame
   features**, rather than only a fused single template. The comparison with
   this driver's 12-frame gallery is structural, not format or policy equivalence.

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

| Windows behavior | This driver today | Assessment |
|---|---|---|
| Target 10/16 frames (model default + registry) | Fixed 12 (`EGIS0575_ENROLL_FRAMES`) | Keeping 12 is a local policy choice, not a port of Windows configuration |
| Per-frame extraction quality gate (iResult + RejectDetail) | Default Stage-2 NBIS gate (grain/ridge/minutiae, stretch); v5 engine extraction runs only after it passes. Explicit `EGIS0575_ENGINE_QUALITY=shadow/native` adds native model-5 observation/experimental replacement | Both have per-frame gates, but synthetic DLL agreement is not real-device quality or liveness acceptance |
| **HIGHLY_SIMILARITY: not pooled, but CurrentEnrollNum+1** (the path observed in §3) | Legacy uses a local `egis0575_m_score` gate plus exact deduplication; v5 uses a local descriptor-overlap gate; neither pools a rejection nor advances the stage | Local same-spot approximations only; counting differs from Windows, and the full HIGHLY_SIMILARITY / REDUNDANT policy is not reproduced |
| Variable-length enrollment (MIN/MAX + MAX_TRY) | Fixed 12 stages; four consecutive rejected candidates end enrollment | libfprint provides `fpi_device_set_nr_enroll_stages()`; dynamic-stage behavior in fprintd/frontends still needs validation. This is neither a static framework restriction nor equivalent to Windows' total-attempt cap |
| Template retains pooled per-frame features | 12-frame feature gallery | Structural analogy only, not identical template formats or policies |
| Storage capacity check before commit | managed by fprintd | N/A |
| Verification-time template feedback (169959-B 'AE' blob) | Legacy/v3 has an in-process memory approximation (default **OFF**, enabled only by exact `EGIS0575_VERIFY_FEEDBACK=1`); v5 does not use it, and the encrypted disk-persisted blob is not ported | Not a complete Windows feedback port; a resident fprintd is not recommended for unvalidated feedback, see comparison §6 |
| Registry-tunable 20-parameter surface | A subset of driver env vars | The full Windows configuration and enrollment policy surface is not reproduced |

### 6.1 Current candidate admission and failure boundaries

By default both paths first pass the Stage-2 NBIS gate and retain **12 stages,
keeping at each stage the first candidate that passes that path's quality,
deduplication, and any required serialization checks**. Explicit
`EGIS0575_ENGINE_QUALITY=native` replaces Stage-2 with native model-5 class 3
for v5 only; `shadow` observes without changing admission. Both default off.
Limited local v5 shadow checks included successful matches with classes other
than 3, exposing a known applicability gap for strict native gating; the
Windows caller predicate in §3 is not a proven explanation of real-input
divergence. See [local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)
for the scope and outcomes, not a shadow accuracy or Windows-parity claim.
No composite quality rank, best-of-multiple-candidates selection, or replacement
of accepted frames is enabled. The diagnostics do not change the default rules
or thresholds.

- **Legacy / v3**: compares against enrolled frames with `egis0575_m_score`,
  using a default similarity gate of 650. `EGIS0575_ENROLL_SIM_THRESHOLD`
  tunes it; 0 disables only this score gate. A separate order-insensitive
  exact-duplicate check compares feature positions, orientations, and
  descriptors, and still rejects exact repeats when the score gate is off.
  Feature counts outside the allowed range are also rejected.
- **Engine / v5**: uses a local translation-bucket descriptor-overlap score:
  nearest neighbors within the Hamming budget vote by displacement, with
  `128 - Hamming distance` summed per bucket. The gate is fixed at 650.
  This is not the legacy score: the shared numeric value does not imply
  calibration to the same scale, and the legacy environment variable does
  not control the v5 gate. There is no separate exact-duplicate check in v5.
  Extraction failure, too few features, and candidate payload serialization
  failure also reject the candidate.
- **Consecutive-rejection budget**: legacy's
  `EGIS0575_ENROLL_SIM_MAX_REJECTS` and v5's `EGIS0575_ENGINE_MAX_REJECTS`
  are local limits of 4. A rejected post-Stage-2 candidate is neither pooled
  nor counted as a completed stage. The first three rejections report
  `FP_DEVICE_RETRY_GENERAL` through `fpi_device_enroll_progress`;
  **the fourth ends enrollment with `FP_DEVICE_ERROR_GENERAL`**, without
  relaxing a gate or forcing acceptance. Acceptance resets that path's
  consecutive-rejection counter. Stage-2 failures are polled again and do
  not consume this budget. It is therefore neither the Stage-2 evaluation
  count nor a cap on total presses for an enrollment.

**Historical calibration scope**: `enroll-sim-calibration.txt` records an
old legacy dataset of 23 presses / 130 frames: same-press p10=1889 over
312 pairs, and a maximum of 642 over 39 same-finger cross-press pairs;
650 rejected 0/39 of those cross-press pairs. These are historical,
dataset-local observations, not real FAR/FRR, proof of current matcher
security or coverage gains, or calibration of the v5 overlap score.

### 6.2 New main-implementation diagnostics (observation only)

Uniform debug lines start with `Enroll candidate:` and associate candidates
with decisions using these fields:

| Field | Meaning and limits |
|---|---|
| `action=enroll`, `path=v3/v5`, `stage` | Path and current stage (1-based, out of 12) |
| `candidate` | Stage-2 evaluation count for the current stage, including Stage-2 failures retried by polling; not an independent-press count or the consecutive-rejection budget |
| `reason` | `stage2-reject`, `features-low`, `features-high`, `exact-duplicate`, `same-spot`, `engine-extract-failed`, `serialize-failed`, or `accept`; applicable to the actual path, not a claim that both paths have every rejection branch |
| `stage2`, `grain`, `ridge`, `minutiae`, `stretch` | Stage-2 outcome (`accept/retry`), grain percentage, ridge-pixel count, NBIS minutiae count, and p5..p99 stretch endpoints; not a DLL-native quality verdict |
| `features`, `binarize` | Candidate feature count and, where applicable, engine binarize status; -1 means unavailable or not applicable, not zero features or binarization failure |
| `similarity`, `threshold`, `pairs`, `matched_stage` | Path-specific overlap score, gate, associated pair count, and recorded overlapping/duplicate stage (1-based; 0 means no match recorded); zero values before evaluation do not establish candidate independence, and v3/v5 scores are not directly comparable |
| `rejects` | Current path's consecutive-rejection count / limit 4; reset on acceptance and not incremented by `stage2-reject` |

`features-high` and `exact-duplicate` are legacy-branch reasons;
`engine-extract-failed` and `serialize-failed` are engine-branch reasons.
The v5 score and pairs come from the same highest-scoring translation
bucket, taking the highest score across enrolled frames. The `binarize`
status is observational, not a new quality gate. `accept` is logged after
the rejection budget is reset and means admission under the current rules,
not the best-quality candidate among all observations. This diagnostic dumps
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
  `libfprint/libfprint/drivers/egis0575.c`, specifically
  `enroll_frame_is_usable`, `engine_prepare_enroll_candidate`,
  `engine_similarity`, `enroll_reject_candidate`, `enroll_observe_stage2`,
  and `log_enroll_candidate`.
- Dynamic enrollment-stage API: `fpi_device_set_nr_enroll_stages()` in
  `libfprint/libfprint/fpi-device.c`; historical legacy dataset scope:
  [enroll-sim-calibration.txt](enroll-sim-calibration.txt).
