# Manual Flatpak Desktop & Portal Checklist

> **Status: Not yet run.** Automated CI checks verify `pdf_worker --isolation-selftest`, headless `QT_QPA_PLATFORM=offscreen` startup (`--version` and [`sample.pdf`](../sample.pdf)), and installed licenses inside the Flatpak sandbox, but interactive desktop portal flows have **not** been executed yet. Complete this checklist on a real Linux desktop before cutting a stable release (see [`docs/RELEASING.md`](RELEASING.md)).

## Procedure & Portal-Path Notes

Install the release candidate or locally built bundle (`flatpak install --user <bundle>.flatpak`), launch `flatpak run org.greenware.PDFReader`, and verify each item:

- [ ] **Open PDF via Portal FileChooser (`File -> Open…`)**:
  - Verify `org.freedesktop.portal.FileChooser` opens a PDF cleanly (no `--filesystem=home` or `--filesystem=host` in [`packaging/flatpak/org.greenware.PDFReader.yaml`](../packaging/flatpak/org.greenware.PDFReader.yaml); the portal exposes document paths under `/run/user/$UID/doc/...` via FUSE and passes an `O_RDONLY` FD to the Landlock-confined `pdf_worker` via `SCM_RIGHTS`).
- [ ] **Save & Save As under Portal Paths**:
  - Make an edit (e.g., an annotation or single-page rotate/crop) and test both **Save** (in-place overwrite) and **Save As…**.
  - *Portal-path note:* Saving commits via `QSaveFile` (writes to a temporary sibling file, flushes, and atomically renames). Under `/run/user/$UID/doc/<id>/`, parent directory access or rename semantics differ from direct host directories when only a single-file portal grant is held—verify whether in-place overwrite succeeds cleanly vs. whether **Save As…** via the portal picker is needed.
- [ ] **Organize Pages…**:
  - Open **Organize Pages…**, test reorder, rotate, delete, and secondary-PDF **Insert/Merge**, and save.
  - *Portal-path note:* Secondary PDFs require separate portal read grants, and saving rewrites via a temporary FD in `pdf_worker` before atomic `QSaveFile` commit to the destination path.
- [ ] **Split PDF… into a Chosen Folder**:
  - Choose an output folder via the dialog (`QFileDialog::getExistingDirectory` portal grant) and split by page ranges and every-N pages.
  - *Portal-path note:* `splitDocumentToFiles()` in [`src/ui/MainWindow.cpp`](../src/ui/MainWindow.cpp) creates a private hidden staging folder (`.pdf_split_*`) inside the chosen directory, renders each part there, and calls `publishStagedFileWithoutReplace()`, which attempts `create_hard_link` first and falls back automatically to exclusive copy + `fsync` + staging unlink when hard links fail (`EXDEV`/`EPERM`/`EACCES`/`EOPNOTSUPP`, expected on portal/FUSE mounts). Verify all output files appear cleanly and no `.pdf_split_*` staging folder remains.
- [ ] **Print (`File -> Print…`)**:
  - Verify `org.freedesktop.portal.Print` opens the system print dialog and prints pages rendered via `renderPageForPrintSync` without D-Bus errors.

## Per-Release Verification Log

| Release / Tag | Date | Maintainer | Desktop / Portal Backend | Open | Save / Save As | Organize Pages | Split PDF | Print | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `v0.1.0-rc1` | _pending_ | _pending_ | _pending_ | Not run | Not run | Not run | Not run | Not run | Not yet executed on a real desktop session. |
