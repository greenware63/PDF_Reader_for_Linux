#!/usr/bin/env python3
"""Reject page-axis inversions outside the shared page-geometry converters."""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
CONVERTER = (ROOT / "include" / "engine" / "PageGeometry.h").resolve()
SOURCE_DIRS = (ROOT / "src", ROOT / "include")
INVERSION = re.compile(
    r"\b(?:[A-Za-z_]\w*(?:height|width|top|right)(?:points)?|page[hw]|[hw])"
    r"\s*-\s*(?:[A-Za-z_]\w*\.)?[A-Za-z_]\w*[xy]\b",
    re.IGNORECASE,
)


def has_banned_inversion(source: str) -> bool:
    return INVERSION.search(source) is not None


def main() -> int:
    if not has_banned_inversion("const auto displayY = pageHeight - pageY;"):
        print("drift guard self-test failed to detect a page-axis inversion", file=sys.stderr)
        return 1
    if has_banned_inversion("const double baseline = (height - fontSize) / 2.0;"):
        print("drift guard self-test rejected a non-coordinate height expression", file=sys.stderr)
        return 1
    print("[ok] drift guard detects page-axis inversion mutations")

    violations = []
    for source_dir in SOURCE_DIRS:
        for path in source_dir.rglob("*"):
            if not path.is_file() or path.suffix not in {".h", ".hpp", ".cpp", ".cc", ".cxx"}:
                continue
            if path.resolve() == CONVERTER:
                continue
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
    print("[ok] no page-axis conversion outside PageGeometry.h")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
