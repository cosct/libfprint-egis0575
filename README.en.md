# libfprint-egis0575 — the EgisTec EH575 (1c7a:0575) Linux fingerprint driver

> [中文版](README.md)
>
> **SECURITY / 安全: historical false acceptance reported.** A user reported
> `fprintd verify-match` with a different/un-enrolled finger on local `0.2.2-1.1`.
> The exact cause is unproven; treat that build as unsafe. Retain a password or
> another authentication method. This supersedes earlier desktop/KDE-grade or
> “security verified” claims. The `0.2.2-10` installation recorded during these
> checks is a test-host snapshot, not a statement about readers' installed versions.
> The `0.2.3` changes and are not system-installed
> on that test host; its system library and PAM are untouched. Limited local
> build-check tests with a newly enrolled independent v5 template have completed;
> see [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks).
> Acceptance remains incomplete. Neither re-enrollment nor these small checks
> establish safety or FAR/FRR; historical statistics do not apply to the new
> preprocessing/matcher.

This project develops a Linux driver for the EgisTec EH575 fingerprint sensor
(found in the Acer SFX14-41G and similar machines). The source ships in this
repository (the `libfprint/` subtree carrying the full upstream history);
reverse-engineering research and engineering decisions are documented in docs/.
The goal is a driver submittable to
[libfprint upstream](https://gitlab.freedesktop.org/libfprint/libfprint), not a
claim that secure desktop unlock has already been achieved.

## Install

- **Arch**: `yay -S libfprint-egis0575` (the AUR package and this repo
  share the name and the source)
- **Debian / Fedora**: [GitHub Releases](https://github.com/cosct/libfprint-egis0575/releases)
  carry `.deb` and `.rpm` artifacts (built automatically per `egis0575-v*` tag).
  Current Debian packaging includes the `1:` epoch in `Version` and the
  `Provides` version, but not in the `.deb` filename
- **Local development**: `makepkg -f -i` (root PKGBUILD, builds from the
  working tree)
- **Template upgrade boundary**: v0.2.0 once lost orientation data; current local
  templates distinguish **legacy/v3** from **engine/v5**. Old v1/v2 templates do
  not tag preprocessing semantics and are incompatible: reject with `DATA_INVALID`.
  Never auto-delete, migrate, or read users' raw fingerprint data. Only after
  the user decides should they manually delete the old enrollment (e.g.
  `fprintd-delete`) and re-enroll; this does not establish that false acceptance
  is fixed.

## Current status and historical evidence

- **Historical integration, not security acceptance**: press capture plus the
  Windows-engine port once worked through KDE/fprintd/Bitwarden polkit. The old
  single-machine 6-genuine/12-impostor FRR/FAR 0% and C-calibration 47-point
  margin (335 vs 288) apply only to that corpus and version, not the new
  pipeline/matcher or the live false-accept report. See
  [comparison §6/§9](docs/comparison.en.md#6-the-windows-engine-port-the-endgame).
- **Historical optimizations**: v0.2.1 same-spot rejection at 650 and 230/500 ms
  idle polling; later work added 120 ms active polling, 250 ms settling,
  embedded calibration recovery, and USB autosuspend protection. The old
  cross-close calibration fast path is now recovery fallback only; see
  Troubleshooting for power management.
- **0.2.3 changes; security acceptance is incomplete**:
  reciprocal unique nearest neighbors, feature-count gates, default-off
  feedback/second chance, bounded enrollment retries, background safeguards,
  the v3 boundary, the Windows extraction chain, and v5 engine payloads are
  implemented with recorded synthetic regression passes; new enrollment defaults
  to v5. The v5 matcher includes the DLL ordinary branch and an explicitly opt-in
  image-resampling rescue branch during verify; native model-5 quality is also
  available only as explicit shadow/native experiments.
  Local build-check tests used a newly enrolled independent v5 template with
  `EGIS0575_ENGINE=1` on a DMI-checked Acer Swift SFX14-41G/EH575. The baseline
  kept the default NBIS gate and rescue/native/AGC/feedback/second chance off;
  separate shadow and rescue-ON checks do not complete acceptance. See
  [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks)
  for labeled outcomes and control limitations. These are not FAR/FRR, Windows
  parity, SF314-43/-59 acceptance, or legacy/v3 validation. At the time of those
  checks the test host used `0.2.2-10`; its system library and PAM were untouched.
  The `0.2.3` changes are not system-installed on that host.

### 0.2.3 changes and evidence boundary (not system-installed on the test host)

- **Observed evidence (legacy matcher)**: with synthetic features in the actual C
  matcher, many probe points reusing one gallery feature can score **390 > 335**,
  even with second chance off. This proves a matcher-layer defect, not a complete
  NBIS+USB false-accept reproducer or the full cause of the live report.
- **Legacy/v3 matcher policy pending validation**: before clustering, keep only
  reciprocal **unique** nearest neighbors, rejecting ties in both directions.
  Both sets must contain **11..120** features. Best **335**, agreement **150**,
  and same-spot enrollment reject **650** are retained without recalibration;
  these are not the v5 verdict rules.
- Presence uses `ABS(val-bg)>15`; images use `CLAMP(128+val-bg,0,255)`, keeping
  raw values without a background and copying row-end pixels for padding.
  Warmup requires three consecutive full, nonuniform idle frames with `std<10`;
  a four-second deadline fails cleanly with a remove-finger/retry error. Even
  after four seconds, stuck-presence recovery must not absorb structured frames
  and must keep waiting for lift. For rejected low-feature/duplicate enrollment
  candidates, the first three consecutive rejections request a retry; the fourth
  fails enrollment, never forces acceptance. Stage-2 polling failures do not
  consume this candidate budget.
- Legacy/v3 feedback and second chance default **OFF**, enabled only by each explicit
  environment value `=1`. Teaching requires the **same probe** to pass strictly
  against the original `n_enrolled` frames with its own score **≥365**; another
  probe's action success cannot authorize teaching. Original enrolled frames
  remain anchors. Deduplication also rejects order-independent exact repeats, so
  a probe cannot bypass the same-placement gate just because repeated
  descriptors lower its self-score below 650. Verify logs now report the score
  of the actual passing/selected probe.
- **v3** keeps tuple `(yaa(qqyay)ay)`, with version **3** tagging the
  signed-centered pipeline, new matcher policy, and fixed default geometry.
  Reject v1/v2 with `DATA_INVALID`. Loading validates per-frame 11..120 features,
  duplicate frames (order-independent)/coordinates, orientations, and image
  bounds, preserving calibration fallback (protocol §6). The offline evaluator
  reads v3 only and likewise rejects legacy formats and invalid frames. Each new
  action still runs full reset/poll/read/reset/upload; the second corrupt read
  prefers embedded calibration, otherwise `last_session_cal`. An adopted first
  frame of all 0/FF clears caches and resumes bounded re-reads.
- **Engine/v5 is the default for new enrollment**: unset or empty `EGIS0575_ENGINE`
  selects v5; only exact `=0` selects legacy/v3, exact `=1` explicitly selects v5,
  and other nonempty values warn and use v5. It stores model-5 feature payloads in
  `(y aay)`. Verification always dispatches by stored template type, not this
  variable. Existing templates are never automatically converted, migrated, or
  deleted, and there is no automatic fallback between the two paths. V5 does not
  use the legacy 335/150, feedback, or second-chance rules.
  Any valid probe/gallery pair meeting `votes >= 5 && score >= 660` succeeds
  immediately; otherwise at most 6 probes are collected. An opened press turn
  finalizes on lift or when a frame callback detects the 1400 ms turn timeout:
  valid probes without a passing pair (including zero/low votes) mean `NO_MATCH`;
  no valid probe means `RETRY`. Untouched idle verify keeps waiting; 1400 ms is
  not a whole-action deadline. Rescue uses explicitly retained live probe images
  only, never serializes them, and remains compatible with existing v5 payloads.
  Enrollment still uses local fixed 12-stage/overlap-rejection rules, not the full
  Windows HIGHLY_SIMILARITY/REDUNDANT, frame-selection, or merge policy.
- **Synthetic regression results**: driver `egis0575`, legacy matcher
  `egis0575-matcher`, engine extraction/matcher/rescue `egis0575-engine`, native
  quality `egis0575-quality`, offline evaluator `--self-test`, and Python
  `egis_matcher.py --self-test` policy suites pass; unit suites also have recorded
  ASan/UBSan passes. These use synthetic features and frames only, not hardware
  presses, user templates, or a FAR proof. Historical real-frame offline pairs
  are not current hardware acceptance or security calibration. The 250 ms settle
  window and default-off AGC stay unchanged.

## Documentation map

Find the section by question (the bilingual master index lives in
[docs/README.md](docs/README.md)):

| Question | Where |
|---|---|
| What an install/build depends on | this page: [Repository layout](#repository-layout) · [Reproducing the research workflow](#reproducing-the-research-workflow) |
| Wire protocol & command semantics (CET300 set, init sequences, open items) | [protocol §2](docs/protocol.en.md#2-command-and-response-format) · [§4](docs/protocol.en.md#4-initialization-sequences) · [§10](docs/protocol.en.md#10-not-yet-reverse-engineered) |
| Why swipe / NCC / Bozorth3 / SigFM all fail | [comparison §5](docs/comparison.en.md#5-matcher-experiment-history-why-seven-schemes-all-failed-2026-09-12) |
| Where the matcher comes from; coefficient extraction & validation | [windows-engine-tables](docs/windows-engine-tables.en.md) · [comparison §6](docs/comparison.en.md#6-the-windows-engine-port-the-endgame) |
| How Windows does enrollment (origin of the same-spot reject) | [windows-enrollment](docs/windows-enrollment.en.md) |
| How Windows actually drives the sensor (calibration cache, duty cycle) | protocol §4C session order · §7 online behavior ([docs/protocol.en.md](docs/protocol.en.md)) |
| Stability: pitfalls, watchdogs, hang recovery | [protocol §8](docs/protocol.en.md#8-known-pitfalls-historical-hardware-observations-new-fixes-pending-validation) · [comparison §7](docs/comparison.en.md#7-stability-engineering-historical-hardware-observations-new-fixes-pending-validation) |
| How the enrollment similarity threshold was calibrated | [enroll-sim-calibration.txt](docs/enroll-sim-calibration.txt) · [calibrate-enroll-sim.py](scripts/calibrate-enroll-sim.py) |
| Optimization roadmap & completed items | [optimization-plan.md](docs/optimization-plan.md) (Chinese working doc) |

## Key findings at a glance

1. The EH575 is an **image sensor** (tiny 103×52 frames, host-side
   matching, **no dead columns**) — not match-on-chip
   ([protocol §3](docs/protocol.en.md#3-image-geometry-settled))
2. swipe+Bozorth3 (the topni1 driver) is the root cause of the poor
   accuracy; every classic matching scheme (NCC / Bozorth3 / POC / SigFM
   / orientation field) **fails** to separate same-person cross-finger
   attempts at this sensor's raw SNR
   ([comparison §5](docs/comparison.en.md#5-matcher-experiment-history-why-seven-schemes-all-failed-2026-09-12))
3. This driver = EH577's press capture architecture + topni1's calibration
   init (a hard requirement for imaging on EH575) + the Windows model-5
   extraction chain and v5 feature-record matcher. The extraction chain is
   checked against the vendor DLL; the ordinary matcher and image-resampling
   rescue have synthetic differential coverage, with rescue explicitly opt-in
   during verify. Hardware acceptance remains pending, so this is not a complete
   Windows-parity claim. See
   [windows-engine-pipeline](docs/windows-engine-pipeline.md).
4. `01 01 01 → re-run PRE_INIT` is EH575's intended error handling
   ([protocol §4B](docs/protocol.en.md#4-initialization-sequences))
5. The topni1 `FPI_DEVICE_Egis0575` typo recorded earlier was re-checked
   across that fork's whole history and **does not exist**
   ([comparison §8](docs/comparison.en.md#8-upstream-issues-found)); nothing
   to report

## Reproducing the research workflow

```bash
# 0) One-time: clone this repository and build (the driver source is
#    in-tree under libfprint/). (Needs meson>=0.62 + ninja plus dev
#    packages for glib2/libusb/libgusb/pixman/openssl/libgudev; on Arch
#    also gobject-introspection, gtk-doc and glib2-devel.)
git clone https://github.com/cosct/libfprint-egis0575 && cd libfprint-egis0575
meson setup libfprint/builddir libfprint
meson compile -C libfprint/builddir
# Driver unit tests in a normal development environment
meson test -C libfprint/builddir egis0575 --print-errorlogs

# 1) One-time: install a temporary udev rule for direct device access
#    (asks for the sudo password)
./scripts/setup-access.sh

# 2) 20 s fingerless probe: verify init stability, background warm-up,
#    and no idle-poll timeouts
./scripts/probe.sh

# 3) Collect a dataset: press as the script instructs (keep the sensor
#    empty for the first 3 s for background warm-up)
./scripts/collect-dataset.sh press-test 60

# 4) Column-activity analysis (settled: all 103 columns active, no dead
#    zone; the script is useful to re-check new machines)
python3 scripts/analyze-columns.py datasets/press-test-*/
```

Python-script dependencies are listed in `requirements.txt` (Python ≥ 3.9
+ numpy; egis_matcher.py's feature extraction and eval_sigfm need
OpenCV; hwpoll needs pyusb). This
repository (docs/scripts/tools) is licensed LGPL-2.1-or-later like the
driver (see `LICENSE`).

### Driver tunables (environment variables)

When debugging through fprintd, pass these variables to the **actual fprintd
service process loading the driver**, not just the `fprintd-enroll` client.
Use `Environment=` in a systemd service drop-in, then run
`systemctl daemon-reload` and restart the service. Check that the service
process can write the dump directories/files, including under its sandbox
restrictions. Frames, PGMs, templates, and calibration blocks contain biometric
data: **do not upload them**; share only sanitized, non-biometric diagnostics.

- `EGIS0575_ENGINE` — selects **new enrollment** only: unset or empty defaults to
  model-5 engine/v5; exact `0` selects legacy/v3, exact `1` explicitly selects v5,
  and other nonempty values warn and use v5. Verification dispatches by stored
  template type, so this variable is not required again for v5 verify, and `0`
  does not force a fallback to legacy. Templates are never automatically converted,
  migrated, or deleted; old v1/v2 still return `DATA_INVALID`, with manual deletion
  and re-enrollment only after the user decides. Limited local v5 checks do not
  complete security acceptance or validate legacy/v3; see
  [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks).
- `EGIS0575_ACTIVE_WIDTH` — default 103; this repair permits nondefault width
  only for capture experiments. Enroll/verify return `NOT_SUPPORTED`; v3/v5 use
  fixed default geometry (validation pending)
- `EGIS0575_SKIP_CALIBRATION=1` — skip calibration upload and use the
  EH577-style init (known to produce all-zero frames; A/B testing only)
- `EGIS0575_PGM_DEBUG_DIR` / `_LOG` / `_INTERVAL_MS` / `_CONTROL` — PGM
  dataset capture (in capture mode the driver keeps dumping processed
  frames and enroll/verify actions never complete — stateless probing
  only; the `_CONTROL` file can pause/resume capture)
- `EGIS0575_FRAME_DUMP_DIR` — raw 5356-byte frame dumps
- `EGIS0575_LIVE_FRAME_PATH` — live frame written to a single PGM
- `EGIS0575_VERIFY_DUMP_DIR` — dump verify-time probes and gallery
  feature counts (offline matcher analysis)
- `EGIS0575_DISABLE_STRETCH=1` — disable stretch5 contrast enhancement
- `EGIS0575_ENROLL_SIM_THRESHOLD` — legacy/v3-only enrollment same-spot reject threshold
  (default 650; 0 disables; calibration in
  [enroll-sim-calibration.txt](docs/enroll-sim-calibration.txt))
- `EGIS0575_FINGER_SETTLE_MS` — press-settle window (default 250 ms;
  smaller unlocks faster at the cost of more unstable frames; A/B knob)
- `EGIS0575_VERIFY_FEEDBACK=1` — legacy/v3 only; repair policy defaults **OFF**; only exact
  `=1` explicitly enables experimental in-memory feedback (hardware validation
  pending; not a claim about the installed version's defaults). The same probe
  must pass strictly against original `n_enrolled` frames with its own score
  ≥365; order-independent exact repeats are not learned; original enrollment
  anchors cannot be replaced, and another probe's action success cannot
  authorize learning. A resident service is not recommended for unvalidated
  feedback.
- `EGIS0575_SECOND_CHANCE=1` — legacy/v3 only; repair policy defaults **OFF**; only exact `=1`
  enables a low-vote re-match with doubled tolerances, without lowering the best
  threshold. The old 36-run replay rescuing 1 genuine with zero impostor flips
  is historical only, inapplicable to the new pipeline/matcher, and not safety
  or FAR evidence.
- `EGIS0575_ENGINE_RESCUE=1` — v5 verify only, default **OFF**; retains the live
  probe image and enables DLL-derived image-resampling/re-description rescue.
  It does not change enrollment storage or the `5 votes / 660 score` gate.
  Synthetic DLL differential coverage and limited labeled rescue-ON checks do
  not complete acceptance or prove rescue benefit: observable trigger counts
  and a same-order OFF control are unavailable, and the user stopped experiments.
  See [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks).
- `EGIS0575_ENGINE_QUALITY=shadow|native` — v5 only, default **OFF**. `shadow`
  computes the model-5 native image class without changing admission; `native`
  replaces the v5 NBIS Stage-2 gate with class `3` plus existing basic guards.
  Limited local shadow checks included successful matches with non-3 classes,
  exposing a known native-gate applicability gap, not an overall shadow accuracy
  result or a proven cause of real-input divergence. See
  [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks).
  This remains experimental quality routing, not liveness detection or FAR/FRR
  acceptance.
- `EGIS0575_AGC=1` — enable the per-frame AGC intensity loop (default
  off, experimental: port of `et5xx_fetch_dynamic_intensity`, see
  [windows-agc-threshold.en.md](docs/windows-agc-threshold.en.md).
  Telemetry rides packets already in the capture tables, so a healthy
  sensor mid-range costs zero extra traffic; adjustments only run on
  railed readings via `60 12` reads and `61 0f`/`61 12` writes)
- `EGIS0575_AGC_71=1` — with AGC enabled, also feed the measured byte
  into byte 5 of the `71` detect-mode block (default off: the live
  ~0x7f reading does not match the pcap-proven 0xb9/0xbe, provenance
  unresolved; the static 0xb9 is the verified value)
- `EGIS0575_DEBUG_MAX_FILES` — file cap for PGM/raw-frame dumps (default
  5000, ≈26 MB of raw frames; all debug sinks are written 0600 into 0700
  dirs since they hold biometric data)

## Troubleshooting

- **Fingerprint sensor vanished from the USB bus (absent from lsusb) /
  completely unresponsive**: the known failure mode of the fragile
  suspend/resume path in the firmware (incident on 2026-10-11, see
  [protocol §8 item 7](docs/protocol.en.md)). Recovery = **full cold
  start**: shut down → unplug the charger → hold the power button 15–30 s
  to drain → boot (plain reboots don't help — they never cut USB power).
  During the enumeration error storm, other USB devices on the same xHCI
  controller (e.g. a Logitech receiver) may die alongside it; they recover
  with the same cold start. Recurrence protection is built in from
  v0.2.3-3 (this package no longer marks 0575 with ID_AUTOSUSPEND);
  additionally consider a host-side TLP `USB_DENYLIST="1c7a:0575"` (if TLP
  is installed, /etc/tlp.d/*.conf) and an /etc/udev/hwdb.d/ override
  (systemd ≥262's own fingerprint hwdb carries the same marking — the
  four-layer list is in protocol §8 item 7).
- **Transport wedge / timeout storms**: `./scripts/reset-sensor.sh`
  (USBDEVFS_RESET, no root needed).

## Repository layout

```
docs/     Bilingual document index in docs/README.md (organized by topic)
libfprint/ Driver source (git subtree: full upstream libfprint history +
          the egis0575 driver, LGPL-2.1+); build dirs builddir/ are
          not committed
scripts/  Test and data-collection tooling (probe / capture / analysis /
          calibration)
tools/    Evaluation utilities (egis0575-matcher-test / egis0575-feedback-eval /
          eval_bz3 — three C tools built via make; hwpoll is a Python script)
packaging/ Release recipes: aur/PKGBUILD (canonical AUR copy) ·
          deb/build-deb.sh · rpm/libfprint-egis0575.spec — invoked by
          the release workflow on egis0575-v* tags; artifacts are
          attached to the GitHub Release and the AUR package is updated
          automatically
PKGBUILD  Local development packaging (builds from the working tree;
          the AUR version lives on AUR)
```

Intentionally not distributed here (size or privacy): `refs/` (six
third-party reference implementations — clone them yourself),
`datasets/` (raw fingerprint frames — biometric data), and `acerdrv/`
(Acer's official Windows driver — copyright EgisTec/Acer).
