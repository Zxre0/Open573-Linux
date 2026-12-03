#!/usr/bin/env python3
"""Exercise tools/probe.sh with fake sudo/systemctl/systemd-run; no root or card needed."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

PROJECT = Path(__file__).resolve().parents[1]


class ProbeTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.project = self.root / 'checkout'
        self.bin = self.root / 'bin'
        self.calls = self.root / 'calls'
        self.bind = self.put(self.root / 'vfio-bind', '#!/bin/sh\n', 0o755)
        source = (PROJECT / 'tools/probe.sh').read_text()
        self.assertIn('bind=/usr/local/lib/gc573/vfio-bind\n', source)
        self.installed = self.put(self.root / 'installed-gc573d', '#!/bin/sh\n', 0o755)
        self.assertIn('installed=/usr/local/bin/gc573d\n', source)
        source = source.replace('bind=/usr/local/lib/gc573/vfio-bind\n', f'bind={self.bind}\n')
        source = source.replace('installed=/usr/local/bin/gc573d\n', f'installed={self.installed}\n')
        self.client = self.put(self.project / 'tools/probe.sh', source, 0o755)
        self.daemon = self.put(self.project / '.build/gc573d', '#!/bin/sh\n', 0o755)
        self.fake('sudo', '"$@"')
        self.fake('systemctl', '[[ $1 != is-active ]] || exit "${ACTIVE:-0}"')
        self.fake('systemd-run', 'echo "probe stdout"\necho "probe stderr" >&2\nexit "${PROBE_EXIT:-0}"')
        self.env = dict(os.environ, PATH=f'{self.bin}:/usr/bin:/bin', CALLS=str(self.calls))

    def put(self, path, text, mode=None):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        if mode:
            path.chmod(mode)
        return path

    def fake(self, name, body):
        self.put(self.bin / name, f'#!/bin/bash\necho "{name} $*" >> "$CALLS"\n{body}\n', 0o755)

    def run_probe(self, *args, **env):
        return subprocess.run([str(self.client), *args], env=dict(self.env, **env), capture_output=True, text=True)

    def calls_list(self):
        return self.calls.read_text().splitlines() if self.calls.exists() else []

    def test_service_is_stopped_around_the_probe_and_output_saved(self):
        for status in ('0', '7'):
            self.calls.unlink(missing_ok=True)
            result = self.run_probe('identity', PROBE_EXIT=status)
            self.assertEqual(result.returncode, int(status), result.stderr)
            calls = [c for c in self.calls_list() if not c.startswith('sudo ')]
            self.assertEqual(calls[0], 'systemctl is-active --quiet gc573d.service')
            self.assertEqual(calls[1], 'systemctl stop gc573d.service')
            self.assertTrue(calls[2].startswith('systemd-run --quiet --wait --pipe --collect --uid='))
            self.assertIn('-p LimitMEMLOCK=infinity', calls[2])
            self.assertIn('-p RuntimeDirectory=gc573', calls[2])
            self.assertTrue(calls[2].endswith(f'{self.daemon} --probe identity'))
            self.assertEqual(calls[3], 'systemctl start gc573d.service')
            self.assertIn(f'sudo {self.bind} ', self.calls.read_text())
        logs = sorted((self.project / 'reports').glob('probe-*-identity-*.log'))
        self.assertEqual(len(logs), 2)
        for log in logs:
            self.assertEqual(log.read_text(), 'probe stdout\nprobe stderr\n')

    def test_stopped_service_stays_stopped(self):
        result = self.run_probe('identity', ACTIVE='3')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.calls.read_text()
        self.assertNotIn('stop', calls)
        self.assertNotIn('start', calls)
        self.assertIn('stays stopped', result.stdout)

    def test_installed_daemon_is_used_without_a_build(self):
        self.daemon.unlink()
        result = self.run_probe('identity')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'{self.installed} --probe identity', self.calls.read_text())
        self.installed.unlink()
        self.assertEqual(self.run_probe('identity').returncode, 1)

    def test_missing_installation(self):
        self.bind.unlink()
        result = self.run_probe('identity')
        self.assertEqual(result.returncode, 1)
        self.assertIn('./install.sh', result.stderr)
        self.assertFalse(self.calls.exists())

    def test_invalid_arguments_never_invoke_sudo(self):
        for args in ((), ('identity', 'extra'), ('identity;id',), ('/bin/sh',), ('identity\n',),
                     ('--identity',), ('Identity',)):
            self.assertEqual(self.run_probe(*args).returncode, 2, args)
        self.assertFalse(self.calls.exists())


if __name__ == '__main__':
    unittest.main()
