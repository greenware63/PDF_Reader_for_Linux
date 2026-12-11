#!/usr/bin/env python3
"""Release metadata resolution and CI-gate evaluation for .github/workflows/release.yml."""

import argparse
import json
import os
import re
import sys


TAG_RE = re.compile(r'^v([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?)\Z')
SEMVER_RE = re.compile(r'^[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?\Z')


def read_main_version(path):
    with open(path, 'r', encoding='utf-8') as f:
        text = f.read()
    matches = re.findall(r'setApplicationVersion\(\s*"([^"]+)"\s*\)', text)
    if len(matches) != 1:
        raise ValueError(f"{path}: expected exactly 1 setApplicationVersion(\"...\"), found {len(matches)}")
    version = matches[0]
    if not SEMVER_RE.match(version):
        raise ValueError(f"{path}: application version {version!r} does not match X.Y.Z[-pre]")
    return version


def resolve_release_meta(ref_type, ref_name, publish_input, main_cpp_path):
    """Return workflow output key/value pairs or raise ValueError on invalid/hostile input."""
    if ref_type is None or ref_name is None:
        raise ValueError("ref_type and ref_name are required")

    ref_type = ref_type.strip()
    if ref_type == 'tag':
        m = TAG_RE.match(ref_name)
        if not m:
            raise ValueError(f"Invalid release tag format: {ref_name!r}")
        tag = ref_name
        version = m.group(1)
        prerelease = '-' in version
        should_publish = True
        allow_development = prerelease
        run_ci_gate = True
    else:
        pub = (publish_input or 'false').strip().lower()
        if pub not in ('true', 'false', ''):
            raise ValueError(f"Invalid publish input: {publish_input!r} (expected 'true' or 'false')")
        should_publish = (pub == 'true')
        version = read_main_version(main_cpp_path)
        tag = f"v{version}"
        if not TAG_RE.match(tag):
            raise ValueError(f"Invalid derived release tag format: {tag!r}")
        prerelease = '-' in version
        allow_development = (not should_publish) or prerelease
        run_ci_gate = should_publish

    return {
        'tag': tag,
        'version': version,
        'prerelease': 'true' if prerelease else 'false',
        'should_publish': 'true' if should_publish else 'false',
        'allow_development': 'true' if allow_development else 'false',
        'run_ci_gate': 'true' if run_ci_gate else 'false',
    }


def load_required_checks(path):
    checks = []
    with open(path, 'r', encoding='utf-8') as f:
        for line in f:
            stripped = line.strip()
            if not stripped or stripped.startswith('#'):
                continue
            checks.append(stripped)
    if not checks:
        raise ValueError(f"{path}: no required check names listed")
    return checks


def evaluate_ci_gate(required_checks, check_runs):
    """Evaluate GitHub check-run objects against required_checks.

    Returns (ok: bool, report: dict) where report has keys:
    passed, missing, running, failed.
    When multiple check runs share a name (e.g. re-runs), the latest run by id wins.
    """
    latest_by_name = {}
    for run in check_runs:
        name = run.get('name')
        if not name:
            continue
        run_id = run.get('id', 0)
        prev = latest_by_name.get(name)
        if prev is None or run_id >= prev.get('id', 0):
            latest_by_name[name] = run

    passed = []
    missing = []
    running = []
    failed = []

    for req in required_checks:
        run = latest_by_name.get(req)
        if run is None:
            missing.append(req)
            continue
        status = run.get('status') or 'unknown'
        conclusion = run.get('conclusion')
        if status != 'completed':
            running.append(f"{req} ({status})")
        elif conclusion != 'success':
            failed.append(f"{req} ({conclusion or 'none'})")
        else:
            passed.append(req)

    ok = (not missing) and (not running) and (not failed)
    return ok, {
        'passed': passed,
        'missing': missing,
        'running': running,
        'failed': failed,
    }


def parse_check_runs_json(raw_text):
    """Parse one or more JSON payloads (handles `gh api --paginate` concatenated pages)."""
    decoder = json.JSONDecoder()
    idx = 0
    length = len(raw_text)
    runs = []
    while idx < length:
        while idx < length and raw_text[idx].isspace():
            idx += 1
        if idx >= length:
            break
        obj, end = decoder.raw_decode(raw_text, idx)
        idx = end
        if isinstance(obj, dict) and isinstance(obj.get('check_runs'), list):
            runs.extend(obj['check_runs'])
        elif isinstance(obj, list):
            runs.extend(obj)
        else:
            raise ValueError("Unexpected JSON structure for check runs")
    return runs


def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser(description='Resolve release workflow metadata or check CI gate.')
    parser.add_argument('--check-ci-gate', action='store_true', help='Evaluate check-runs JSON from stdin.')
    parser.add_argument(
        '--required-checks',
        default=os.path.join(repo_root, 'scripts', 'required_checks.txt'),
        help='Path to newline-delimited required check names.',
    )
    parser.add_argument('--ref-type', default=os.environ.get('REF_TYPE'))
    parser.add_argument('--ref-name', default=os.environ.get('REF_NAME'))
    parser.add_argument('--publish', default=os.environ.get('INPUT_PUBLISH', 'false'))
    parser.add_argument('--main-cpp', default=os.path.join(repo_root, 'main.cpp'))
    args = parser.parse_args()

    if args.check_ci_gate:
        try:
            required = load_required_checks(args.required_checks)
            raw = sys.stdin.read()
            check_runs = parse_check_runs_json(raw)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"ERROR: Failed to evaluate CI gate: {exc}", file=sys.stderr)
            return 1

        ok, report = evaluate_ci_gate(required, check_runs)
        if not ok:
            parts = []
            if report['missing']:
                parts.append("missing=[" + ", ".join(report['missing']) + "]")
            if report['running']:
                parts.append("running=[" + ", ".join(report['running']) + "]")
            if report['failed']:
                parts.append("failed=[" + ", ".join(report['failed']) + "]")
            print("ERROR: CI gate failed: " + "; ".join(parts), file=sys.stderr)
            return 1

        print(f"OK: CI gate passed ({len(report['passed'])}/{len(required)} required checks green): "
              + ", ".join(report['passed']))
        return 0

    try:
        meta = resolve_release_meta(args.ref_type, args.ref_name, args.publish, args.main_cpp)
    except (OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    for key, value in meta.items():
        print(f"{key}={value}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
