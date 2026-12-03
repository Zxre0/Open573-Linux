#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""tools/set-mode.py as a client of the gc573d "mode" request."""
import contextlib
import importlib.util
import io
from pathlib import Path
import sys
from unittest import TestCase, main

from client_test import DaemonCase

PROJECT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('mode', PROJECT / 'tools/set-mode.py')
mode = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mode)
LOADED = 'daemon_state=ready\ndaemon_busy=0\ninput_present=1\n'


class AcquisitionTest(TestCase):
    def check(self, selected, reports):
        texts = iter(reports)
        calls = []
        status = lambda: (calls.append(1), mode.client.parse_status(LOADED + next(texts)))[1]
        result = mode.check_acquisition(selected, status=status, sleep=lambda _s: None)
        return result, len(calls)

    def test_waits_for_worker_then_succeeds(self):
        self.assertEqual(self.check('passthrough', [
            'passthrough_only=1\nexternal_active=0\nexternal_error=0',
            'passthrough_only=1\nexternal_active=1\nexternal_error=0']), (True, 2))
        self.assertEqual(self.check('capture', ['hdmi_ready=1\nhdmi_error=0']), (True, 1))

    def test_busy_daemon_is_waited_for(self):
        self.assertEqual(self.check('scaled', [
            'daemon_busy=1', 'scaled_capture=1\nhdmi_ready=1\ncombined_error=0']), (True, 2))

    def test_gives_up_quietly_after_the_wait(self):
        self.assertEqual(self.check('capture', ['hdmi_ready=0'] * mode.ACQUISITION_SECONDS),
                         (False, mode.ACQUISITION_SECONDS))

    def test_worker_failure_is_reported(self):
        with self.assertRaisesRegex(RuntimeError, 'error -110'):
            self.check('passthrough', ['passthrough_only=1\nexternal_error=-110\nexternal_phase=2'])
        with self.assertRaisesRegex(RuntimeError, 'IOMMU'):
            self.check('capture', ['daemon_state=stopped\ndaemon_last_error=IOMMU disabled'])

    def test_wrong_loaded_mode_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'does not match'):
            self.check('passthrough', ['hdmi_ready=1\nhdmi_error=0'])

    def test_no_privileged_steps_remain(self):
        source = (PROJECT / 'tools/set-mode.py').read_text()
        for word in ('sudo', 'systemctl', 'wireplumber', '/sys/'):
            self.assertNotIn(word, source)


class SwitchTest(DaemonCase):
    def run_main(self, *arguments):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = mode.main(list(arguments))
        return code, output.getvalue()

    def test_switch_then_follow_acquisition(self):
        self.start_daemon({'mode': 'ok\n', 'status': LOADED + 'scaled_capture=1\nhdmi_ready=1\n'})
        code, output = self.run_main('scaled')
        self.assertEqual(code, 0)
        self.assertEqual(self.daemon.requests, ['mode scaled', 'status'])
        self.assertIn('Saved scaled mode', output)

    def test_waiting_reply_succeeds_without_polling(self):
        self.start_daemon({'mode': 'ok waiting: waiting for the HDMI signal\n'})
        code, output = self.run_main('passthrough')
        self.assertEqual(code, 0)
        self.assertEqual(self.daemon.requests, ['mode passthrough'])
        self.assertIn('disables host video and audio capture', output)
        self.assertIn('waiting for the HDMI signal', output)

    def test_refused_switch_fails_with_reason(self):
        self.start_daemon({'mode': 'error: the test pattern has no modes\n'})
        code, _output = self.run_main('experimental-144hz', '--no-wait')
        self.assertIn('saved mode was not changed: the test pattern has no modes', code)

    def test_setup_error_after_switch(self):
        self.start_daemon({'mode': 'ok\n', 'status': LOADED + 'hdmi_error=-110\nhdmi_phase=3\n'})
        code, _output = self.run_main('capture')
        self.assertIn('Capture mode is active, but HDMI setup failed: stopped at phase 3, error -110', code)

    def test_daemon_not_running(self):
        self.start_daemon({})
        self.daemon.close()
        self.daemon.path.unlink()
        code, _output = self.run_main('capture')
        self.assertIn('gc573d) is not running', code)

    def test_unknown_mode_is_a_usage_error(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            mode.main(['fast'])
        self.assertEqual(caught.exception.code, 2)


if __name__ == '__main__':
    main()
