# Releasing PDF Reader Workstation

This document describes the release preparation, automated GitHub Actions build/publication flow, and end-user verification steps for `.flatpak` bundles.

## 1. Pre-Release Checklist

All versioned files must agree before tagging:

1. **Update [`CHANGELOG.md`](../CHANGELOG.md):** Add or finalize the top `## [X.Y.Z] - YYYY-MM-DD` section. The release workflow extracts GitHub Release notes directly from this matching heading.
2. **Update [`main.cpp`](../main.cpp):** Set `app.setApplicationVersion("X.Y.Z")`.
3. **Update [`resources/org.greenware.PDFReader.metainfo.xml`](../resources/org.greenware.PDFReader.metainfo.xml):**
   - Set `<release version="X.Y.Z" date="YYYY-MM-DD">` as the first entry under `<releases>`.
   - Drop `type="development"` for a stable release (keep `type="development"` only for pre-releases or unreleased development snapshots).
4. **Run local validation checks:**
   ```bash
   python3 scripts/check_version_consistency.py --tag vX.Y.Z
   python3 scripts/validate_matrix.py
   python3 scripts/check_docs.py
   python3 scripts/check_page_geometry_conversions.py
   desktop-file-validate resources/org.greenware.PDFReader.desktop
   appstreamcli validate --no-net --strict resources/org.greenware.PDFReader.metainfo.xml
   bash scripts/test_flatpak_sandbox.sh
   ```
5. **Merge into `main`:** Merge the release-prep PR into `main` and confirm all required checks on `main` are green.
6. **Optional dry run before tagging:** Trigger [`.github/workflows/release.yml`](../.github/workflows/release.yml) via `workflow_dispatch` (`publish: false`) to build the `.flatpak` bundle, verify its sandbox smoke tests, and inspect the uploaded workflow artifact without publishing a GitHub Release.

## 2. Tagging and Publishing

Ensure local `main` matches `origin/main` (the release workflow refuses to publish unless the tagged commit is an ancestor of `origin/main`):

```bash
git checkout main
git pull --ff-only origin main
git tag -a vX.Y.Z -m "Release vX.Y.Z"
git push origin vX.Y.Z
```

## 3. What the Release Workflow Does

[`.github/workflows/release.yml`](../.github/workflows/release.yml) runs on pushes of `v*.*.*` tags and `workflow_dispatch` runs:

1. Verifies version consistency (`scripts/check_version_consistency.py --tag ...`).
2. Installs `flatpak`, `flatpak-builder`, and the pinned `org.kde.Platform//6.10` and `org.kde.Sdk//6.10` runtime/SDK from Flathub.
3. Builds [`packaging/flatpak/org.greenware.PDFReader.yaml`](../packaging/flatpak/org.greenware.PDFReader.yaml) into an OSTree repository and exports a single-file bundle with `--runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo` so `flatpak install` can fetch the KDE runtime automatically.
4. Computes `<bundle>.sha256`.
5. Installs the `.flatpak` bundle into an isolated user Flatpak installation and runs the same sandbox smoke checks as [`.github/workflows/flatpak.yml`](../.github/workflows/flatpak.yml) (`pdf_worker --isolation-selftest` asserting Landlock/seccomp enforcement and headless `QT_QPA_PLATFORM=offscreen` launch with `--version`).
6. Extracts release notes from the matching `CHANGELOG.md` section and uploads the bundle and `.sha256` as workflow artifacts.
7. On tag pushes (or `workflow_dispatch` with `publish: true`), a least-privilege publish job (`contents: write`) verifies the target commit is on `main`'s history and runs `gh release create`, attaching the `.flatpak` bundle, checksum, and generated notes (marked pre-release when the tag contains `-`).

## 4. Installing and Verifying a Release Bundle

Release `.flatpak` bundles are currently **unsigned**; always verify the SHA-256 checksum downloaded alongside the bundle before installing:

```bash
sha256sum -c org.greenware.PDFReader-vX.Y.Z-x86_64.flatpak.sha256
flatpak remote-add --if-not-exists --user flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user org.greenware.PDFReader-vX.Y.Z-x86_64.flatpak
flatpak run org.greenware.PDFReader
```
