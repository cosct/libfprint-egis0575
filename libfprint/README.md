# libfprint-egis0575

This directory is the in-tree `libfprint/` subtree of
[cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575),
carrying upstream [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint)
plus the **`egis0575`** driver for the **EgisTec EH575 (LighTuning,
USB 1c7a:0575)** capacitive press fingerprint sensor found in several
Acer/Wortmann machines.

- **Security notice**: a historical local build (`0.2.2-1.1`) had a reported
  false acceptance (`fprintd verify-match` with a different finger), and
  independent security / FAR / FRR acceptance is not complete. Retain a
  password or another authentication method. See the repository root
  [README.md](../README.md) / [README.en.md](../README.en.md) for current
  boundaries and installation instructions.
- **Architecture**: press-snapshot capture (103×52 frames, warm-background
  subtraction, calibration init required on EH575, Stage-2 NBIS quality gate)
  with a function-level port of the Windows model-5 extraction/matching engine
  (`libfprint/drivers/egis0575/egis0575-engine.c`, default for new v6
  enrollments; `egis0575-matcher.c` retained for legacy v3 compatibility).
  Offline Windows 3.7.2.1 preprocessing modules live alongside the driver under
  `libfprint/drivers/egis0575/` and are not called by default runtime paths.
- **Packaging**: Arch Linux (`libfprint-egis0575` on AUR), plus Debian /
  Ubuntu 26.04 native `.deb` and Fedora `.rpm` via GitHub Releases.
- **License**: LGPL-2.1-or-later, same as upstream. Contributions upstream are
  the long-term goal.

---

<div align="center">

# LibFPrint

*LibFPrint is part of the **[FPrint][Website]** project.*

<br/>

[![Button Website]][Website]
[![Button Documentation]][Documentation]

[![Button Supported]][Supported]
[![Button Unsupported]][Unsupported]

[![Button Contribute]][Contribute]
[![Button Contributors]][Contributors]

</div>

## History

**LibFPrint** was originally developed as part of an
academic project at the **[University Of Manchester]**.

It aimed to hide the differences between consumer
fingerprint scanners and provide a single uniform
API to application developers.

## Goal

The ultimate goal of the **FPrint** project is to make
fingerprint scanners widely and easily usable under
common Linux environments.

## License

`Section 6` of the license states that for compiled works that use
this library, such works must include **LibFPrint** copyright notices
alongside the copyright notices for the other parts of the work.

**LibFPrint** includes code from **NIST's** **[NBIS]** software distribution.

We include **Bozorth3** from the **[US Export Controlled]**
distribution, which we have determined to be fine
being shipped in an open source project.

## Get in *touch*

 - [IRC] - `#fprint` @ `irc.oftc.net`
 - [Matrix] - `#fprint:matrix.org` bridged to the IRC channel
 - [MailingList] - low traffic, not much used these days

<br/>

<div align="right">

[![Badge License]][License]

</div>


<!----------------------------------------------------------------------------->

[Documentation]: https://fprint.freedesktop.org/libfprint-dev/
[Contributors]: https://gitlab.freedesktop.org/libfprint/libfprint/-/graphs/master
[Unsupported]: https://gitlab.freedesktop.org/libfprint/wiki/-/wikis/Unsupported-Devices
[Supported]: https://fprint.freedesktop.org/supported-devices.html
[Website]: https://fprint.freedesktop.org/
[MailingList]: https://lists.freedesktop.org/mailman/listinfo/fprint
[IRC]: ircs://irc.oftc.net:6697/#fprint
[Matrix]: https://matrix.to/#/#fprint:matrix.org

[Contribute]: ./HACKING.md
[License]: ./COPYING

[University Of Manchester]: https://www.manchester.ac.uk/
[US Export Controlled]: https://fprint.freedesktop.org/us-export-control.html
[NBIS]: http://fingerprint.nist.gov/NBIS/index.html


<!---------------------------------[ Badges ]---------------------------------->

[Badge License]: https://img.shields.io/badge/License-LGPL2.1-015d93.svg?style=for-the-badge&labelColor=blue


<!---------------------------------[ Buttons ]--------------------------------->

[Button Documentation]: https://img.shields.io/badge/Documentation-04ACE6?style=for-the-badge&logoColor=white&logo=BookStack
[Button Contributors]: https://img.shields.io/badge/Contributors-FF4F8B?style=for-the-badge&logoColor=white&logo=ActiGraph
[Button Unsupported]: https://img.shields.io/badge/Unsupported_Devices-EF2D5E?style=for-the-badge&logoColor=white&logo=AdBlock
[Button Contribute]: https://img.shields.io/badge/Contribute-66459B?style=for-the-badge&logoColor=white&logo=Git
[Button Supported]: https://img.shields.io/badge/Supported_Devices-428813?style=for-the-badge&logoColor=white&logo=AdGuard
[Button Website]: https://img.shields.io/badge/Homepage-3B80AE?style=for-the-badge&logoColor=white&logo=freedesktopDotOrg
