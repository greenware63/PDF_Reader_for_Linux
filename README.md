# PDF Reader Workstation (Linux)

A native Linux PDF viewer and editor built with **C++20**, **Qt 6**, and pinned **PDFium** (`chromium/8100` via CMake `FetchContent` with SHA-256 verification). The architecture separates the UI (`pdf-reader`) from untrusted document parsing: only the kernel-sandboxed child process (`pdf_worker`) links PDFium.

On Windows, `pdf_worker` runs as a separate process over `QLocalSocket` and `QSharedMemory`, without Linux Landlock, seccomp, or resource-limit confinement; Windows builds are not supported for untrusted or hostile PDFs.

## Feature Status

| Feature | Status | Notes & Evidence |
| :--- | :--- | :--- |
| **Viewing & tile rendering** | **Supported** | Continuous, Single Page, Two-Page, and Two-Page Cover layouts, rotation, zoom anchoring, and reading color modes ([`src/ui/ColorMode.h`](src/ui/ColorMode.h), [`test_render.cpp`](test_render.cpp), [`test_layout.cpp`](test_layout.cpp), [`test_tile_cache.cpp`](test_tile_cache.cpp), [`test_widget.cpp`](test_widget.cpp)). |
| **Text search (Unicode & Persian/Arabic RTL)** | **Supported** | Normalization, whitespace folding, snippets, Find bar, and sidebar navigation ([`src/engine/SearchText.cpp`](src/engine/SearchText.cpp), [`test_render.cpp`](test_render.cpp), [`test_widget.cpp`](test_widget.cpp)). |
| **Annotations** | **Supported** | Highlight, Underline, StrikeOut, Squiggly, Sticky Note, Ink, Square/Circle, vector-outline FreeText, Stamp, and FileAttachment with `EditLog` undo/redo ([`test_render.cpp`](test_render.cpp), [`test_worker_ipc.cpp`](test_worker_ipc.cpp), [`test_widget.cpp`](test_widget.cpp)). |
| **AcroForm filling & flattening** | **Partial** | Text, checkbox, radio, combo, listbox, vector `/AP` synthesis, and non-destructive flattened export; JavaScript/XFA unsupported, password fields read-only, failed `/AP` rolls back ([`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md), [`test_render.cpp`](test_render.cpp), [`test_worker_ipc.cpp`](test_worker_ipc.cpp), [`test_widget.cpp`](test_widget.cpp), [`test_hostile_forms.cpp`](test_hostile_forms.cpp)). |
| **Burn-in raster redaction** | **Supported** | Reconstructs image-only pages stripping text operators, fonts, and metadata, with overwrite and atomic-save guards ([`docs/REDACTION.md`](docs/REDACTION.md), [`tests/redaction/test_redaction.cpp`](tests/redaction/test_redaction.cpp), [`tests/ui/test_redaction_rotation.cpp`](tests/ui/test_redaction_rotation.cpp), [`tests/ui/test_redaction_file_safety.cpp`](tests/ui/test_redaction_file_safety.cpp), [`test_widget.cpp`](test_widget.cpp)). |
| **Saving** | **Supported** | Incremental byte-prefix preservation by default, UI output validation, and atomic `QSaveFile` commit ([`test_render.cpp`](test_render.cpp), [`test_worker_ipc.cpp`](test_worker_ipc.cpp), [`test_widget.cpp`](test_widget.cpp)). |
| **Page organization** | **Partial** | Delete, reorder, rotate, insert, merge, and split by ranges or every-N pages, with clean-`EditLog`, permission, signature, encryption, no-overwrite, rollback, and atomic-commit guards ([`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md), [`test_render.cpp`](test_render.cpp), [`test_worker_ipc.cpp`](test_worker_ipc.cpp), [`tests/ui/test_organize_pages.cpp`](tests/ui/test_organize_pages.cpp)). |
| **Encrypted PDFs** | **Supported** | Standard security handler password prompt, masked retry, and non-destructive cancellation ([`test_password_prompt.cpp`](test_password_prompt.cpp)). |
| **Sandboxed worker isolation** | **Supported** | Linux Landlock confinement, Seccomp BPF, resource limits, and `SCM_RIGHTS` descriptor hygiene ([`docs/threat_model.md`](docs/threat_model.md), [`test_worker_ipc.cpp`](test_worker_ipc.cpp)). |
| **Digital signatures & OCR** | **Not supported** | Signing/validation and OCR are unimplemented; existing signatures are invalidated on redaction or full rewrite ([`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md), [`docs/PARITY_MATRIX.md`](docs/PARITY_MATRIX.md)). |
| **External viewer compatibility** | **Unverified** | Automated `qpdf`, Poppler, and MuPDF checks run in CI; manual Acrobat, Foxit, and Okular verification is pending ([`docs/EXTERNAL_VIEWER_CHECKLIST.md`](docs/EXTERNAL_VIEWER_CHECKLIST.md)). |

See [`docs/PARITY_MATRIX.md`](docs/PARITY_MATRIX.md) for the full feature-by-feature capability audit and [`docs/ROADMAP.md`](docs/ROADMAP.md) for delivery phases.

## Install

PDF Reader Workstation is distributed for Linux via **Flatpak** using the canonical manifest at [`packaging/flatpak/org.greenware.PDFReader.yaml`](packaging/flatpak/org.greenware.PDFReader.yaml).

> **Windows note:** Windows builds are **for development only**. Without Linux Landlock, seccomp, or kernel resource limits, `pdf_worker` cannot isolate untrusted PDFs on Windows.

### Build and Install Locally (Flatpak)

Ensure `flatpak` and `flatpak-builder` are installed on your Linux distribution, then add Flathub, install the pinned KDE 6.10 runtime/SDK, and build and install the app for your user account:

```bash
flatpak remote-add --if-not-exists --user flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user -y flathub org.kde.Platform//6.10 org.kde.Sdk//6.10
flatpak-builder --disable-rofiles-fuse --user --install --force-clean build-flatpak packaging/flatpak/org.greenware.PDFReader.yaml
```

Run the installed application:

```bash
flatpak run org.greenware.PDFReader
```

Uninstall when no longer needed:

```bash
flatpak uninstall org.greenware.PDFReader
```

See [`LICENSE`](LICENSE) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) (also installed under `share/licenses/org.greenware.PDFReader/`) for licensing details, and [`CHANGELOG.md`](CHANGELOG.md) for release notes.

### Requirements & Troubleshooting

- **Linux kernel >= 5.13 with Landlock active:** `pdf_worker` enforces fail-closed Landlock filesystem confinement and refuses to start if Landlock is unavailable. Verify your kernel (`uname -r`) is 5.13 or newer and check that `landlock` appears in `/sys/kernel/security/lsm`:
  ```bash
  uname -r
  cat /sys/kernel/security/lsm
  ```
- **Failure symptom (UI and CLI):** If Landlock is missing or disabled, opening any document displays an **"Isolated Renderer Terminated"** overlay reading `"PDF worker exited unexpectedly (code 1, status 0)."`, and running the worker sandbox self-test reports an error such as:
  ```text
  [pdf_worker] Failed to establish required process isolation: Landlock is unavailable: Function not implemented
  ```
  Verify confinement directly inside the installed Flatpak sandbox with:
  ```bash
  flatpak run --command=pdf_worker org.greenware.PDFReader --isolation-selftest
  ```
  If Landlock is inactive, upgrade to a Linux 5.13+ kernel with `CONFIG_SECURITY_LANDLOCK=y` and ensure `landlock` is included in the kernel `lsm=` boot parameter.

## Development Build

**Requirements** ([`CMakeLists.txt`](CMakeLists.txt), [`.github/workflows/ci.yml`](.github/workflows/ci.yml)):
- CMake `3.24+`, Ninja (recommended), C++20 compiler (CI runs Ubuntu 24.04 default `g++`; [`CMakeLists.txt`](CMakeLists.txt) also supports MinGW GCC `>= 15` for Windows development builds only)
- Qt 6 (`Core`, `Gui`, `Widgets`, `Network`, `PrintSupport`)
- Linux test/redaction tools: `qpdf`, `poppler-utils`, `mupdf-tools`, `appstream`, `desktop-file-utils`, and `zlib` (`zlib1g-dev` for `test_redaction`)

```bash
# Configure and build with shipping defaults (ENABLE_TEST_HOOKS=OFF)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build

# Configure with fault-injection / test seam hooks enabled for full verification
cmake -B build-test -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_TEST_HOOKS=ON
cmake --build build-test

# Run automated CTest suites headlessly
QT_QPA_PLATFORM=offscreen ctest --test-dir build-test --output-on-failure
```

For Docker Dev Container, WSL2, CLion profiles, and `./scripts/ci-local.sh`, see [`docs/DEV_ENVIRONMENT.md`](docs/DEV_ENVIRONMENT.md).

## Architecture Summary

- **Process Separation**: `pdf-reader` links only Qt modules and `pdf_ipc`, never `pdf_engine` or PDFium. `pdf_worker` serializes PDFium calls on `RenderWorker` and owns `PixelBuffer` (Qt-free raster buffer). Standalone static libraries `pdf_layout` (zero Qt/PDFium, 64-bit coordinates, `O(log N)` binary-search visible-page lookup, multi-spread `ViewMode`) and `pdf_cache` (`TileCache`) keep layout and caching decoupled.
- **IPC Framing & Shared-Memory Tiles**: Socket packets validate framing headers, message types, and payload bounds against [`include/ipc/IpcProtocol.h`](include/ipc/IpcProtocol.h), and `deserialize()` rejects trailing bytes and invalid collection counts before allocating. On Linux, rendered tiles transfer via POSIX `shm_open` segments under `/dev/shm`: the UI verifies bounds via `fstat`, copies rows via `pread` (never `mmap`), unlinks the segment, and replies with `SharedMemoryAck` (`QSharedMemory` is used on Windows); see [`include/ipc/SharedTile.h`](include/ipc/SharedTile.h) and [`docs/threat_model.md`](docs/threat_model.md).
- **`SCM_RIGHTS` Descriptor Passing & Loading**: The UI passes read-only descriptors for `OpenDocumentRequest` and writable temporary descriptors for `SaveDocumentRequest` and `OrganizePagesRequest`, closing local descriptors right after `sendmsg` and validating written bytes in memory before atomic `QSaveFile` commit. `WorkerServer` binds descriptors strictly to their owning packet boundary, checks writable access mode for save/organize, and closes invalid or unsolicited descriptors immediately. Large files switch from heap buffer pinning to `pread` streaming with descriptor duplication for redaction ([`src/engine/RenderWorker.cpp`](src/engine/RenderWorker.cpp)).
- **Linux Worker Confinement & Liveness**: Startup closes inherited descriptors and `applyProcessIsolation()` in [`src/worker/main.cpp`](src/worker/main.cpp) enforces process hardening flags, kernel resource limits, Seccomp BPF filtering (syscall/ABI/socket restrictions), and fail-closed Landlock filesystem confinement allowing only `/dev/shm` and verified runtime font, locale, zoneinfo, and Flatpak host font paths. A non-blocking UI `Ping`/`Pong` watchdog monitors `WorkerOp` progress snapshots (details and limits documented in [`docs/threat_model.md`](docs/threat_model.md)).
- **Raster Bounds & Build Hardening**: [`include/layout/DocumentLayout.h`](include/layout/DocumentLayout.h) and [`src/engine/PdfiumPage.cpp`](src/engine/PdfiumPage.cpp) enforce bounded virtual-page, whole-page, and tile dimensions (tiles render with `FPDF_ANNOT` and omit `FPDF_LCD_TEXT` to prevent subpixel fringing across tile boundaries). GCC/Clang builds enable strict warnings (`-Wall -Wextra -Wpedantic -Wconversion`), `_GLIBCXX_ASSERTIONS`, `-fstack-protector-strong`, `-fPIE`, full RELRO/immediate binding, and `_FORTIFY_SOURCE` in optimized glibc builds ([`CMakeLists.txt`](CMakeLists.txt)).

Design specs: [`docs/threat_model.md`](docs/threat_model.md) (Threats T1–T21), [`docs/PHASE2_ANNOTATIONS_RFC.md`](docs/PHASE2_ANNOTATIONS_RFC.md), [`docs/PAGE_ORGANIZATION_RFC.md`](docs/PAGE_ORGANIZATION_RFC.md), [`docs/VIEWER_REFACTOR_RFC.md`](docs/VIEWER_REFACTOR_RFC.md), and [`docs/REDACTION.md`](docs/REDACTION.md).

## Top-Level Project Layout

- `.devcontainer/` — Ubuntu 24.04 Dev Container configuration for Docker/CLion builds.
- `.github/` — GitHub Actions CI workflow definitions ([`.github/workflows/ci.yml`](.github/workflows/ci.yml), [`.github/workflows/flatpak.yml`](.github/workflows/flatpak.yml)).
- `ci/` — ThreadSanitizer suppressions ([`ci/tsan_suppressions.txt`](ci/tsan_suppressions.txt)).
- `docs/` — Threat model, RFCs, parity matrix, redaction spec, known limitations, and setup guides.
- `include/` — Public C++ headers for `cache/`, `engine/`, `ipc/`, `layout/`, and `redact/`.
- `packaging/` — Canonical Flatpak manifest ([`packaging/flatpak/org.greenware.PDFReader.yaml`](packaging/flatpak/org.greenware.PDFReader.yaml)) and packaging assets.
- `resources/` — Desktop entries, scalable SVG icon, and AppStream metadata.
- `scripts/` — Local CI runner, Flatpak sandbox test script, and documentation/matrix validation checks.
- `src/` — Implementations for `cache/`, `engine/`, `ipc/`, `layout/`, `redact/`, `ui/`, and `worker/`.
- `tests/` — Fixtures, redaction tests, UI characterization/organize tests, fuzzers, and compat scripts (alongside [`CMakeLists.txt`](CMakeLists.txt), [`main.cpp`](main.cpp), [`LICENSE`](LICENSE), [`CHANGELOG.md`](CHANGELOG.md), [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), and root `test_*.cpp` files).

## Testing

| Suite | Entrypoint | Purpose |
| :--- | :--- | :--- |
| `HostileFormTestSuite` | [`test_hostile_forms.cpp`](test_hostile_forms.cpp) | Adversarial AcroForm ingestion caps, worker survival, and mutation bounds (Threat T17). |
| `HostileFormFixtureDeterminismTest` | [`tests/test_fixture_determinism.py`](tests/test_fixture_determinism.py) | QDF normalization check verifying hostile AcroForm fixtures match their generator (requires Python 3). |
| `ExternalEngineCompatTest` | [`tests/test_output_compat.py`](tests/test_output_compat.py) | Cross-engine output validation (`qpdf`, Poppler `pdfinfo`/`pdftoppm`/`pdftotext`/`pdfsig`, MuPDF `mutool`) (requires Python 3). |
| `EngineRenderTestSuite` | [`test_render.cpp`](test_render.cpp) | Document loading (`loadFromDescriptor`/`pread`), tile/rotation rendering, RTL search, outlines, annotations, forms, flattening, and `organizePages`. |
| `DocumentLayoutTestSuite` | [`test_layout.cpp`](test_layout.cpp) | Standalone 64-bit layout geometry, `ViewMode` rows, rotation, visible-tile partition, cursor anchor, and `ScrollMapper`. |
| `TileCacheTestSuite` | [`test_tile_cache.cpp`](test_tile_cache.cpp) | LRU eviction, pin accounting, key quantization, failure tombstones, and exponential backoff. |
| `ViewportWidgetTestSuite` | [`test_widget.cpp`](test_widget.cpp) | Headless `PdfViewerWidget` and `MainWindow` UI flows: scroll, zoom, selection, search, sidebars, tabs, print, edits, redaction UI, and crash recovery. |
| `PasswordPromptTestSuite` | [`test_password_prompt.cpp`](test_password_prompt.cpp) | Encrypted PDF password prompt masking, bad-password retry, and cancellation. |
| `ViewerCharacterizationTestSuite` | [`tests/ui/test_viewer_characterization.cpp`](tests/ui/test_viewer_characterization.cpp) | Signal-order and state characterization including ink and redaction reset across document opens (Threat T20). |
| `RedactionRotationTestSuite` | [`tests/ui/test_redaction_rotation.cpp`](tests/ui/test_redaction_rotation.cpp) | End-to-end widget-to-worker redaction pixel verification via `pdftoppm` across page rotations. |
| `PageGeometryTestSuite` | [`tests/ui/test_page_geometry.cpp`](tests/ui/test_page_geometry.cpp) | Non-zero page-origin annotations/forms, geometry converter round trips, and PDFium mapping oracle. |
| `PageCropTestSuite` | [`tests/ui/test_page_crop.cpp`](tests/ui/test_page_crop.cpp) | Pure persistent-crop conversion, repeated crops, reset, and hostile-box validation. |
| `PersistentCropRotationTestSuite` | [`tests/ui/test_persistent_crop_rotation.cpp`](tests/ui/test_persistent_crop_rotation.cpp) | Single-page persistent CW/CCW rotate, interactive crop mode, undo/redo/replay, incremental save, inherited boxes, search/selection alignment, and conflicting-state guards (Threat T23). |
| `RedactionFileSafetyTestSuite` | [`tests/ui/test_redaction_file_safety.cpp`](tests/ui/test_redaction_file_safety.cpp) | Redaction same-file overwrite collision rejection and atomic save helpers. |
| `OrganizePagesTestSuite` | [`tests/ui/test_organize_pages.cpp`](tests/ui/test_organize_pages.cpp) | `PageOrganizePlan` and `PageSplitPlan` models, Organize/Split dialogs, real-worker output checks, split rollback/consent/busy/no-overwrite guards, and shipping-build seams. |
| `WorkerIpcTestSuite` | [`test_worker_ipc.cpp`](test_worker_ipc.cpp) | Worker lifecycle, `SCM_RIGHTS` FD hygiene, shared-tile `/dev/shm` safety, watchdog, Landlock/seccomp/rlimit selftest, font probes, and IPC round-trips. |
| `RedactionTestSuite` | [`tests/redaction/test_redaction.cpp`](tests/redaction/test_redaction.cpp) | Burn-in redaction structural sanitization, metadata stripping, pixel checks, and independent `PdfInspector` checks (requires ZLIB on Unix). |
| `IpcFuzzTestSuite` | [`tests/fuzz/fuzz_ipc_messages.cpp`](tests/fuzz/fuzz_ipc_messages.cpp) | Mutated binary IPC packet deserialization fuzz checks. |

To verify Landlock confinement and host font mapping inside the Flatpak runtime on Linux/WSL2:

```bash
./scripts/test_flatpak_sandbox.sh
```

## Continuous Integration

[`.github/workflows/ci.yml`](.github/workflows/ci.yml) runs five jobs on `ubuntu-24.04` (each with job/step timeouts and apt retries):
- **`Ubuntu 24.04 (Release)`**: Release build (`ENABLE_TEST_HOOKS=ON`), verifies hook flags in `pdf_worker`, runs `ExternalEngineCompatTest` and CTest with `REDACT_REQUIRE_WITNESSES=1`.
- **`Ubuntu 24.04 (AddressSanitizer)`**: `RelWithDebInfo`, ASan + UBSan (`detect_leaks=1`), `ENABLE_TEST_HOOKS=ON`, full CTest.
- **`Ubuntu 24.04 (ThreadSanitizer)`**: `RelWithDebInfo`, TSan (`ci/tsan_suppressions.txt`), `ENABLE_TEST_HOOKS=ON`, single-process suites (`EngineRenderTestSuite`, `DocumentLayoutTestSuite`, `TileCacheTestSuite`).
- **`Shipping config (test hooks OFF)`**: Default shipping build (`ENABLE_TEST_HOOKS=OFF`), asserts test hook flags are absent from `pdf_worker`, verifies `PIE`, `GNU_RELRO`, and `BIND_NOW`, and runs CTest.
- **`Docs checks`**: Runs `python3 scripts/validate_matrix.py`, `python3 scripts/check_docs.py`, `python3 scripts/check_page_geometry_conversions.py`, `desktop-file-validate`, `appstreamcli validate --no-net --strict`, and `bash scripts/test_flatpak_sandbox.sh`.

[`.github/workflows/flatpak.yml`](.github/workflows/flatpak.yml) runs on pushes to `main` and PRs touching `packaging/`, `CMakeLists.txt`, or the workflow file:
- **`Flatpak (org.kde.Platform 6.10)`**: Installs `flatpak` and `flatpak-builder`, builds and installs [`packaging/flatpak/org.greenware.PDFReader.yaml`](packaging/flatpak/org.greenware.PDFReader.yaml), runs `pdf_worker --isolation-selftest` inside the Flatpak sandbox (proving Landlock and seccomp confinement), smoke-tests headless `QT_QPA_PLATFORM=offscreen` startup/exit, and verifies installed license notices.

## Known Limitations

- JavaScript, dynamic XFA forms, and form actions (`ResetForm`, submit, URI launch) are disabled by design (`T1`/`T2`).
- Editable AcroForms require verified `/AP` appearances; password fields are read-only; external viewer validation (Acrobat, Foxit, Okular) is not yet run.
- `Organize Pages...` can insert pages from up to eight unencrypted secondary PDFs and merge them with the open document, alongside delete, reorder, and rotate operations. Imported pages use placeholders in the dialog; imported bookmarks, page labels, and forms are not carried over. Multi-range split remains deferred.
- Digital signing/validation and OCR are unsupported; redaction rasterizes all pages; incremental save preserves prior revision bytes on disk.

See [`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md) for complete specification disclosures.

## Docs Index

- [`docs/DEV_ENVIRONMENT.md`](docs/DEV_ENVIRONMENT.md) — Docker Dev Container, WSL2 differences, CLion setup, and local CI script.
- [`docs/EXTERNAL_VIEWER_CHECKLIST.md`](docs/EXTERNAL_VIEWER_CHECKLIST.md) — Manual interoperability checklist for Acrobat, Foxit, and Okular.
- [`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md) — Full limitation disclosures across forms, annotations, redaction, and page organization.
- [`docs/PAGE_ORGANIZATION_RFC.md`](docs/PAGE_ORGANIZATION_RFC.md) — Architecture RFC and PDFium spike findings for disk-persisted page operations.
- [`docs/PARITY_MATRIX.md`](docs/PARITY_MATRIX.md) — Evidence-backed capability audit against PDF Reader Pro.
- [`docs/PHASE2_ANNOTATIONS_RFC.md`](docs/PHASE2_ANNOTATIONS_RFC.md) — Design RFC for annotations, descriptor save pipeline, and AcroForms.
- [`docs/REDACTION.md`](docs/REDACTION.md) — Normative security specification and guarantees for burn-in raster redaction.
- [`docs/REDACTION_TEST_REPORT.md`](docs/REDACTION_TEST_REPORT.md) — Empirical redaction engine verification and negative-control methodology.
- [`docs/ROADMAP.md`](docs/ROADMAP.md) — Phased implementation plan and parity delivery gates.
- [`docs/threat_model.md`](docs/threat_model.md) — Multi-process trust boundaries, T1–T21 threat table, and verification matrix.
- [`docs/VIEWER_REFACTOR_RFC.md`](docs/VIEWER_REFACTOR_RFC.md) — Behavior-preserving viewer/controller decomposition RFC (T22).
