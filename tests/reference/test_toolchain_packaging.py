"""Check offline image input integrity and bootstrap's fail-closed behavior.

These tests tie the small Docker context to the measured dependency locks, so a
future pin update cannot silently omit an install input or reinclude every audit
archive. Artifact verification uses small temporary files, never network access.
The actual selective tool installation is exercised by all Linux CI presets.
"""
import hashlib
import json
import pathlib
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = pathlib.Path(__file__).resolve().parents[2]
VERIFY = runpy.run_path(str(ROOT / 'tools/bootstrap'))['verify']


class ToolchainPackagingTests(unittest.TestCase):
    """Guard the boundary between the full audit cache and image install inputs."""

    def test_install_manifest_matches_lock_and_context(self):
        """Every admitted archive has a locked hash; audit sources stay excluded."""
        artifacts = json.loads((ROOT / 'dependencies.lock.json').read_text())['artifacts']
        locked = {item['file']: item for item in artifacts}
        manifest = {}
        for line in (ROOT / 'dev/archives.sha256').read_text().splitlines():
            digest, name = line.split()
            self.assertNotIn(name, manifest)
            manifest[name] = digest
            self.assertEqual(digest, locked[name]['sha256'])
        # Explicit lines are intentional: a broad archive glob defeats the bound.
        rules = (ROOT / '.dockerignore').read_text().splitlines()
        prefix = '!.cache/archives/'
        admitted = {line[len(prefix):] for line in rules if line.startswith(prefix) and line != prefix}
        self.assertEqual(admitted, set(manifest))
        audit = {item['file'] for item in artifacts if item.get('purpose', '').startswith('retained-source-audit')}
        self.assertTrue(audit)
        self.assertTrue(audit.isdisjoint(admitted))
        self.assertEqual(set(locked), admitted | audit)

    def test_os_install_manifest_matches_lock(self):
        """The complete pinned OS package closure still has exact image checksums."""
        packages = json.loads((ROOT / 'dev/os-packages.lock.json').read_text())['packages']
        manifest = dict(line.split()[::-1] for line in (ROOT / 'dev/os.sha256').read_text().splitlines())
        self.assertEqual(manifest, {item['file']: item['sha256'] for item in packages})

    def test_artifact_verification_rejects_corruption(self):
        """Both same-size tampering and truncation must fail before installation."""
        payload = b'locked archive fixture'
        entry = {'size': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}
        with tempfile.TemporaryDirectory() as temporary:
            path = pathlib.Path(temporary) / 'archive'
            path.write_bytes(payload)
            VERIFY(path, entry)
            for corrupted in (b'x' * len(payload), payload[:-1]):
                path.write_bytes(corrupted)
                with self.assertRaisesRegex(SystemExit, 'HASH_MISMATCH:'):
                    VERIFY(path, entry)

    def test_superseded_os_package_falls_back_to_launchpad(self):
        """A locked URL that is gone is fetched by file name from Launchpad, or provisioning fails."""
        fetch = runpy.run_path(str(ROOT / 'tools/bootstrap_os'))['fetch']
        for available, asked in ((('archive', 'launchpad'), 1), (('launchpad',), 2), ((), 2)):
            calls = []

            def curl(command, available=available, calls=calls):
                calls.append(command[4])
                return mock.Mock(returncode=0 if any(a in command[4] for a in available) else 22)

            with mock.patch('subprocess.run', curl), mock.patch('builtins.print'):
                url = 'https://archive.ubuntu.com/ubuntu/pool/main/e/x/lib_1.2_amd64.deb'
                if available:
                    fetch(url, 'target')
                else:
                    with self.assertRaisesRegex(SystemExit, 'OS_PACKAGE_UNAVAILABLE:'):
                        fetch(url, 'target')
            self.assertEqual(len(calls), asked)
            self.assertTrue(all(c.endswith('/lib_1.2_amd64.deb') for c in calls))

    def test_empty_offline_cache_fails(self):
        """Verify-only provisioning must reject a missing cache without downloads."""
        with tempfile.TemporaryDirectory() as temporary:
            result = subprocess.run(
                [sys.executable, str(ROOT / 'tools/bootstrap'), '--verify-only', '--cache-dir', temporary],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('MISSING_DEPENDENCY:', result.stderr)
            self.assertEqual(list(pathlib.Path(temporary).iterdir()), [])


if __name__ == '__main__':
    unittest.main()
