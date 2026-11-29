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
| **Page organization** | **Partial** | Delete, reorder, and rotate pages into a new output copy (`Organize Pages...` modal dialog with clean-`EditLog`, permission, signature, encryption, and atomic-commit guards); cross-document insert/merge/split pending ([`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md), [`test_render.cpp`](test_render.cpp), [`test_worker_ipc.cpp`](test_worker_ipc.cpp), [`tests/ui/test_organize_pages.cpp`](tests/ui/test_organize_pages.cpp)). |
| **Encrypted PDFs** | **Supported** | Standard security handler password prompt, masked retry, and non-destructive cancellation ([`test_password_prompt.cpp`](test_password_prompt.cpp)). |
| **Sandboxed worker isolation** | **Supported** | Linux Landlock confinement, Seccomp BPF, resource limits, and `SCM_RIGHTS` descriptor hygiene ([`docs/threat_model.md`](docs/threat_model.md), [`test_worker_ipc.cpp`](test_worker_ipc.cpp)). |
| **Digital signatures & OCR** | **Not supported** | Signing/validation and OCR are unimplemented; existing signatures are invalidated on redaction or full rewrite ([`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md), [`docs/PARITY_MATRIX.md`](docs/PARITY_MATRIX.md)). |
| **External viewer compatibility** | **Unverified** | Automated `qpdf`, Poppler, and MuPDF checks run in CI; manual Acrobat, Foxit, and Okular verification is pending ([`docs/EXTERNAL_VIEWER_CHECKLIST.md`](docs/EXTERNAL_VIEWER_CHECKLIST.md)). |

See [`docs/PARITY_MATRIX.md`](docs/PARITY_MATRIX.md) for the full feature-by-feature capability audit and [`docs/ROADMAP.md`](docs/ROADMAP.md) for delivery phases.

## Quick Start

**Requirements** (`CMakeLists.txt`, `.github/workflows/ci.yml`):
- CMake `3.24+`, Ninja (recommended), C++20 compiler (CI runs Ubuntu 24.04 default `g++`; `CMakeLists.txt` also supports MinGW GCC `>= 15`)
- Qt 6 (`Core`, `Gui`, `Widgets`, `Network`, `PrintSupport`)
- Linux test/redaction tools: `qpdf`, `poppler-utils`, `mupdf-tools`, and `zlib` (`zlib1g-dev` for `test_redaction`)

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

- **Process Separation**: `pdf-reader` links only Qt modules and `pdf_ipc`, never `pdf_engine` or PDFium. `pdf_worker` runs serialized PDFium calls on `RenderWorker` and owns `PixelBuffer` (Qt-free `std::shared_ptr<const void>` raster buffer). Standalone static libraries `pdf_layout` (zero Qt/PDFium, 64-bit coordinates, `O(log N)` binary-search visible-page lookup, multi-spread `ViewMode`) and `pdf_cache` (`TileCache`) keep layout and caching decoupled.
- **IPC Framing & Shared-Memory Tiles**: Socket frames validate magic (`0x50444657`), the protocol version in [`include/ipc/IpcProtocol.h`](include/ipc/IpcProtocol.h), message type, and a `64 MiB` payload ceiling (`MAX_IPC_PAYLOAD_SIZE`). `deserialize()` rejects trailing bytes (`stream.atEnd()`) and validates collection bounds before allocating. On Linux, `512x512` tiles transfer via `0600` POSIX `shm_open` segments in `/dev/shm` (`pdf-tile-<decimal pid>-<1..16 hex digits>`): the UI checks bounds via `fstat`, copies rows via `pread` (never `mmap`), unlinks the segment, and replies with `SharedMemoryAck` (`QSharedMemory` is used on Windows).
- **`SCM_RIGHTS` Descriptor Passing & Loading**:
  - The UI opens files read-only (`O_RDONLY | O_CLOEXEC | O_NOCTTY`) for `OpenDocumentRequest` and passes writable temporary descriptors for `SaveDocumentRequest` and `OrganizePagesRequest`, closing local descriptors right after `sendmsg` and validating written bytes in memory before atomic `QSaveFile` commit.
  - `WorkerServer` receives descriptors with `MSG_CMSG_CLOEXEC` (capped at 4 per packet), never reads past the active packet boundary, requires writable `fcntl(F_GETFL)` mode (`O_WRONLY`/`O_RDWR`) for save/organize, and closes unsolicited, wrong-count, wrong-mode, or malformed-packet descriptors immediately.
  - Descriptors `<= 512 MiB` are cloned into an immutable heap buffer (`loadFromBuffer`); descriptors `> 512 MiB` stream via `pread`-backed `FPDF_FILEACCESS` with `EINTR` retry (`loadFromDescriptor`), retaining a duplicate fd via `fcntl(..., F_DUPFD_CLOEXEC, 3)` for redaction.
- **Linux Worker Confinement & Liveness**:
  - Startup closes inherited descriptors `>= 3`, then enforces `PR_SET_PDEATHSIG = SIGKILL`, `PR_SET_DUMPABLE = 0`, `RLIMIT_CORE = 0`, `RLIMIT_AS = 4 GiB` (skipped in ASan builds), `RLIMIT_NOFILE = 256`, `RLIMIT_CPU = 7200s` soft / `7260s` hard (`SIGXCPU -> _exit(70)` unless already lowered), and `PR_SET_NO_NEW_PRIVS = 1`.
  - Seccomp BPF validates architecture (killing mismatch and x32 ABI), kills `execve`, `execveat`, `ptrace`, `bpf`, `unshare`, `setns`, `kexec_load`, `kexec_file_load`, `io_uring_*`, and namespace-creating `clone` flags (`0x7E020000`), returns `ENOSYS` on `clone3`, and returns `EPERM` on `connect`, `socketcall`, and non-`AF_UNIX` `socket`.
  - Landlock (ABI 1+ with optional ABI 2/3/5 flags) blocks unallowlisted filesystem reads and writes, permitting only `/dev/shm` and verified runtime font, fontconfig, locale, zoneinfo, and Flatpak `/run/host/*` font paths; `applyProcessIsolation()` fails closed if Landlock is unavailable (`abi < 1`).
  - UI `Ping`/`Pong` watchdog (`2000 ms` interval, `3` missed pings, `60000 ms` stall limit) monitors lock-free worker snapshots (`WorkerOp`: `Idle`, `Open`, `Tile`, `Thumbnail`, `Print`, `Extract`, `Search`, `Redact`, `Annotate`, `Save`, `Organize`).
- **Raster Bounds & Build Hardening**: Virtual page dimensions cap at `500,000 px` per side (`DocumentLayout`, verified at `17,850 x 25,260 px` in `test_render.cpp`); whole-page renders clamp to `8192 px` / `16 MP`; individual tiles cap at `4096 px` / `16 MP` (rendered with `FPDF_ANNOT`, omitting `FPDF_LCD_TEXT`, offset `(-x0, -y0)`). GCC/Clang builds enable `-Wall -Wextra -Wpedantic -Wconversion`, `_GLIBCXX_ASSERTIONS` (Unix non-Apple), `-fstack-protector-strong`, `-fPIE`, `-pie -Wl,-z,relro,-z,now`, and `_FORTIFY_SOURCE=3` (optimized glibc `>= 2.33`).

Design specs: [`docs/threat_model.md`](docs/threat_model.md) (Threats T1–T21), [`docs/PHASE2_ANNOTATIONS_RFC.md`](docs/PHASE2_ANNOTATIONS_RFC.md), [`docs/PAGE_ORGANIZATION_RFC.md`](docs/PAGE_ORGANIZATION_RFC.md), [`docs/VIEWER_REFACTOR_RFC.md`](docs/VIEWER_REFACTOR_RFC.md), and [`docs/REDACTION.md`](docs/REDACTION.md).

## Top-Level Project Layout

- `.devcontainer/` — Ubuntu 24.04 Dev Container configuration for Docker/CLion builds.
- `.github/` — GitHub Actions CI workflow definitions ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)).
- `ci/` — CI helper files (`tsan_suppressions.txt`) and legacy workflow (`ci/linux-ci.yml`).
- `docs/` — Threat model, RFCs, parity matrix, redaction spec, known limitations, and setup guides.
- `include/` — Public C++ headers for `cache/`, `engine/`, `ipc/`, `layout/`, and `redact/`.
- `packaging/` — Flatpak packaging assets and metadata (paired with root `org.greenware.PDFReader.yaml`).
- `resources/` — Desktop entries, scalable SVG icon, and AppStream metadata.
- `scripts/` — Local CI runner, Flatpak sandbox test script, and documentation/matrix validation checks.
- `src/` — Implementations for `cache/`, `engine/`, `ipc/`, `layout/`, `redact/`, `ui/`, and `worker/`.
- `tests/` — Fixtures, redaction tests, UI characterization/organize tests, fuzzers, and compat scripts (alongside `CMakeLists.txt`, `main.cpp`, and root `test_*.cpp` files).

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
| `RedactionFileSafetyTestSuite` | [`tests/ui/test_redaction_file_safety.cpp`](tests/ui/test_redaction_file_safety.cpp) | Redaction same-file overwrite collision rejection and atomic save helpers. |
| `OrganizePagesTestSuite` | [`tests/ui/test_organize_pages.cpp`](tests/ui/test_organize_pages.cpp) | `PageOrganizePlan` model, `MainWindow` consent/busy/`%%EOF`/atomic-commit guards, and shipping-build seam gating. |
| `WorkerIpcTestSuite` | [`test_worker_ipc.cpp`](test_worker_ipc.cpp) | Worker lifecycle, `SCM_RIGHTS` FD hygiene, shared-tile `/dev/shm` safety, watchdog, Landlock/seccomp/rlimit selftest, font probes, and IPC round-trips. |
| `RedactionTestSuite` | [`tests/redaction/test_redaction.cpp`](tests/redaction/test_redaction.cpp) | Burn-in redaction structural sanitization, metadata stripping, pixel checks, and independent `PdfInspector` checks (requires ZLIB on Unix). |
| `IpcFuzzTestSuite` | [`tests/fuzz/fuzz_ipc_messages.cpp`](tests/fuzz/fuzz_ipc_messages.cpp) | Mutated binary IPC packet deserialization fuzz checks. |

To verify Landlock confinement and host font mapping inside the Flatpak runtime on Linux/WSL2:

```bash
./scripts/test_flatpak_sandbox.sh
```

## Continuous Integration

[`.github/workflows/ci.yml`](.github/workflows/ci.yml) runs five jobs on `ubuntu-24.04`:
- **`Ubuntu 24.04 (Release)`**: Release build (`ENABLE_TEST_HOOKS=ON`), verifies hook flags in `pdf_worker`, runs `ExternalEngineCompatTest` and CTest with `REDACT_REQUIRE_WITNESSES=1`.
- **`Ubuntu 24.04 (AddressSanitizer)`**: `RelWithDebInfo`, ASan + UBSan (`detect_leaks=1`), `ENABLE_TEST_HOOKS=ON`, full CTest.
- **`Ubuntu 24.04 (ThreadSanitizer)`**: `RelWithDebInfo`, TSan (`ci/tsan_suppressions.txt`), `ENABLE_TEST_HOOKS=ON`, single-process suites (`EngineRenderTestSuite`, `DocumentLayoutTestSuite`, `TileCacheTestSuite`).
- **`Shipping config (test hooks OFF)`**: Default shipping build (`ENABLE_TEST_HOOKS=OFF`), asserts test hook flags are absent from `pdf_worker`, verifies `PIE`, `GNU_RELRO`, and `BIND_NOW`, and runs CTest.
- **`Docs checks`**: Runs `python3 scripts/validate_matrix.py` and `python3 scripts/check_docs.py`.

## Known Limitations

- JavaScript, dynamic XFA forms, and form actions (`ResetForm`, submit, URI launch) are disabled by design (`T1`/`T2`).
- Editable AcroForms require verified `/AP` appearances; password fields are read-only; external viewer validation (Acrobat, Foxit, Okular) is not yet run.
- `Organize Pages...` exports deleted, reordered, or rotated pages into a new rewritten copy (requiring a clean edit log and dropping catalog structures under `allowDecrypt`); cross-document insert/merge/split is deferred.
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
