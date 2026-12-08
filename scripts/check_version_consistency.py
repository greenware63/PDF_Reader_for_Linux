#!/usr/bin/env python3
"""Verify release version consistency across main.cpp, metainfo.xml, CHANGELOG.md, and an optional tag."""

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET


SEMVER_RE = re.compile(r'^[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$')
DATE_RE = re.compile(r'^[0-9]{4}-[0-9]{2}-[0-9]{2}$')
TAG_RE = re.compile(r'^v([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?)$')


def read_main_version(path):
    with open(path, 'r', encoding='utf-8') as f:
        text = f.read()
    matches = re.findall(r'setApplicationVersion\(\s*"([^"]+)"\s*\)', text)
    if len(matches) != 1:
        raise ValueError(f"{path}: expected exactly 1 setApplicationVersion(\"...\"), found {len(matches)}")
    version = matches[0].strip()
    if not SEMVER_RE.match(version):
        raise ValueError(f"{path}: application version {version!r} does not look like X.Y.Z[-pre]")
    return version


def read_metainfo_version(path):
    tree = ET.parse(path)
    root = tree.getroot()
    releases = root.find('releases')
    if releases is None:
        raise ValueError(f"{path}: missing <releases> element")
    release_elems = releases.findall('release')
    if not release_elems:
        raise ValueError(f"{path}: <releases> contains no <release> elements")
    newest = release_elems[0]
    version = (newest.attrib.get('version') or '').strip()
    date = (newest.attrib.get('date') or '').strip()
    release_type = (newest.attrib.get('type') or '').strip()
    if not version:
        raise ValueError(f"{path}: newest <release> is missing version attribute")
    if not SEMVER_RE.match(version):
        raise ValueError(f"{path}: newest <release> version {version!r} does not look like X.Y.Z[-pre]")
    if not DATE_RE.match(date):
        raise ValueError(f"{path}: newest <release> date {date!r} must match YYYY-MM-DD")
    return version, release_type


def read_changelog_version(path):
    with open(path, 'r', encoding='utf-8') as f:
        text = f.read()
    for line in text.splitlines():
        m = re.match(r'^##\s+\[([^\]]+)\](?:\s+-\s+([0-9]{4}-[0-9]{2}-[0-9]{2}))?\s*$', line.strip())
        if m:
            version = m.group(1).strip()
            if not SEMVER_RE.match(version):
                raise ValueError(f"{path}: top changelog entry [{version}] is not a release version X.Y.Z[-pre]")
            return version
    raise ValueError(f"{path}: no top-level '## [X.Y.Z]' release heading found")


def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser(description='Check version consistency across release metadata files.')
    parser.add_argument('--tag', default=None, help='Optional release tag (must match vX.Y.Z[-pre])')
    parser.add_argument(
        '--allow-development',
        action='store_true',
        help='Allow type="development" on newest metainfo <release> when checking a tag (dry runs only)',
    )
    parser.add_argument('--main-cpp', default=os.path.join(repo_root, 'main.cpp'))
    parser.add_argument(
        '--metainfo',
        default=os.path.join(repo_root, 'resources', 'org.greenware.PDFReader.metainfo.xml'),
    )
    parser.add_argument('--changelog', default=os.path.join(repo_root, 'CHANGELOG.md'))
    args = parser.parse_args()

    try:
        main_ver = read_main_version(args.main_cpp)
        meta_ver, meta_type = read_metainfo_version(args.metainfo)
        changelog_ver = read_changelog_version(args.changelog)
    except (OSError, ET.ParseError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    versions = {
        'main.cpp': main_ver,
        'metainfo.xml': meta_ver,
        'CHANGELOG.md': changelog_ver,
    }

    if args.tag is not None:
        m = TAG_RE.match(args.tag.strip())
        if not m:
            print(f"ERROR: tag {args.tag!r} must match vX.Y.Z[-pre]", file=sys.stderr)
            return 1
        if meta_type == 'development' and not args.allow_development:
            print(
                f"ERROR: {args.metainfo}: newest <release> is still marked type=\"development\" for tag {args.tag!r}",
                file=sys.stderr,
            )
            return 1
        versions['--tag'] = m.group(1)

    unique = set(versions.values())
    if len(unique) != 1:
        details = ', '.join(f"{k}={v}" for k, v in versions.items())
        print(f"ERROR: Version mismatch: {details}", file=sys.stderr)
        return 1

    resolved = next(iter(unique))
    print(f"OK: Versions match ({resolved}): " + ', '.join(f"{k}={v}" for k, v in versions.items()))
    return 0


if __name__ == '__main__':
    sys.exit(main())
