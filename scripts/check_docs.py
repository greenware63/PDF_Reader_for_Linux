#!/usr/bin/env python3
"""Documentation checks for docs/*.md and README.md.

Validates that:
1. No line-number citations (*.ext:NNN or #LNNN) appear in docs/*.md or README.md.
2. Backtick-aware paired citations (`file.(cpp|h|py)` (`sym1`, `sym2`, ...)) in
   docs/threat_model.md exist verbatim in the cited file (or as a CTest name).
3. Shape-based check: every backtick span in docs/*.md matching a test-title shape
   appears verbatim in a test source (test_*.cpp, tests/**/*.cpp, tests/**/*.py)
   or as a CTest name in CMakeLists.txt.
4. README CTest suite table matches all CTest names registered in CMakeLists.txt
   1:1 (with a vacuity guard on matched count).
5. README Docs Index lists every docs/*.md file.
6. README contains no hard-coded test or suite counts (e.g. "N Tests", "N CTest Entries").
7. Path-existence check: every relative markdown link target and every backticked
   repo path in README.md and docs/*.md must exist on disk (with a vacuity guard).
8. Vacuity guard: prints verified citation counts per doc and fails if
   docs/threat_model.md has zero verified citations.
"""

import glob
import os
import re
import sys


TEST_TITLE_SHAPE_RE = re.compile(
    r'^(?:\[TEST\s|TEST\s|Test\s+\d+:|Group\s+\d+\.\d+:|\[PART\s+\d+\])'
)

LINE_CITE_RE = re.compile(
    r'([A-Za-z0-9_./-]+\.(?:cpp|h|hpp|py|txt|md|yml|yaml|sh|cmake):\d+|#L\d+)'
)

TEST_COUNT_RE = re.compile(
    r'\b\d[\d,]*\+?\s+(?:(?:ctest|unit|integration|fuzz|automated|total)\s+)?'
    r'(?:tests?|test\s+(?:cases?|sections?|suites?|entries)|ctest\s+(?:entries|suites?|tests?)|suites?)\b',
    re.IGNORECASE,
)

MD_LINK_RE = re.compile(r'\[[^\]]*\]\(([^)\s]+)(?:\s+"[^"]*")?\)')

REPO_ROOT_PREFIX_RE = re.compile(
    r'^(?:\./)?(?:docs|src|include|tests|scripts|ci|\.github|\.devcontainer|packaging|resources)/[^\s`]+$'
)

KNOWN_ROOT_FILES = {
    'README.md',
    'CMakeLists.txt',
    'LICENSE',
    'main.cpp',
    'sample.pdf',
    'org.greenware.PDFReader.yaml',
    'project_status_report.md',
}


def expand_repo_path_token(token):
    """Expand a backticked repo path token (including `Name.h/.cpp` shorthands) into concrete paths."""
    clean = token.split('#', 1)[0].strip()
    if not clean or any(ch in clean for ch in ('*', '{', '<', '>')) or '...' in clean:
        return []
    m = re.match(r'^(.+)/([A-Za-z0-9_.-]+)(\.[A-Za-z0-9]+)/(\.[A-Za-z0-9]+)$', clean)
    if m and REPO_ROOT_PREFIX_RE.match(clean):
        base = f"{m.group(1)}/{m.group(2)}"
        return [base + m.group(3), base + m.group(4)]
    if REPO_ROOT_PREFIX_RE.match(clean):
        return [clean[2:] if clean.startswith('./') else clean]
    if clean in KNOWN_ROOT_FILES or re.match(r'^test_[A-Za-z0-9_]+\.cpp$', clean):
        return [clean]
    return []


def parse_readme_suite_table(readme_text):
    """Extract suite names from the README CTest suite table (`| Suite | ... |`)."""
    lines = readme_text.splitlines()
    for i, line in enumerate(lines):
        if re.match(r'^\|\s*Suite\s*\|', line):
            if i + 1 >= len(lines) or not re.match(r'^\|\s*[: -]+(?:\|\s*[: -]+)*\|?\s*$', lines[i + 1]):
                return None
            suites = []
            for row in lines[i + 2:]:
                stripped = row.strip()
                if not stripped.startswith('|'):
                    break
                cols = [c.strip() for c in stripped.split('|')[1:-1]]
                if cols:
                    name = cols[0].strip('`* ').strip()
                    if name:
                        suites.append(name)
            return suites
    return None


def extract_readme_docs_index(readme_text):
    """Return text of the `## Docs Index` section (up to the next `## ` heading)."""
    m = re.search(r'^##\s+Docs Index\s*$', readme_text, re.MULTILINE)
    if not m:
        return None
    rest = readme_text[m.end():]
    next_h2 = re.search(r'^##\s+', rest, re.MULTILINE)
    return rest[:next_h2.start()] if next_h2 else rest


def extract_paren_group(text, open_idx):
    """Return content inside (...) starting at open_idx, ignoring parens inside backticks."""
    depth = 0
    in_backtick = False
    i = open_idx
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == '`':
            in_backtick = not in_backtick
        elif not in_backtick:
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
                if depth == 0:
                    return text[open_idx + 1:i]
        i += 1
    return None


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.dirname(script_dir)

    doc_files = sorted(glob.glob(os.path.join(repo_root, 'docs', '*.md')))
    readme_path = os.path.join(repo_root, 'README.md')
    all_scan_files = list(doc_files)
    if os.path.exists(readme_path):
        all_scan_files.append(readme_path)

    errors = 0
    verified_counts = {}

    # 1. Line-number citation scan across docs/*.md and README.md
    for doc_path in all_scan_files:
        rel_doc = os.path.relpath(doc_path, repo_root).replace('\\', '/')
        with open(doc_path, 'r', encoding='utf-8', errors='ignore') as f:
            for lineno, line in enumerate(f, 1):
                for m in LINE_CITE_RE.finditer(line):
                    print(f"ERROR in {rel_doc}:{lineno}: Line-number citation forbidden: {m.group(0)}")
                    errors += 1

    # Load CMakeLists.txt for CTest names
    cmake_path = os.path.join(repo_root, 'CMakeLists.txt')
    cmake_text = ''
    if os.path.exists(cmake_path):
        with open(cmake_path, 'r', encoding='utf-8', errors='ignore') as cf:
            cmake_text = cf.read()

    def is_ctest_name(name):
        return bool(re.search(rf'add_test\s*\(\s*NAME\s+{re.escape(name)}\b', cmake_text))

    # 2. Backtick-aware paired citation check in docs/threat_model.md
    threat_model_path = os.path.join(repo_root, 'docs', 'threat_model.md')
    if os.path.exists(threat_model_path):
        rel_tm = 'docs/threat_model.md'
        verified_counts.setdefault(rel_tm, 0)
        with open(threat_model_path, 'r', encoding='utf-8') as f:
            tm_content = f.read()

        file_open_re = re.compile(r'`([A-Za-z0-9_./-]+\.(?:cpp|h|py))`\s*\(')
        for m in file_open_re.finditer(tm_content):
            cited_file = m.group(1)
            open_idx = m.end() - 1
            names_blob = extract_paren_group(tm_content, open_idx)
            if names_blob is None:
                print(f"ERROR in {rel_tm}: Unclosed parenthesis after `{cited_file}`")
                errors += 1
                continue

            full_path = os.path.normpath(os.path.join(repo_root, cited_file))
            if not os.path.exists(full_path):
                print(f"ERROR in {rel_tm}: Cited file not found: {cited_file}")
                errors += 1
                continue

            with open(full_path, 'r', encoding='utf-8', errors='ignore') as sf:
                src_text = sf.read()

            for sym in re.findall(r'`([^`]+)`', names_blob):
                lookup = sym[:-2] if sym.endswith('()') else sym
                if lookup not in src_text and not is_ctest_name(lookup):
                    print(f"ERROR in {rel_tm}: Symbol or test \"{sym}\" not found verbatim in {cited_file}")
                    errors += 1
                else:
                    verified_counts[rel_tm] += 1

    # 3. Shape-based test-title check across docs/*.md
    test_sources = []
    for pattern in [
        os.path.join(repo_root, 'test_*.cpp'),
        os.path.join(repo_root, 'tests', '**', '*.cpp'),
        os.path.join(repo_root, 'tests', '**', '*.py'),
    ]:
        test_sources.extend(glob.glob(pattern, recursive=True))

    test_corpus = []
    for ts in sorted(set(test_sources)):
        with open(ts, 'r', encoding='utf-8', errors='ignore') as tf:
            test_corpus.append(tf.read())
    combined_test_text = '\n'.join(test_corpus)

    fenced_block_re = re.compile(r'^```.*?^```', re.MULTILINE | re.DOTALL)
    inline_span_re = re.compile(r'(?<!`)`([^`\n]+)`(?!`)')

    for doc_path in doc_files:
        rel_doc = os.path.relpath(doc_path, repo_root).replace('\\', '/')
        verified_counts.setdefault(rel_doc, 0)
        with open(doc_path, 'r', encoding='utf-8', errors='ignore') as f:
            doc_text = fenced_block_re.sub('', f.read())
        for span in inline_span_re.findall(doc_text):
            if TEST_TITLE_SHAPE_RE.match(span):
                if span not in combined_test_text and not is_ctest_name(span):
                    print(f"ERROR in {rel_doc}: Test title \"{span}\" not found verbatim in any test source")
                    errors += 1
                else:
                    verified_counts[rel_doc] += 1

    # 4. README drift guards: CTest suite table, docs index coverage, no hard-coded counts
    if os.path.exists(readme_path):
        with open(readme_path, 'r', encoding='utf-8', errors='ignore') as rf:
            readme_text = rf.read()

        cmake_no_comments = re.sub(r'#.*', '', cmake_text)
        ctest_names = re.findall(r'add_test\s*\(\s*NAME\s+([A-Za-z0-9_.-]+)\b', cmake_no_comments)
        if not ctest_names:
            print("ERROR: Vacuity guard failed — 0 CTest entries parsed from CMakeLists.txt")
            errors += 1

        table_suites = parse_readme_suite_table(readme_text)
        if table_suites is None:
            print("ERROR in README.md: CTest suite table (`| Suite | ... |`) not found")
            errors += 1
        else:
            seen_suites = set()
            dup_suites = set()
            for s in table_suites:
                if s in seen_suites:
                    dup_suites.add(s)
                seen_suites.add(s)
            for d in sorted(dup_suites):
                print(f"ERROR in README.md: Duplicate suite entry in table: {d}")
                errors += 1

            ctest_set = set(ctest_names)
            for expected in ctest_names:
                if expected not in seen_suites:
                    print(f"ERROR in README.md: Registered CTest \"{expected}\" missing from suite table")
                    errors += 1
            for listed in table_suites:
                if listed not in ctest_set:
                    print(f"ERROR in README.md: Suite table entry \"{listed}\" is not registered in CMakeLists.txt")
                    errors += 1

            matched_suites = len(seen_suites & ctest_set)
            print(f"Matched README suites against CMakeLists.txt CTest entries: {matched_suites}/{len(ctest_names)}")
            if matched_suites != len(ctest_names) or len(table_suites) != len(ctest_names):
                print(
                    f"ERROR in README.md: CTest suite count mismatch (matched {matched_suites}, "
                    f"table rows {len(table_suites)}, registered CTest {len(ctest_names)})"
                )
                errors += 1

        docs_index = extract_readme_docs_index(readme_text)
        expected_docs = [os.path.relpath(p, repo_root).replace('\\', '/') for p in doc_files]
        if not expected_docs:
            print("ERROR: Vacuity guard failed — 0 docs/*.md files found")
            errors += 1
        if docs_index is None:
            print("ERROR in README.md: `## Docs Index` section not found")
            errors += 1
        else:
            matched_docs = 0
            for rel_doc in expected_docs:
                if re.search(rf'(?<![A-Za-z0-9_./-]){re.escape(rel_doc)}(?![A-Za-z0-9_./-])', docs_index):
                    matched_docs += 1
                else:
                    print(f"ERROR in README.md: `{rel_doc}` missing from Docs Index")
                    errors += 1
            for cited_doc in sorted(set(re.findall(r'docs/[A-Za-z0-9_.-]+\.md', docs_index))):
                if cited_doc not in expected_docs:
                    print(f"ERROR in README.md: Docs Index lists missing file `{cited_doc}`")
                    errors += 1
            print(f"Matched README Docs Index entries: {matched_docs}/{len(expected_docs)}")

        for lineno, line in enumerate(readme_text.splitlines(), 1):
            for m in TEST_COUNT_RE.finditer(line):
                print(f"ERROR in README.md:{lineno}: Hard-coded test/suite count forbidden: \"{m.group(0)}\"")
                errors += 1

    # 5. Path-existence check across README.md and docs/*.md
    paths_checked = 0
    for doc_path in all_scan_files:
        rel_doc = os.path.relpath(doc_path, repo_root).replace('\\', '/')
        doc_dir = os.path.dirname(os.path.abspath(doc_path))
        with open(doc_path, 'r', encoding='utf-8', errors='ignore') as pf:
            stripped_text = fenced_block_re.sub('', pf.read())

        for m in MD_LINK_RE.finditer(stripped_text):
            target = m.group(1)
            if target.startswith(('http://', 'https://', 'mailto:', '#')):
                continue
            clean = target.split('#', 1)[0]
            if not clean:
                continue
            resolved = os.path.normpath(os.path.join(doc_dir, clean))
            paths_checked += 1
            if not os.path.exists(resolved):
                print(f"ERROR in {rel_doc}: Broken relative markdown link `{target}`")
                errors += 1

        for m in inline_span_re.finditer(stripped_text):
            prefix = stripped_text[max(0, m.start() - 24):m.start()].lower()
            if 'for example' in prefix:
                continue
            for rel_candidate in expand_repo_path_token(m.group(1)):
                paths_checked += 1
                full_candidate = os.path.normpath(os.path.join(repo_root, rel_candidate))
                if not os.path.exists(full_candidate):
                    print(f"ERROR in {rel_doc}: Nonexistent repo path in backticks: `{m.group(1)}`")
                    errors += 1

    print(f"Checked README & docs/*.md paths: {paths_checked}")
    if paths_checked == 0:
        print("ERROR: Vacuity guard failed — 0 relative links or repo paths checked")
        errors += 1

    # 6. Vacuity guard & per-doc summary
    print("Verified citation counts per doc:")
    for doc_name in sorted(verified_counts):
        print(f"  {doc_name}: {verified_counts[doc_name]}")

    if verified_counts.get('docs/threat_model.md', 0) == 0:
        print("ERROR: Vacuity guard failed — 0 verified citations in docs/threat_model.md")
        errors += 1

    print(f"Docs check errors: {errors}")
    if errors > 0:
        sys.exit(1)
    print("ALL DOCS CHECKS PASSED!")


if __name__ == '__main__':
    main()
