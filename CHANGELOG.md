# Changelog

All notable changes to PDF Reader Workstation are documented in this file.

## [0.1.0] - 2026-12-05

Initial packaged release state (`chore/release-readiness-a`).

### Architecture & Security
- Multi-process architecture separating the Qt 6 UI (`pdf-reader`) from PDF parsing (`pdf_worker` linking pinned `pdfium-binaries` `chromium/8100`).
- Linux worker confinement combining process hardening, resource limits (`RLIMIT_AS`, `RLIMIT_NOFILE`, etc.), Seccomp BPF filtering, and fail-closed Landlock filesystem restrictions (`/dev/shm` plus verified font/locale/zoneinfo and Flatpak `/run/host/*` font paths).
- Bounded IPC protocol with trailing-byte/count rejection, `SCM_RIGHTS` descriptor passing, and Linux POSIX `shm_open` / `pread` tile transfer.
- Non-blocking `Ping`/`Pong` watchdog and `EditLog` crash recovery replay (`opsSinceSave()` / `replay()`).

### Features
- **Viewing & Navigation:** Continuous, Single Page, Two-Page, and Two-Page Cover layouts; zoom anchoring; display-only rotation; reading color/dark modes; bookmark outline and thumbnail sidebars; printing support; persisted per-document viewport state.
- **Search:** Unicode and Persian/Arabic RTL text normalization, whitespace folding, snippet previews, Find bar, and sidebar results navigation.
- **Annotations & Forms:** Highlight, Underline, StrikeOut, Squiggly, Sticky Note, Freehand Ink, Square/Circle, vector-outline FreeText, Stamp, and FileAttachment with undo/redo. Partial AcroForm filling and flattened export (JavaScript/XFA disabled; password fields read-only).
- **Redaction:** Burn-in raster redaction reconstructing image-only pages and stripping text operators, fonts, and metadata (`pdf_redact`), with overwrite and atomic-save guards.
- **Page Organization & Geometry Editing:** Persistent single-page CW/CCW rotation and interactive Crop mode (with lazy inherited-MediaBox resolution, Reset Crop, undo/redo, and replay); `Organize Pages...` (delete, reorder, rotate, insert/merge up to 8 unencrypted PDFs) and `Split PDF...` (by page ranges or every-N pages with staging dir and hard-link fallback).
- **Saving & Encryption:** Incremental byte-prefix save by default with atomic `QSaveFile` commit; standard security handler password prompt, masked retry, and safe cancellation.

### Packaging & Documentation
- Consolidated canonical Flatpak manifest at [`packaging/flatpak/org.greenware.PDFReader.yaml`](packaging/flatpak/org.greenware.PDFReader.yaml) (`org.kde.Platform` / `org.kde.Sdk` `6.10`) with portal permissions (`FileChooser`, `Print`).
- Added GitHub Actions Flatpak build and sandbox smoke-test workflow ([`.github/workflows/flatpak.yml`](.github/workflows/flatpak.yml)), CI job/apt timeouts and retries ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)), and AppStream/desktop validation.
- Added [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) installed with the application and user Flatpak install/troubleshooting instructions in [`README.md`](README.md).
