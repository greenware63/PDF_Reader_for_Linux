# Releasing PDF Reader Workstation

This document describes the pre-release and stable release preparation, automated GitHub Actions build/CI-gate/publication flow, rollback of a bad pre-release, and end-user verification steps for `.flatpak` bundles.

## 1. Pre-Release vs. Stable Release Preparation

All versioned files must agree before tagging:

1. **Complete the manual Flatpak portal checklist first:** Before cutting a stable release, execute [`docs/FLATPAK_MANUAL_CHECKLIST.md`](FLATPAK_MANUAL_CHECKLIST.md) on a real Linux desktop (FileChooser open, Save/Save As, Organize Pages, Split PDF into a chosen folder, Print) and record the results table.
2. **Update [`CHANGELOG.md`](../CHANGELOG.md):** Add or finalize the top `## [X.Y.Z] - YYYY-MM-DD` (or `## [X.Y.Z-rc1] - YYYY-MM-DD` for a pre-release) section. The release workflow extracts GitHub Release notes directly from this matching heading.
3. **Update [`main.cpp`](../main.cpp):** Set `app.setApplicationVersion("X.Y.Z")` (or `"X.Y.Z-rc1"` for a pre-release).
4. **Update [`resources/org.greenware.PDFReader.metainfo.xml`](../resources/org.greenware.PDFReader.metainfo.xml):**
   - Set `<release version="X.Y.Z" date="YYYY-MM-DD">` as the first entry under `<releases>`.
   - **Pre-release tags (hyphenated, e.g. `v0.1.0-rc1`):** Keep `type="development"` on the newest `<release>`. [`scripts/release_meta.py`](../scripts/release_meta.py) enables `--allow-development` automatically for hyphenated tags.
   - **Stable tags (plain `vX.Y.Z`):** Drop `type="development"` before tagging; [`scripts/check_version_consistency.py`](../scripts/check_version_consistency.py) refuses plain tags while `type="development"` is still present.
5. **Run local validation checks:**
   ```bash
   # Pre-release check:
   python3 scripts/check_version_consistency.py --tag vX.Y.Z-rc1 --allow-development
   # Stable release check (fails if type="development" is still present):
   python3 scripts/check_version_consistency.py --tag vX.Y.Z
   python3 scripts/test_release_meta.py
   python3 scripts/validate_matrix.py
   python3 scripts/check_docs.py
   python3 scripts/check_page_geometry_conversions.py
   desktop-file-validate resources/org.greenware.PDFReader.desktop
   appstreamcli validate --no-net --strict resources/org.greenware.PDFReader.metainfo.xml
   bash scripts/test_flatpak_sandbox.sh
   ```
6. **Merge into `main` and wait for CI:** Merge the release-prep PR into `main` and wait for all five required CI checks listed in [`scripts/required_checks.txt`](../scripts/required_checks.txt) to complete successfully on the merge commit.
7. **Optional dry run before tagging:** Trigger [`.github/workflows/release.yml`](../.github/workflows/release.yml) via `workflow_dispatch` (`publish: false`) to build the `.flatpak` bundle, verify its sandbox smoke tests, and inspect the uploaded workflow artifact without running the CI gate or publishing a GitHub Release.

## 2. Tagging and Publishing

Recommended sequence for a new release: run [`docs/FLATPAK_MANUAL_CHECKLIST.md`](FLATPAK_MANUAL_CHECKLIST.md), test the publish pipeline with a pre-release tag (e.g. `v0.1.0-rc1`), verify the published pre-release asset and checksum, then flip `type="development"` off and tag `v0.1.0`.

Ensure local `main` matches `origin/main` (the release workflow refuses to publish unless the tagged commit is an ancestor of `origin/main` and all required checks in [`scripts/required_checks.txt`](../scripts/required_checks.txt) are green on that commit):

```bash
git checkout main
git pull --ff-only origin main
git tag -a vX.Y.Z-rc1 -m "Release vX.Y.Z-rc1"
git push origin vX.Y.Z-rc1
```

## 3. What the Release Workflow Does

[`.github/workflows/release.yml`](../.github/workflows/release.yml) runs on pushes of `v*.*.*` tags and `workflow_dispatch` runs:

1. Resolves tag, version, pre-release, `--allow-development`, and CI-gate flags via [`scripts/release_meta.py`](../scripts/release_meta.py) (all workflow refs and inputs are passed via `env:` and validated against a strict regex) and verifies consistency with [`scripts/check_version_consistency.py`](../scripts/check_version_consistency.py).
2. **CI gate (skipped on dry runs):** In the build job (`checks: read`), queries GitHub check runs on `GITHUB_SHA` and requires every job listed in [`scripts/required_checks.txt`](../scripts/required_checks.txt) (the five [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) jobs; not the path-filtered Flatpak job) to be `completed` with `conclusion=success`, failing fast with missing, running, and failed job lists otherwise.
3. Installs `flatpak`, `flatpak-builder`, and the pinned `org.kde.Platform//6.10` and `org.kde.Sdk//6.10` runtime/SDK from Flathub.
4. Builds [`packaging/flatpak/org.greenware.PDFReader.yaml`](../packaging/flatpak/org.greenware.PDFReader.yaml) into an OSTree repository and exports a single-file bundle with `--runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo` so `flatpak install` can fetch the KDE runtime automatically.
5. Computes `<bundle>.sha256`.
6. Installs the `.flatpak` bundle into an isolated fresh user Flatpak installation and runs the same sandbox smoke checks as [`.github/workflows/flatpak.yml`](../.github/workflows/flatpak.yml) (`pdf_worker --isolation-selftest` asserting Landlock/seccomp enforcement and headless `QT_QPA_PLATFORM=offscreen` launch with `--version`).
7. Extracts release notes from the matching `CHANGELOG.md` section and uploads the bundle and `.sha256` as workflow artifacts.
8. On tag pushes (or `workflow_dispatch` with `publish: true`), a least-privilege publish job (`contents: write` only) verifies the target commit is on `main`'s history and runs `gh release create`, attaching the `.flatpak` bundle, checksum, and generated notes (marked `--prerelease` when the tag contains `-`).

## 4. Removing a Bad Pre-Release

If a pre-release (e.g. `v0.1.0-rc1`) has a broken artifact or metadata issue, delete the GitHub Release first and then remove the tag remotely and locally:

```bash
gh release delete v0.1.0-rc1 --yes
git push origin :refs/tags/v0.1.0-rc1
git tag -d v0.1.0-rc1
```

## 5. Installing and Verifying a Release Bundle

Release `.flatpak` bundles are currently **unsigned**; always verify the SHA-256 checksum downloaded alongside the bundle before installing:

```bash
sha256sum -c org.greenware.PDFReader-vX.Y.Z-x86_64.flatpak.sha256
flatpak remote-add --if-not-exists --user flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user org.greenware.PDFReader-vX.Y.Z-x86_64.flatpak
flatpak run org.greenware.PDFReader
```
