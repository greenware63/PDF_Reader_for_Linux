# Third-Party Notices

**PDF Reader Workstation** itself is licensed under the **MIT License** ([`LICENSE`](LICENSE)).

This file documents the third-party software components linked by or bundled with binary distributions of PDF Reader Workstation. All license names and copyright statements below were verified directly from the upstream package `LICENSE`/`licenses/` files and platform documentation.

---

## 1. Qt 6 Framework (`Qt6::Core`, `Qt6::Gui`, `Qt6::Widgets`, `Qt6::Network`, `Qt6::PrintSupport`)

- **Copyright:** The Qt Company Ltd.
- **License:** GNU Lesser General Public License v3.0 (`LGPL-3.0`, or GPL-2.0/GPL-3.0 where applicable, as documented in Qt's upstream packaging notices).
- **Linking Model:** **Dynamically linked** (`libQt6Core.so.6`, `libQt6Gui.so.6`, `libQt6Widgets.so.6`, `libQt6Network.so.6`, `libQt6PrintSupport.so.6`). In the Flatpak distribution, Qt 6 shared libraries are provided dynamically by the `org.kde.Platform` (`6.10`) runtime, allowing end users to modify or replace the Qt libraries in accordance with LGPL-3.0.

---

## 2. PDFium and `bblanchon/pdfium-binaries` (`chromium/8100`)

Only the isolated child worker process (`pdf_worker`) links PDFium (`libpdfium.so`).

### `bblanchon/pdfium-binaries` Package
- **Version:** `chromium/8100` (`MAJOR=157`, `MINOR=0`, `BUILD=8100`, `PATCH=0`)
- **Archives (`CMakeLists.txt` SHA-256 verified):**
  - `pdfium-linux-x64.tgz` (`1c1894a12d4d96ee01400c3874444126254180c5c7d2ab628576b67f8120320a`)
  - `pdfium-win-x64.tgz` (`51621bcc1d9be9ea448f4b84b0516862b928e3968d3fca899af1a6d6e2848d6d`, development builds only)
- **Packaging License:** MIT License (`Copyright 2014-2025 Benoit Blanchon`).

### Upstream PDFium & Statically Bundled Libraries inside `libpdfium.so`

Inspection of `libpdfium.so` (`readelf -d`) confirms it dynamically links only standard C/GCC runtime libraries (`libc`, `libm`, `libpthread`, `libgcc_s`, `ld-linux-x86-64`) and statically embeds PDFium alongside the third-party libraries listed in `licenses/` within the `pdfium-binaries` archive (installed under `share/licenses/org.greenware.PDFReader/pdfium/` on installed builds):

| Component | Archive Notice File | License | Copyright / Holder |
| :--- | :--- | :--- | :--- |
| **PDFium** | `licenses/pdfium.txt` | 3-Clause BSD License & Apache License 2.0 | Copyright 2014 The PDFium Authors |
| **Abseil** | `licenses/abseil.txt` | Apache License 2.0 | Abseil Authors |
| **Anti-Grain Geometry (AGG) 2.3** | `licenses/agg23.txt` | AGG 2.3 Permissive License | Copyright (C) 2002-2005 Maxim Shemanarev |
| **Dragonbox** | `licenses/dragonbox-Apache2-LLVM.txt`, `licenses/dragonbox-Boost.txt` | Apache License 2.0 with LLVM Exception / Boost Software License 1.0 | Dragonbox Authors |
| **fast_float** | `licenses/fast_float.txt` | MIT License | Copyright (c) 2021 The fast_float authors |
| **FreeType** | `licenses/freetype.txt` | FreeType Project License (`FTL`) | Copyright 1996-2002, 2006 David Turner, Robert Wilhelm, and Werner Lemberg |
| **HarfBuzz** | `licenses/harfbuzz.txt` | Old MIT License | Copyright (c) 2010-2022 Google, Inc. and contributors |
| **ICU** | `licenses/icu.txt` | Unicode License v3 | Copyright (c) 2016-2025 Unicode, Inc. |
| **Little CMS (`lcms2` 2.19)** | `licenses/lcms.txt` | MIT License | Copyright (c) 1998-2026 Marti Maria Saguer |
| **libjpeg-turbo** | `licenses/libjpeg_turbo.md`, `licenses/libjpeg_turbo.ijg` | Independent JPEG Group (`IJG`) License & Modified 3-Clause BSD License (SIMD under zlib License) | Independent JPEG Group / libjpeg-turbo Project |
| **OpenJPEG** | `licenses/libopenjpeg.txt` | 2-Clause BSD License | Copyright (c) 2005 Herve Drolon; CNES; CS Systemes d'Information |
| **libpng** | `licenses/libpng.txt` | PNG Reference Library License v2 | Copyright (c) 1995-2026 The PNG Reference Library Authors et al. |
| **LLVM libc (`llvm-libc`)** | `licenses/llvm-libc.txt` | Apache License 2.0 with LLVM Exceptions | The LLVM Project |
| **simdutf** | `licenses/simdutf.txt` | MIT License | Copyright 2021 The simdutf authors |
| **zlib (1.3.2.1)** | `licenses/zlib.txt` | zlib License | Copyright (C) 1995-2026 Jean-loup Gailly and Mark Adler |

---

## 3. OpenSSL 3 (`OpenSSL::Crypto` / `libcrypto.so.3`)

- **Copyright:** The OpenSSL Project Authors.
- **License:** Apache License 2.0 (`Apache-2.0`).
- **Linking Model:** **Dynamically linked** (`libcrypto.so.3`) exclusively into the isolated, Qt-free signature verification helper (`pdf_sig_verifier`) and Unix test/fuzz targets (`test_sig_verifier`, `fuzz_cms_verify`). Neither `pdf-reader` nor `pdf_worker` links OpenSSL. OpenSSL is not statically bundled; it is provided dynamically by the Flatpak runtime (`org.kde.Platform` `6.10`) and the host/CI Linux distribution image (`libssl-dev` / `libcrypto.so.3`).

---

## 4. Flatpak Runtime & Test-Only Dependencies

- **Flatpak Runtime (`org.kde.Platform` / `org.freedesktop.Platform` 6.10):** Provides dynamically linked system graphics, fontconfig, D-Bus, OpenSSL 3, and Qt 6 platform components inside the Flatpak sandbox under their respective open-source licenses.
- **Automated Test & Compatibility Witnesses (Not Bundled in Releases):** `qpdf`, Poppler (`poppler-utils`), MuPDF (`mupdf-tools`), and host `zlib` (`zlib1g-dev`) are used only in developer/CI test targets and are not linked into `pdf-reader` or `pdf_worker`.
- **Offline Real-World Signature Fixture Producers (Not Bundled in Releases):** Synthetic non-personal test PDFs under `tests/fixtures/signatures/real_world/` were generated offline using `pyHanko` (MIT License), `endesive` (MIT License), `Apache PDFBox` (Apache License 2.0), and `BouncyCastle` (MIT License); see `tests/fixtures/signatures/real_world/PROVENANCE.md` for versions and provenance.
