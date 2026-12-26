# libfprint-egis0575 — the EgisTec EH575 (1c7a:0575) Linux fingerprint driver

> [中文版](README.md)
>
> **SECURITY / 安全: historical false acceptance reported.** A historical local
> build (`0.2.2-1.1`) reported `fprintd verify-match` with a different/un-enrolled
> finger; the exact cause is unproven. Do not rely on unvalidated builds as your
> sole authentication method — retain a password or another authentication method.
> This supersedes earlier desktop/KDE-grade or “security verified” claims. The
> published release is **`0.2.5-1` (tag `egis0575-v0.2.5`)**, without independent
> post-install hardware or identity-labeled FAR/FRR security acceptance; historical
> local check records live in
> [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks).
> Re-enrollment is not proof of safety, and historical statistics do not apply to
> the new preprocessing/matcher.

This project develops a Linux driver for the EgisTec EH575 fingerprint sensor
(found in the Acer SFX14-41G and similar machines). The source ships in this
repository (the `libfprint/` subtree carrying the full upstream history);
reverse-engineering research and engineering decisions are documented in docs/.
The goal is a driver submittable to
[libfprint upstream](https://gitlab.freedesktop.org/libfprint/libfprint), not a
claim that secure desktop unlock has already been achieved.

## 0.2.5 update summary

The published release is **`0.2.5-1`** (tag **`egis0575-v0.2.5`**); below are the
implementation changes, without independent post-install hardware/security acceptance:

- **Model-5 input and templates**: new enrollment defaults to 103×52 warm-background
  signed-centered input. Version-6 `(yyaay)` templates store the `raw`/`centered`
  tag, and verification follows that stored policy. Historical v5 (raw) and
  legacy/v3 remain readable without automatic migration, deletion, or required
  re-enrollment of readable templates. **Downgrading to `0.2.3` may make new v6
  templates unreadable.**
- **Enrollment pool and finalization**: 10 samples by default, configurable within
  8..20 through `EGIS0575_ENGINE_SAMPLES`. Highly similar candidates that pass
  engine extraction and serialization remain pooled and advance progress. The
  target pool runs through directed pool, priority/merge/finalize and stores merged
  feature groups.
- **Image performance**: optimize 3×3 median computation and two-row buffering,
  stretch lookup, and histogram-based ridge statistics; quality classification and
  feature extraction reuse engine input. Synthetic pixel/statistics equivalence
  tests do not establish an on-hardware speedup.
- **Verification and lifecycle**: compute each probe/gallery pair once and reuse
  results for early exit, final verdict and logs. Fix first-touch readiness,
  `finger-needed`/`finger-present`, retry and shutdown cleanup. Default 250 ms
  settling, the 6-probe cap and the same-pair **660 score / 5 votes** gate remain.
- **Valid stored groups**: v5/v6 gallery parsing accepts **5** or more feature records
  to support valid merged groups; live candidate/probe quality still requires
  **11**, and verification still requires **660/5**. Size, channel, length,
  coordinate and orientation checks remain; this is not a lower live-admission gate.
- **Two included, default-off experiments**: `EGIS0575_ENROLL_SELECT=1` affects only
  future v5 enrollment; `EGIS0575_ADAPTIVE_SETTLE=1` applies only to v5 verify, with
  any nonempty fixed `EGIS0575_FINGER_SETTLE_MS` taking precedence. Rescue,
  native/shadow, AGC, feedback and second chance also default off. This is not
  complete Windows parity or completed security acceptance.

## Local adaptation development (unreleased)

The development branch adds Windows 3.7.2.1 adaptation groundwork and code
refactoring. **These changes are not in the published 0.2.5 packages** and have
not been system-installed or validated against real USB hardware:

- **Driver layout & refactoring**: all EH575 sources live under
  `libfprint/libfprint/drivers/egis0575/`; USB packet tables moved to
  `egis0575-packets.h`; template packing/validation, NBIS Stage-2, and 0600
  biometric debug dumps split into `egis0575-{template,stage2,debug}.{c,h}`;
  shared offline preprocessing helpers consolidated into header-only
  `egis0575-preprocess-internal.h`. `libfprint-2.so` exports zero `egis` symbols.
- **ACK, `fill_mean`, and VDM calibration metadata**: validate confirmed ACK
  lengths, `SIGE`, and the success byte before advancing calibration (raw 64/72
  data and unconfirmed 97/71 fields are excluded; shutdown remains best-effort);
  track VDM-only provenance and data/upload generations separately, and capture
  `resp[9]` from the already-sent `CAL_PHASE_3[0]` (`62 67 03`) reply as
  `calib[0x14FA]` (`fill_mean`) with zero extra USB traffic. Tests include complete
  Linux 60/61 replies. See [calibration evidence](docs/eh575-calibration-evidence.md)
  for the remaining keys and limits of the comparison.
- **[Experimental v7](docs/eh575-runtime.md)** (off by default): set
  `EGIS0575_ENGINE_INPUT=profile-308` or `profile-180` for isolated test enrollments.
  Each action builds an in-memory bad-pixel mask from three idle reads. The driver
  selects one exposure using AD80, applies the NBIS gate, repairs pixels and flips
  the image vertically. The geometry is stored in the template. Older drivers
  cannot verify v7. `EGIS0575_ALLOW_V7=1` permits verification without changing
  the enrollment default. Do not replace a working login template with v7.
- **Enrollment and power management**: `EGIS0575_ENROLL_DIVERSITY=1` requests
  a retry for repeated positions. Device removal cancels pending transfers and
  allows cleanup even during suspend. Resume on actual hardware and [multi-model
  acceptance](docs/eh575-acceptance.md) still need testing.
- **Idle background**: warm-up still requires three consecutive qualifying frames.
  The driver averages the first four accepted idle frames per pixel, then tracks
  drift with a 1/4-weight exponential moving average. This changes `centered`
  pixel values. The effect on recognition still needs hardware testing.
- **New enrollments**: [PR #7](https://github.com/cosct/libfprint-egis0575/pull/7)
  filters out-of-bounds coordinates and invalid angles before storage and drops
  groups with fewer than five valid features. Existing templates stay untouched.
- **Offline replay**: `make -C tools check` uses synthetic data only. The
  `egis0575-replay` tool omits NBIS Stage-2 and supports `--compare-geometry`
  without a template. `egis0575-replay-nbis` adds the actual v7 NBIS gate.
  Background averaging is built into v7 and opt-in via
  `--bg-avg` for older templates. Keep frames,
  templates and session records private.
- **180×91 geometry & mixed-size guard**: the experimental engine APIs support
  both 308×154 and direct 180×91 extraction, reject mixed sizes across extract,
  match, and finalize, and provide standalone inversion/vertical-flip stages
  without changing existing 308×154 runtime templates.
- **Standalone offline preprocessing modules (none called by the default driver)**:
  - `egis0575-preprocess.c`: three-frame bad-pixel mask basic gate, `85D0` 6-byte
    `0x26` detect-grid bad-pixel avoidance (`egis0575_p_adjust_detect_grid`),
    explicit mask/`fill_mean` statistics and byte-minimum subtraction, integer
    offset/Otsu/gain/contrast, and inversion.
  - `egis0575-preprocess-corners.c`: standalone 160×80 coherence corner normalization.
  - `egis0575-preprocess-repair.c`: direction, interpolation, and immediate per-pixel
    updates (5357 B full mask and read-only 5356 B calibrated host wrapper with
    explicit padding; 56 controlled comparisons cover the target B848 entry).
  - `egis0575-preprocess-quality.c`: 144×80 `AD80` quality model (18/18 exact DLL/C
    agreement) and `78B4` VDM finger-presence gate (`quality > 185`).
  - `egis0575-preprocess-select.c`: `154E8` ridge/percentage detector (36/36 exact
    DLL/C agreement) and `A55C`/`A30C` offline multi-frame selection state machine.
  - `egis0575-preprocess-profile.c`: `CAPTURE_SELECTED` vs `BOOT` single-frame
    transforms (both external-quality and self-contained measured AD80 entries).
- **Offline verification summary**: ordinary and ASan/UBSan `unit-tests` both pass
  **13/13** (including all 10 EH575 suites with explicit leak detection). Real
  3.7.2.1 UMDF DLL machine-code differential checks pass **789 base/corner/repair
  DLL fixtures (769 C targets)**, **18/18 AD80**, **36/36 154E8**, and **24/24
  hybrid profiles** (plus 3/3 self-contained measured controls). Existing
  templates, default input, live feature minimum 11, and the `660/5` match gate
  remain unchanged. See the [adaptation boundary](docs/optimization-plan.md#本地适配基础开发分支未发布).

## Install

- **Arch**: `yay -S libfprint-egis0575` (the AUR package and this repo
  share the name and the source)
- **Debian / Fedora**: [GitHub Releases](https://github.com/cosct/libfprint-egis0575/releases)
  carry `.deb` and `.rpm` artifacts (built automatically per `egis0575-v*` tag).
  Current Debian packaging includes the `1:` epoch in `Version` and the
  `Provides` version, but not in the `.deb` filename
- **Local development**: `makepkg -f -i` (root PKGBUILD, builds from the
  working tree)
- **Template upgrade/downgrade boundary**: v0.2.0 once lost orientation data.
  New 0.2.5 engine templates use **v6**, while historical **engine/v5 (raw)** and
  **legacy/v3** remain readable. **Downgrading to `0.2.3` may make new v6 templates
  unreadable.** Upgrading requires no automatic migration, deletion or re-enrollment
  of readable templates, and does not read users' raw fingerprint data. Old v1/v2
  still lack preprocessing tags and return `DATA_INVALID`. Only if the user decides
  to replace an unreadable old enrollment should they manually delete it (e.g.
  `fprintd-delete`) and re-enroll; that does not establish that false acceptance is fixed.

### Ubuntu 26.04: dependencies and container installation checks

**Choose the `.deb` for the distribution; do not mix binary artifacts:**

- **Debian**: download and install the generic package without the `ubuntu26.04`
  suffix; it depends on `libgusb2`.
- **Ubuntu 26.04**: download and install only the Ubuntu 26.04 native-built suffix
  package, depending on `libgusb2a`, not the generic Debian package. The target file is
  `libfprint-egis0575_1.94.100+egis0575.0.2.5-1ubuntu26.04_amd64.deb`, with package
  version `1:1.94.100+egis0575.0.2.5-1ubuntu26.04`. The native package passed the
  software installation and runtime-linkage gate in
  [CI 50134618452](https://github.com/cosct/libfprint-egis0575/actions/runs/50134618452).

In real [CI 50127761253](https://github.com/cosct/libfprint-egis0575/actions/runs/50127761253),
the bookworm-built generic package passed Ubuntu 26.04 installation, system-library
replacement and fprintd/PAM preservation, but `ldd -r` reported **7 missing
`LIBGUSB_0.1.0` versioned symbols**. This establishes an ABI mismatch between that
generic binary and Ubuntu's `libgusb2a`. Sharing the `libgusb.so.2` SONAME does
**not make `libgusb2 | libgusb2a` interchangeable dependencies**. Native Ubuntu
compatibility needs separate verification; changing dependencies or a version
suffix does not establish success. **Do not add Debian repositories or mix in
Debian's old `libgusb2`.** The package retains `Conflicts: libfprint-2-2` to replace
the system library, not to remove `fprintd` or `libpam-fprintd`. Stop if APT
simulation plans to remove either package.

The [container installation gate](packaging/deb/test-ubuntu-install.sh) is only for
a disposable `ubuntu:26.04` container. It requires Ubuntu `VERSION_ID=26.04`,
`/.dockerenv` and uid 0. Before any APT operation it also requires a package Version
ending in `ubuntu26.04` and Depends explicitly requiring `libgusb2a`, with no
`libgusb2` or a libgusb alternative. A wrong or merely renamed generic package
fails immediately. Mount the script and one `.deb` read-only; do not expose USB,
D-Bus or fingerprint storage. Run inside that container, **not on the host**:

```sh
sh packaging/deb/test-ubuntu-install.sh \
  /absolute/path/to/libfprint-egis0575_1.94.100+egis0575.0.2.5-1ubuntu26.04_amd64.deb
```

Checks cover native Ubuntu dependency simulation and installation, `apt-get check`,
the driver version, system-library replacement, native `libgusb2a` availability,
preservation of fprintd/PAM packages and versions, unchanged PAM configuration
hashes, `ldd -r`, basic `RTLD_NOW` loading and `LD_BIND_NOW=1 fprintd --help`.
Failures retain diagnostic output; the checks do not start verification or capture.
The native-package check above passed installation, fprintd/PAM retention and runtime
linkage. In that 0.2.5 release CI run, native unit tests passed 6 groups and skipped `fpi-assembling`
because its optional Cairo development dependency was absent; all four EH575 groups at that release ran.
These results do not establish full ABI, physical USB or security acceptance.
[Issue #4](https://github.com/cosct/libfprint-egis0575/issues/4) reported capture
working after mixing in the old library, followed by the USB sensor disappearing.
That remains a separate, unattributed and unresolved issue: neither attribution
to the above ABI mismatch nor a USB fix through native rebuilding or dependency
changes has been established.

## Using the sensor to unlock

Keep your finger off the sensor during startup and automatic recovery. After
three consecutive usable idle frames, the driver signals readiness through
`finger-needed`. Place your finger flat on the sensor and hold it still until
you get a result. `finger-present` becomes true when the driver detects contact.

- For `verify-too-fast`, hold your finger a little longer on the next try.
  The default settling time is 250 ms.
- For `verify-remove-and-retry`, lift your finger completely and wait for the
  sensor to be ready again.

The prompts you see depend on fprintd and your lock screen. Keep a password
or another authentication method available.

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
- **0.2.5-1 and historical local checks**: implementation changes for 0.2.5-1
  are summarized above with full synthetic regression coverage, but independent
  post-install hardware and identity-labeled FAR/FRR acceptance remain incomplete.
  Earlier limited local checks (including historical `build-check`, shadow, and
  rescue-ON observations and their bounds) live in
  [local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks);
  they do not extrapolate to legacy/v3, other machines, or complete Windows parity.
  Rescue, shadow/native, AGC, feedback, second chance, selection, and adaptive
  settling all default off.

### Existing hardening and 0.2.5 implementation boundary (no independent post-install hardware acceptance)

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
  and other nonempty values warn and use v5. New templates use version 6 `(yyaay)`;
  the second byte records the `raw`/`centered` input policy. Historical version 5
  `(yaay)` templates are read as raw. New v5 enrollment defaults to centered input
  and 10 samples; `EGIS0575_ENGINE_INPUT=raw|centered` provides a controlled A/B,
  and `EGIS0575_ENGINE_SAMPLES` can override the target within 8..20. Once the
  target is reached, the driver runs the pinned-DLL-tested directed pool,
  priority/merge, and finalize path and stores the resulting feature groups. A
  candidate that passes engine extraction and serialization but is highly similar
  remains pooled and advances progress. Verification always dispatches by stored
  template type, not this variable. Existing templates are never automatically
  converted, migrated, or deleted, and there is no automatic fallback between the
  two paths. V5 does not use the legacy 335/150, feedback, or second-chance rules.
  Any valid probe/gallery pair meeting `votes >= 5 && score >= 660` succeeds
  immediately; otherwise at most 6 probes are collected. An opened press turn
  finalizes on lift or when a frame callback detects the 1400 ms turn timeout:
  valid probes without a passing pair (including zero/low votes) mean `NO_MATCH`;
  no valid probe means `RETRY`. Untouched idle verify keeps waiting; 1400 ms is
  not a whole-action deadline. Rescue uses explicitly retained live probe images
  only, never serializes them, and remains compatible with existing v5 payloads.
  The complete WinBio `REDUNDANT_*`, total-attempt, and AE/feedback persistence
  behavior is still not fully ported. The v5 `attempts`/`pooled` log fields are Linux
  diagnostics, not a claimed Windows `MAX_ENROLL_TRY`/`CurrentEnrollNum` mapping.
- **Synthetic regression results**: the current branch runs 10 EH575 unit suites
  (`egis0575`, `egis0575-matcher`, `egis0575-engine`, `egis0575-quality`, and 6
  offline preprocessing suites `egis0575-preprocess*`; published 0.2.5 carries the
  first 4), plus `make -C tools check` and Python `egis_matcher.py --self-test`,
  passing both ordinary and ASan/UBSan + explicit leak detection. These use
  synthetic features and frames only, not hardware presses, user templates, or a
  FAR proof. Historical real-frame offline pairs are not current hardware
  acceptance or security calibration. The 250 ms settle window and default-off AGC
  stay unchanged.

## Documentation map

Find the section by question (the bilingual master index lives in
[docs/README.md](docs/README.md)):

| Question | Where |
|---|---|
| What an install/build depends on | this page: [Repository layout](#repository-layout) · [Reproducing the research workflow](#reproducing-the-research-workflow) |
| Wire protocol & command semantics (CET300 set, init sequences, open items) | [protocol §2](docs/protocol.en.md#2-command-and-response-format) · [§4](docs/protocol.en.md#4-initialization-sequences) · [§10](docs/protocol.en.md#10-not-yet-reverse-engineered) |
| Why swipe / NCC / Bozorth3 / SigFM all fail | [comparison §5](docs/comparison.en.md#5-matcher-experiment-history-why-seven-schemes-all-failed-2026-09-12) |
| Where the matcher comes from; coefficient extraction & validation | [windows-engine-tables](docs/windows-engine-tables.en.md) · [comparison §6](docs/comparison.en.md#6-the-windows-engine-port-the-endgame) |
| Windows engine & preprocessing port and offline oracle evidence | [windows-engine-pipeline.md](docs/windows-engine-pipeline.md) (Chinese) |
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
meson setup build-check libfprint
meson compile -C build-check
# Full unit tests in a normal development environment (includes all 10 EH575 suites)
meson test -C build-check --no-rebuild --suite=unit-tests --print-errorlogs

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
- `EGIS0575_ENGINE_INPUT=raw|centered` — affects future v5 enrollment only;
  `centered` is the default and uses warm-background signed-centered 103×52 input.
  New templates record the policy; historical version-5 `(yaay)` templates are read
  as raw. Changing this variable does not convert existing templates.
- `EGIS0575_ENGINE_SAMPLES=8..20` — v5 enrollment target, default 10. The model-5
  DLL default and WinBio 8..20 range have synthetic pool/finalize coverage; the full
  WinBio registry and total-attempt policy are not ported.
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
- `EGIS0575_FINGER_SETTLE_MS` — fixed settling time, 250 ms by default. Any
  nonempty value disables adaptive settling.
- `EGIS0575_ADAPTIVE_SETTLE=1` — v5 verification, including existing templates.
  With at least 3 stable frames spanning 80 ms or more, the driver can run one
  early quality check as soon as 150 ms after detecting contact. If there is
  no match and contact continues, normal checks resume at 250 ms. A usable
  early probe counts toward the 6-probe limit. The same pair still needs at
  least 5 votes and a score of 660. Leave `EGIS0575_FINGER_SETTLE_MS` unset.
- `EGIS0575_ENROLL_SELECT=1` — new v5 enrollments only. Starting with the first
  frame to pass the quality gate, consider up to 3 frames per press and prefer
  wider coverage by usable features. Selection ends early on a confirmed lift
  or when frame processing detects that the 180 ms window has elapsed. This
  can add enrollment time. Each press advances at most one stage. Existing
  templates are unchanged. See [candidate admission](docs/windows-enrollment.en.md#61-current-candidate-admission-and-failure-boundaries).

  Both v5 experiments are Linux policies. Each defaults off and requires an
  exact `1`. Synthetic tests cover selection, template readback and early
  verification. Unlock latency and false rejection and acceptance rates still
  need hardware measurements.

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

- **Fingerprint sensor missing from `lsusb` or completely unresponsive**:
  save your work, restart, then check `lsusb -d 1c7a:0575`. An SF314-510G
  user reported that a restart restored the sensor in
  [Issue #4](https://github.com/cosct/libfprint-egis0575/issues/4#issuecomment-7912823129).
  If the sensor is still missing, follow your model's instructions for a
  full power drain. On the machine in [protocol §8 item 7](docs/protocol.en.md),
  recovery required shutting down, unplugging the charger, holding the power
  button for 15–30 seconds, then booting. That incident also affected a
  Logitech receiver on the same xHCI controller. Recurrence protection is built in from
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
          drivers/egis0575/ driver and offline preprocessing modules, LGPL-2.1+);
          build dirs build-*/ and builddir/ are not committed
scripts/  Test and data-collection tooling (probe / capture / analysis /
          calibration)
tools/    Evaluation & oracle utilities (egis0575-matcher-test /
          egis0575-feedback-eval / eval_bz3 — three C tools built via make;
          hwpoll.py, egis0575-engine-oracle.py and
          egis0575-preprocess-oracle.py are Python scripts)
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
