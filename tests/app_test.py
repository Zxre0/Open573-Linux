#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""GC573 Control's status text and command line against a fake gc573d."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import unittest
from unittest import mock

APP = Path(__file__).resolve().parents[1] / 'app'
sys.path.insert(0, str(APP))
spec = importlib.util.spec_from_file_location('app', APP / 'gc573_control.py')
app = importlib.util.module_from_spec(spec)
spec.loader.exec_module(app)

from client_test import READY, DaemonCase  # noqa: E402


class StatusTextTest(unittest.TestCase):
    def test_input_status_is_live_and_preserves_fractional_fps(self):
        self.assertEqual(app.parse_status('input_fps_milli=59940\ninput_present=0\n'),
                         {'input_fps_milli': 59940, 'input_present': 0})
        signal, details, _audio = app.status_text(app.parse_status(READY))
        self.assertEqual(signal, '1920 × 1080  ·  59.94 fps')
        self.assertIn('HDMI signal detected', details)

    def test_daemon_problems_replace_card_status(self):
        signal, details, audio = app.status_text(None, 'nothing listens')
        self.assertEqual((signal, details, audio), ('Driver not running', 'nothing listens', ''))
        self.assertEqual(app.status_text(None, app.client.NoAnswer('slow'))[:2],
                         ('Driver not responding', 'slow'))
        busy = app.parse_status('daemon_state=starting\ndaemon_mode=scaled\ndaemon_busy=1\n')
        self.assertIn('scaled mode', app.status_text(busy)[1])
        stopped = app.parse_status('daemon_state=stopped\ndaemon_result=-13\n'
                                   'daemon_last_error=Cannot open /dev/vfio/14: Permission denied\n'
                                   'daemon_busy=0\n')
        self.assertEqual(app.status_text(stopped)[:2],
                         ('Capture card stopped', 'Cannot open /dev/vfio/14: Permission denied'))
        waiting = app.parse_status('daemon_state=waiting\ndaemon_busy=0\n')
        self.assertEqual(app.status_text(waiting)[0], 'Waiting for an HDMI signal')

    def test_card_states_keep_their_messages(self):
        values = app.parse_status(READY)
        self.assertIn('phase 4', app.status_text(dict(values, hdmi_error=-110, hdmi_phase=4))[1])
        passthrough = dict(values, passthrough_only=1, external_active=1, external_width=2560,
                           external_height=1440, external_fps_milli=143912)
        signal, details, audio = app.status_text(passthrough)
        self.assertEqual(signal, '2560 × 1440 · 143.91 Hz (estimate)')
        self.assertIn('capture disabled', audio)
        scaled = dict(values, scaled_capture=1, combined_ready=1, capture_width=2560,
                      capture_height=1440, capture_fps_limit=120, external_active=1)
        self.assertIn('up to 120 fps', app.status_text(scaled)[1])


class CommandLineTest(DaemonCase):
    def run_main(self, *arguments):
        output = io.StringIO()
        with mock.patch.object(sys, 'argv', ['gc573_control.py', *arguments]), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            try:
                app.main()
                code = 0
            except SystemExit as exit:
                code = exit.code
        return code, output.getvalue()

    def test_status_json(self):
        self.start_daemon({'status': READY})
        code, output = self.run_main('--status')
        self.assertEqual(code, 0)
        values = json.loads(output)
        self.assertEqual((values['available'], values['input_width'], values['daemon_state']),
                         (True, 1920, 'ready'))

    def test_status_without_daemon(self):
        self.start_daemon({})
        self.daemon.close()
        self.daemon.path.unlink()
        code, output = self.run_main('--status')
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(output)['available'], False)

    def test_rgb_from_the_command_line(self):
        replies = {'rgb': 'ok\n'}
        self.start_daemon(replies)
        self.assertEqual(self.run_main('--mode', 'solid', '--color', '#ff0000', '--brightness', '40')[0], 0)
        self.assertEqual(self.daemon.requests, ['rgb 1 0xff0000 40'])
        replies['rgb'] = 'error: Device or resource busy\n'
        code, output = self.run_main('--mode', 'off')
        self.assertEqual(code, 1)
        self.assertIn('GC573: the driver is busy', output)
        code, output = self.run_main('--mode', 'solid', '--brightness', '101')
        self.assertEqual(code, 1)
        self.assertIn('Brightness', output)
        self.assertEqual(len(self.daemon.requests), 2)

    def test_restore_is_gone(self):
        # The daemon restores RGB itself when it starts.
        self.assertEqual(self.run_main('--restore')[0], 2)


if __name__ == '__main__':
    unittest.main()
