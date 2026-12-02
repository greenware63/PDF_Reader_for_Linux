#!/usr/bin/env python3
"""Reject production page-axis inversions outside the shared geometry converters."""

from pathlib import Path
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
CONVERTER = (ROOT / "include" / "engine" / "PageGeometry.h").resolve()
INVERSION = re.compile(
    r"\b(?:[A-Za-z_]\w*\.)*(?:[A-Za-z_]*?(?:height|width|top|right)(?:points|pixels|px)?|page[hw]|[hw])"
    r"\s*-\s*(?:[A-Za-z_]\w*\.)*(?:[A-Za-z_]\w*[xy]|[xy])\b(?!\s*\.)",
    re.IGNORECASE,
)


def has_banned_inversion(source: str) -> bool:
    return INVERSION.search(source) is not None


def tracked_source_files():
    result = subprocess.run(
        ["git", "-C", str(ROOT), "ls-files", "--cached", "--others", "--exclude-standard"],
        check=True,
        capture_output=True,
        text=True,
    )
    suffixes = {".h", ".hpp", ".cpp", ".cc", ".cxx", ".c"}
    for relative_path in result.stdout.splitlines():
        path = ROOT / relative_path
        if (path.suffix.lower() in suffixes and path.is_file() and
                path.resolve() != CONVERTER and
                (path.is_relative_to(ROOT / "src") or path.is_relative_to(ROOT / "include"))):
            yield path


def main() -> int:
    mutations = (
        "pl.heightPoints - ay",
        "pl.heightPoints - pt.y",
        "pl.heightPoints - maxY",
        "pl.heightPoints - py",
        "heightPoints - y",
        "pageWidth - px",
        "pl.widthPoints - maxX",
        "pageHeight - pageY",
    )
    for mutation in mutations:
        if not has_banned_inversion(mutation):
            print(f"drift guard self-test missed historic conversion: {mutation}", file=sys.stderr)
            return 1
    if has_banned_inversion("const double baseline = (height - fontSize) / 2.0;"):
        print("drift guard self-test rejected a non-coordinate height expression", file=sys.stderr)
        return 1
    print("[ok] drift guard detects bare/qualified historic height and width conversions")

    violations = []
    for path in tracked_source_files():
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for line_number, line in enumerate(text.splitlines(), start=1):
            if INVERSION.search(line):
                violations.append(f"{path.relative_to(ROOT)}:{line_number}: {line.strip()}")

    if violations:
        print("page-axis conversion must use PageGeometry.h:", file=sys.stderr)
        print("\n".join(violations), file=sys.stderr)
        return 1
    print("[ok] no production page-axis conversion outside PageGeometry.h")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
