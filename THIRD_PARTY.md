# Third-Party Components & Upstream Sources

This document lists the upstream and third-party open-source projects that **VeraDroid Mini** is derived from, integrates with, or bundles into binary release packages, together with their licences and source repositories.

VeraDroid Mini's own source code is licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE). This repository contains **source code only**; prebuilt ARM binaries, APKs, kernel modules, font files, and Android system images are excluded.

## Summary Table

| Component | Role in VeraDroid Mini | Licence | Upstream Repository / Source |
|---|---|---|---|
| **VeraDroid (Mainline)** | Upstream host runtime, EPD renderer (`veradroid-epd`), touch/key bridge (`veradroid-input`, `vdbtkeys`, `vdkaf`), AOSP 7.1.1 device tree & kernel module build recipes | GPL-3.0-or-later | https://github.com/xyc0677/veradroid |
| **FBInk** | E-ink framebuffer library & CLI (`fbink`, statically linked into `veradroid-epd` for splash, waveform & partial refresh) | GPL-3.0-or-later | https://github.com/NiLuJe/FBInk |
| **slirp4netns** | Rootless user-mode networking for the Android container (unmodified static ARM binary; includes `libslirp`, BSD-3-Clause) | GPL-2.0-or-later | https://github.com/rootless-containers/slirp4netns |
| **e2fsprogs** | Filesystem check & resize utilities (`e2fsck`, `resize2fs`; unmodified static build) | GPL-2.0-only (libs LGPL-2.1 / BSD / MIT) | https://e2fsprogs.sourceforge.net/ |
| **AOSP (`android-7.1.1_r61`)** | Micro-AOSP system image, ART runtime, and framework base (trimmed by `builder/mk-mini-rootfs.sh` and `android/patches/`) | Apache-2.0 and component licences | https://source.android.com/ |
| **Linux binder driver** | External binder/uinput/tun kernel modules for legacy Kindle 3.0 / 4.1 kernels (built on demand, not stored in repo) | GPL-2.0-only | https://android.googlesource.com/kernel/common |
| **glibc & libgcc** | C standard library and GCC runtime statically linked into cross-compiled host binaries | LGPL-2.1-or-later / GPL-3.0-or-later + GCC Runtime Library Exception | https://www.gnu.org/software/libc/ |
| **LXGW WenKai (霞鹜文楷)** | Optional CJK reading/UI font bundled in release packages (`OFL.txt` distributed alongside) | SIL OFL 1.1 | https://github.com/lxgw/LxgwWenKai |
| **Noto Sans CJK SC & Roboto Bold** | Source fonts used to rasterise 1-bit status/badge glyphs compiled into `veradroid-epd` | SIL OFL 1.1 / Apache-2.0 | https://github.com/notofonts/noto-cjk <br> https://github.com/googlefonts/roboto-2 |
| **Mozilla CA Certificate Bundle** | Up-to-date root CA certificates bundled at `host/boot/cacert.pem` (113 certs incl. ISRG Root X1) for strict TLS verification and `/system/etc/security/cacerts` | MPL-2.0 | https://curl.se/docs/caextract.html |
| **SQLite (3.55.0 amalgamation)** | Vendored in `tools/minipanel/third_party/sqlite/`; replaces hand-rolled B-tree/WAL scanner in `vdminipanel` for safe WeRead DB reads | Public Domain (Blessing) | https://www.sqlite.org/ |
| **B-Con/crypto-algorithms (SHA-256)** | Vendored in `tools/minipanel/third_party/crypto/`; replaces hand-rolled SHA-256 for Glide cache key lookup | Public Domain | https://github.com/B-Con/crypto-algorithms |
| **nothings/stb (`stb_image.h`, `stb_image_write.h`)** | Vendored in `tools/minipanel/third_party/stb/` inside isolated `stb_impl.c`; image probing, grayscale decode & PNG encode for `vdminipanel` | Public Domain / MIT | https://github.com/nothings/stb |
| **lz4 (`v1.12.0`)** | Vendored in `tools/kmod/zram-lz4/third_party/lz4/`; freestanding wrapper for legacy Kindle 3.0.35 / 3.10.53 `zram.ko` | BSD-2-Clause | https://github.com/lz4/lz4 |
| **rust-minisign-verify (`v0.3.2`)** | Vendored in `tools/vdd/third_party/minisign-verify/` (0 external deps); powers `vdd verify` offline OTA signature verification | MIT | https://github.com/jedisct1/rust-minisign-verify |
| **vmtouch (algorithm reference)** | `tools/vdprefetch.c` adopts the `mmap()` + `mincore()` + safe `pread()` residency-check pattern (no background `mlock` daemon) | BSD-3-Clause (reference only) | https://github.com/hoytech/vmtouch |
| **earlyoom (algorithm reference)** | `tools/vdd/src/earlyoom.rs` adopts dual RAM+swap threshold scoring logic for watchdog OOM decisions | MIT (reference only) | https://github.com/rfjakob/earlyoom |
| **KUAL** | Kindle Unified Application Launcher extension manifest format (`installer/kual/`) | MIT / MobileRead Community | https://www.mobileread.com/forums/showthread.php?t=203326 |

## Notes & Disclaimers

1. **Relationship to VeraDroid Mainline**: VeraDroid Mini shares the core container architecture, EPD display pipeline, and AOSP 7.1.1 base with [VeraDroid](https://github.com/xyc0677/veradroid), stripped down and tuned specifically for standalone single-app reading on 256 MB / 512 MB / 1 GB Kindle devices.
2. **No Proprietary Firmware or APKs**: Neither this repository nor official VeraDroid Mini source archives include Amazon Kindle firmware, proprietary drivers, or third-party Android APKs (such as WeRead / 微信读书). Users install their preferred reading application separately.
3. **Corresponding Source**: For any GPL/LGPL component distributed in binary release tarballs (`veradroid-mini-legacy`, `veradroid-mini-k49`, `veradroid-mini-pw6`), the corresponding source is provided via this repository, the upstream [VeraDroid](https://github.com/xyc0677/veradroid) repository, and the upstream repositories listed in the table above.
4. **Out-of-Repo Host Binaries**: `host/boot/lib/framework.sh` invokes out-of-repo prebuilt `vdkaf`/`vdkaf-sf` binaries from VeraDroid mainline release tarballs; their sources live in the upstream [VeraDroid](https://github.com/xyc0677/veradroid) repository.
5. **Trademarks**: "Kindle" is a trademark of Amazon.com, Inc. or its affiliates. "Android" is a trademark of Google LLC. "WeRead" / "微信读书" is a trademark of Tencent Holdings Limited. All trademarks are used solely for descriptive identification.
