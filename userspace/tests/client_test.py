#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""gc573d control-socket client against a fake daemon in a temporary directory."""
from pathlib import Path
import socket
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'app'))
import gc573_client as client  # noqa: E402

READY = ('daemon_version=0.48.0\ndaemon_mode=capture\ndaemon_state=ready\ndaemon_result=0\n'
         'daemon_last_error=\ndaemon_busy=0\ninput_present=1\ninput_width=1920\n'
         'input_height=1080\ninput_fps_milli=59940\nrgb_mode=1\nrgb_color=16711680\n'
         'rgb_brightness=80\nhdmi_ready=1\nhdmi_error=0\ncapture_frames=10\n')


class FakeDaemon:
    """Serves the gc573d protocol: one request line, reply, close.

    REPLIES maps a request's first word to reply text, or to a callable
    taking the request line. Every request line is recorded.
    """

    def __init__(self, path, replies, delay=0):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.replies = replies
        self.delay = delay
        self.requests = []
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.bind(str(self.path))
        self.server.listen(8)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while True:
            try:
                connection, _ = self.server.accept()
            except OSError:
                return
            with connection:
                data = b''
                while not data.endswith(b'\n'):
                    chunk = connection.recv(256)
                    if not chunk:
                        break
                    data += chunk
                line = data.decode().strip()
                self.requests.append(line)
                reply = self.replies.get(line.split(' ')[0], 'error: unknown request\n')
                if callable(reply):
                    reply = reply(line)
                time.sleep(self.delay)
                try:
                    connection.sendall(reply.encode())
                except OSError:
                    pass

    def close(self):
        try:
            self.server.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.server.close()
        self.thread.join(timeout=2)


class DaemonCase(unittest.TestCase):
    """Runs a fake daemon at the per-user socket path; no service socket."""

    def start_daemon(self, replies, delay=0):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.daemon = FakeDaemon(self.root / 'gc573/control.sock', replies, delay)
        self.addCleanup(self.daemon.close)
        paths = [self.root / 'service/control.sock', self.daemon.path]
        patcher = mock.patch.object(client, 'socket_paths', return_value=paths)
        patcher.start()
        self.addCleanup(patcher.stop)
        return self.daemon


class ClientTest(DaemonCase):
    def test_service_socket_is_tried_before_the_session_socket(self):
        self.assertEqual(client.socket_paths({'XDG_RUNTIME_DIR': '/run/user/1000'}),
                         [Path('/run/gc573/control.sock'), Path('/run/user/1000/gc573/control.sock')])
        self.assertEqual(client.socket_paths({}), [Path('/run/gc573/control.sock')])
        self.assertEqual(client.socket_paths({'XDG_RUNTIME_DIR': 'relative'}),
                         [Path('/run/gc573/control.sock')])

    def test_status_skips_a_stale_service_socket(self):
        self.start_daemon({'status': READY})
        stale = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        (self.root / 'service').mkdir()
        stale.bind(str(self.root / 'service/control.sock'))
        stale.close()  # the file stays; connecting is refused
        values = client.status()
        self.assertEqual(self.daemon.requests, ['status'])
        self.assertEqual(values['input_fps_milli'], 59940)
        self.assertEqual(values['daemon_state'], 'ready')
        self.assertEqual(values['daemon_last_error'], '')

    def test_missing_daemon_is_reported_without_a_traceback_type(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(client.Unavailable) as caught:
                client.request('status', paths=[Path(directory, 'a.sock'), Path(directory, 'b/c.sock')])
        self.assertEqual(str(caught.exception), client.NOT_RUNNING)

    def test_silent_or_cut_off_daemon_is_unavailable(self):
        self.start_daemon({'status': '', 'version': 'ok 0.48.0\n'}, delay=0.5)
        with self.assertRaisesRegex(client.NoAnswer, 'did not answer'):
            client.request('status', timeout=0.1)
        with self.assertRaisesRegex(client.Unavailable, 'incomplete'):
            client.status()
        self.assertEqual(client.command('version'), '0.48.0')

    def test_status_keeps_text_values(self):
        values = client.parse_status('daemon_state=waiting\ninput_fps_milli=59940\n'
                                     'capture_irq=0x00000022\naudio_status=00 11\ninvalid\n')
        self.assertEqual(values, {'daemon_state': 'waiting', 'input_fps_milli': 59940,
                                  'capture_irq': 0x22, 'audio_status': '00 11'})

    def test_rgb_request_and_errors(self):
        replies = {'rgb': 'ok\n'}
        self.start_daemon(replies)
        self.assertEqual(client.set_rgb(1, 0x112233, 65), '')
        self.assertEqual(self.daemon.requests, ['rgb 1 0x112233 65'])
        replies['rgb'] = 'error: Device or resource busy\n'
        with self.assertRaisesRegex(client.RequestFailed, 'busy setting up'):
            client.set_rgb(0, 0, 0)
        replies['rgb'] = 'error: No such device\n'
        with self.assertRaisesRegex(client.RequestFailed, 'not running yet'):
            client.set_rgb(2, 0xffffff, 100)

    def test_invalid_rgb_is_rejected_before_connecting(self):
        self.start_daemon({'rgb': 'ok\n'})
        for values in ((3, 0, 100), (0, 0xffffff + 1, 50), (0, 0, -1), (True, 0, 100), (0, 0, 101)):
            with self.subTest(values=values), self.assertRaises(ValueError):
                client.set_rgb(*values)
        self.assertEqual(self.daemon.requests, [])

    def test_mode_replies(self):
        replies = {'mode': 'ok\n'}
        self.start_daemon(replies)
        self.assertEqual(client.set_mode('scaled'), '')
        replies['mode'] = 'ok waiting: waiting for the HDMI signal\n'
        self.assertEqual(client.set_mode('passthrough'), 'waiting: waiting for the HDMI signal')
        replies['mode'] = 'error: receiver did not answer\n'
        with self.assertRaisesRegex(client.RequestFailed, '^receiver did not answer$'):
            client.set_mode('capture')
        with self.assertRaises(ValueError):
            client.set_mode('capture; reboot')
        self.assertEqual(self.daemon.requests, ['mode scaled', 'mode passthrough', 'mode capture'])

    def test_request_must_be_one_line(self):
        with self.assertRaises(ValueError):
            client.request('status\nmode passthrough')

    def test_daemon_states_are_described(self):
        values = client.parse_status(READY)
        self.assertIsNone(client.describe(values))
        self.assertIn('Starting', client.describe(dict(values, daemon_busy=1))[0])
        stopped = dict(daemon_state='stopped', daemon_result=-5, daemon_last_error='IOMMU disabled')
        self.assertEqual(client.describe(stopped), ('Capture card stopped', 'IOMMU disabled'))
        self.assertIn('error -5', client.describe(dict(stopped, daemon_last_error=''))[1])
        self.assertIn('HDMI', client.describe(dict(daemon_state='waiting', daemon_busy=0))[0])
        self.assertEqual(client.describe(dict(daemon_state='test-pattern'))[0], 'Test pattern')
        self.assertIn('Starting', client.describe(dict(daemon_state='starting', daemon_busy=0))[0])

    def test_poller_delivers_status_and_errors_off_the_caller_thread(self):
        results = []
        answers = iter([{'daemon_state': 'ready'}, client.Unavailable('gone')])

        def fetch():
            answer = next(answers, None)
            if isinstance(answer, Exception):
                raise answer
            return answer or {'daemon_state': 'ready'}
        poller = client.StatusPoller(lambda v, e: results.append((v, e, threading.current_thread())),
                                     interval=0.01, fetch=fetch).start()
        deadline = time.monotonic() + 5
        while len(results) < 2 and time.monotonic() < deadline:
            time.sleep(0.01)
        poller.stop()
        self.assertFalse(poller.thread.is_alive())
        self.assertEqual(results[0][:2], ({'daemon_state': 'ready'}, None))
        self.assertEqual(results[1][0], None)
        self.assertEqual(str(results[1][1]), 'gone')
        self.assertIsNot(results[0][2], threading.current_thread())

    def test_background_request_reports_failures(self):
        done = threading.Event()
        outcome = []
        client.background(lambda: client.set_mode('bogus'),
                          lambda result, error: (outcome.append((result, error)), done.set()))
        self.assertTrue(done.wait(5))
        self.assertIsNone(outcome[0][0])
        self.assertIsInstance(outcome[0][1], ValueError)


if __name__ == '__main__':
    unittest.main()
