#!/usr/bin/env python3
"""Unit tests for scripts/release_meta.py and pre-release integration with check_version_consistency.py."""

import os
import subprocess
import sys
import tempfile
import unittest

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)
sys.path.insert(0, SCRIPT_DIR)

import release_meta  # noqa: E402


def write_file(path, content):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(content)


class ReleaseMetaTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.main_cpp = os.path.join(self.tmp.name, 'main.cpp')
        write_file(self.main_cpp, 'int main() { app.setApplicationVersion("0.1.0"); }\n')

    def tearDown(self):
        self.tmp.cleanup()

    def test_plain_release_tag(self):
        meta = release_meta.resolve_release_meta('tag', 'v0.1.0', 'false', self.main_cpp)
        self.assertEqual(meta, {
            'tag': 'v0.1.0',
            'version': '0.1.0',
            'prerelease': 'false',
            'should_publish': 'true',
            'allow_development': 'false',
            'run_ci_gate': 'true',
        })

    def test_prerelease_tags_allow_development(self):
        for tag, expected_ver in [('v0.1.0-rc1', '0.1.0-rc1'), ('v1.2.3-beta.2', '1.2.3-beta.2')]:
            meta = release_meta.resolve_release_meta('tag', tag, 'false', self.main_cpp)
            self.assertEqual(meta['tag'], tag)
            self.assertEqual(meta['version'], expected_ver)
            self.assertEqual(meta['prerelease'], 'true')
            self.assertEqual(meta['should_publish'], 'true')
            self.assertEqual(meta['allow_development'], 'true')
            self.assertEqual(meta['run_ci_gate'], 'true')

    def test_branch_dry_run_skips_publish_and_ci_gate(self):
        meta = release_meta.resolve_release_meta('branch', 'chore/release-rc-support', 'false', self.main_cpp)
        self.assertEqual(meta, {
            'tag': 'v0.1.0',
            'version': '0.1.0',
            'prerelease': 'false',
            'should_publish': 'false',
            'allow_development': 'true',
            'run_ci_gate': 'false',
        })

    def test_branch_publish_true_plain_and_prerelease(self):
        meta = release_meta.resolve_release_meta('branch', 'main', 'true', self.main_cpp)
        self.assertEqual(meta['should_publish'], 'true')
        self.assertEqual(meta['allow_development'], 'false')
        self.assertEqual(meta['run_ci_gate'], 'true')

        write_file(self.main_cpp, 'int main() { app.setApplicationVersion("0.1.0-rc1"); }\n')
        meta_rc = release_meta.resolve_release_meta('branch', 'main', 'true', self.main_cpp)
        self.assertEqual(meta_rc['tag'], 'v0.1.0-rc1')
        self.assertEqual(meta_rc['prerelease'], 'true')
        self.assertEqual(meta_rc['should_publish'], 'true')
        self.assertEqual(meta_rc['allow_development'], 'true')
        self.assertEqual(meta_rc['run_ci_gate'], 'true')

    def test_hostile_tags_rejected(self):
        hostile = [
            'v1.0.0$(id)',
            'v1.0.0;rm',
            'v1.0.0;rm -rf /',
            'v1.0.0`id`',
            'v1.0.0|cat',
            'v1.0.0\nid',
            'v1.0.0-rc1\n',
            '1.0.0',
            'v1.0',
            'v1.0.0-',
            'main',
            '',
        ]
        for bad in hostile:
            with self.subTest(tag=bad):
                with self.assertRaises(ValueError):
                    release_meta.resolve_release_meta('tag', bad, 'false', self.main_cpp)

    def test_invalid_publish_input_rejected(self):
        with self.assertRaises(ValueError):
            release_meta.resolve_release_meta('branch', 'main', 'yes', self.main_cpp)

    def test_prerelease_and_plain_tag_version_consistency_integration(self):
        meta_xml = os.path.join(self.tmp.name, 'meta.xml')
        changelog = os.path.join(self.tmp.name, 'CHANGELOG.md')
        checker = os.path.join(SCRIPT_DIR, 'check_version_consistency.py')

        # Pre-release tag with type="development" succeeds when --allow-development is passed (as release_meta sets)
        write_file(self.main_cpp, 'app.setApplicationVersion("0.1.0-rc1");\n')
        write_file(meta_xml, '<component><releases><release version="0.1.0-rc1" date="2026-12-09" type="development"/></releases></component>\n')
        write_file(changelog, '# Changelog\n\n## [0.1.0-rc1] - 2026-12-09\n')

        meta_rc = release_meta.resolve_release_meta('tag', 'v0.1.0-rc1', 'false', self.main_cpp)
        cmd = [sys.executable, checker, '--main-cpp', self.main_cpp, '--metainfo', meta_xml, '--changelog', changelog, '--tag', meta_rc['tag']]
        if meta_rc['allow_development'] == 'true':
            cmd.append('--allow-development')
        res = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)

        # Plain release tag with type="development" MUST fail because allow_development is false
        write_file(self.main_cpp, 'app.setApplicationVersion("0.1.0");\n')
        write_file(meta_xml, '<component><releases><release version="0.1.0" date="2026-12-09" type="development"/></releases></component>\n')
        write_file(changelog, '# Changelog\n\n## [0.1.0] - 2026-12-09\n')

        meta_plain = release_meta.resolve_release_meta('tag', 'v0.1.0', 'false', self.main_cpp)
        self.assertEqual(meta_plain['allow_development'], 'false')
        cmd_plain = [sys.executable, checker, '--main-cpp', self.main_cpp, '--metainfo', meta_xml, '--changelog', changelog, '--tag', meta_plain['tag']]
        res_plain = subprocess.run(cmd_plain, capture_output=True, text=True)
        self.assertNotEqual(res_plain.returncode, 0)
        self.assertIn('type="development"', res_plain.stderr)


class CiGateTests(unittest.TestCase):
    def test_required_checks_file_matches_five_ci_jobs(self):
        required = release_meta.load_required_checks(os.path.join(SCRIPT_DIR, 'required_checks.txt'))
        self.assertEqual(required, [
            'Ubuntu 24.04 (Release)',
            'Ubuntu 24.04 (AddressSanitizer)',
            'Ubuntu 24.04 (ThreadSanitizer)',
            'Shipping config (test hooks OFF)',
            'Docs checks',
        ])
        self.assertNotIn('Flatpak (org.kde.Platform 6.10)', required)

    def test_ci_gate_all_green_passes(self):
        req = ['A', 'B']
        runs = [
            {'id': 1, 'name': 'A', 'status': 'completed', 'conclusion': 'success'},
            {'id': 2, 'name': 'B', 'status': 'completed', 'conclusion': 'success'},
        ]
        ok, report = release_meta.evaluate_ci_gate(req, runs)
        self.assertTrue(ok)
        self.assertEqual(report['passed'], ['A', 'B'])

    def test_ci_gate_reports_missing_running_and_failed(self):
        req = ['MissingJob', 'RunningJob', 'FailedJob', 'PassedJob']
        runs = [
            {'id': 1, 'name': 'RunningJob', 'status': 'in_progress', 'conclusion': None},
            {'id': 2, 'name': 'FailedJob', 'status': 'completed', 'conclusion': 'failure'},
            {'id': 3, 'name': 'PassedJob', 'status': 'completed', 'conclusion': 'success'},
        ]
        ok, report = release_meta.evaluate_ci_gate(req, runs)
        self.assertFalse(ok)
        self.assertEqual(report['missing'], ['MissingJob'])
        self.assertEqual(report['running'], ['RunningJob (in_progress)'])
        self.assertEqual(report['failed'], ['FailedJob (failure)'])
        self.assertEqual(report['passed'], ['PassedJob'])

    def test_ci_gate_fails_on_missing_only(self):
        ok, report = release_meta.evaluate_ci_gate(
            ['PassedJob', 'MissingJob'],
            [{'id': 1, 'name': 'PassedJob', 'status': 'completed', 'conclusion': 'success'}],
        )
        self.assertFalse(ok)
        self.assertEqual(report['missing'], ['MissingJob'])

    def test_ci_gate_fails_on_running_only(self):
        ok, report = release_meta.evaluate_ci_gate(
            ['PassedJob', 'RunningJob'],
            [
                {'id': 1, 'name': 'PassedJob', 'status': 'completed', 'conclusion': 'success'},
                {'id': 2, 'name': 'RunningJob', 'status': 'queued', 'conclusion': None},
            ],
        )
        self.assertFalse(ok)
        self.assertEqual(report['running'], ['RunningJob (queued)'])

    def test_ci_gate_fails_on_failed_only(self):
        ok, report = release_meta.evaluate_ci_gate(
            ['PassedJob', 'FailedJob'],
            [
                {'id': 1, 'name': 'PassedJob', 'status': 'completed', 'conclusion': 'success'},
                {'id': 2, 'name': 'FailedJob', 'status': 'completed', 'conclusion': 'timed_out'},
            ],
        )
        self.assertFalse(ok)
        self.assertEqual(report['failed'], ['FailedJob (timed_out)'])

    def test_ci_gate_uses_latest_run_id_on_rerun(self):
        req = ['JobA', 'JobB']
        runs = [
            {'id': 10, 'name': 'JobA', 'status': 'completed', 'conclusion': 'failure'},
            {'id': 20, 'name': 'JobA', 'status': 'completed', 'conclusion': 'success'},
            {'id': 15, 'name': 'JobB', 'status': 'completed', 'conclusion': 'success'},
            {'id': 25, 'name': 'JobB', 'status': 'completed', 'conclusion': 'cancelled'},
        ]
        ok, report = release_meta.evaluate_ci_gate(req, runs)
        self.assertFalse(ok)
        self.assertEqual(report['passed'], ['JobA'])
        self.assertEqual(report['failed'], ['JobB (cancelled)'])

    def test_parse_paginated_check_runs_json(self):
        payload = (
            '{"total_count":2,"check_runs":[{"id":1,"name":"A","status":"completed","conclusion":"success"}]}\n'
            '{"total_count":2,"check_runs":[{"id":2,"name":"B","status":"completed","conclusion":"success"}]}\n'
        )
        runs = release_meta.parse_check_runs_json(payload)
        self.assertEqual(len(runs), 2)
        ok, _ = release_meta.evaluate_ci_gate(['A', 'B'], runs)
        self.assertTrue(ok)


if __name__ == '__main__':
    unittest.main(verbosity=2)
