#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Client for the gc573d control socket, shared by the GC573 apps and tools.

One request line per connection; the daemon replies until EOF. The installed
system service listens on /run/gc573/control.sock, a daemon started by hand
on $XDG_RUNTIME_DIR/gc573/control.sock.
"""
import os
from pathlib import Path
import socket
import threading

SERVICE_SOCKET = Path('/run/gc573/control.sock')
STATUS_TIMEOUT = 5
COMMAND_TIMEOUT = 10
# A mode request answers only after the checked startup has run.
MODE_TIMEOUT = 300
MODES = ('capture', 'scaled', 'passthrough', 'experimental-144hz')
NOT_RUNNING = ('The GC573 driver (gc573d) is not running. '
               '"systemctl status gc573d" shows why.')


class Unavailable(OSError):
    """Nothing answered on any control socket, or the answer was cut off."""


class NoAnswer(Unavailable):
    """The daemon accepted the connection but did not answer in time, as
    happens to status requests while it carries out a mode switch."""


class RequestFailed(RuntimeError):
    """The daemon answered "error: reason"."""


def socket_paths(environ=os.environ):
    paths = [SERVICE_SOCKET]
    runtime = environ.get('XDG_RUNTIME_DIR', '')
    if runtime.startswith('/'):
        paths.append(Path(runtime, 'gc573', 'control.sock'))
    return list(dict.fromkeys(paths))


def request(line, timeout=STATUS_TIMEOUT, paths=None):
    """Send one request line and return the whole reply text."""
    if not line or '\n' in line or '\r' in line:
        raise ValueError('A request is one non-empty line.')
    denied = None
    for path in socket_paths() if paths is None else paths:
        connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        connection.settimeout(timeout)
        try:
            try:
                connection.connect(str(path))
            except (FileNotFoundError, ConnectionRefusedError, NotADirectoryError):
                continue
            except PermissionError as exc:
                denied = exc
                continue
            try:
                connection.sendall(line.encode() + b'\n')
                connection.shutdown(socket.SHUT_WR)
                chunks = []
                while chunk := connection.recv(65536):
                    chunks.append(chunk)
            except TimeoutError:
                raise NoAnswer(f'The GC573 driver did not answer within {timeout} s; '
                               'it may be switching modes.') from None
            except OSError as exc:
                raise Unavailable(f'The connection to the GC573 driver failed: {exc}') from None
            return b''.join(chunks).decode(errors='replace')
        finally:
            connection.close()
    if denied:
        raise Unavailable('The GC573 driver runs under another account; its control socket '
                          f'refused this one ({denied.filename}).')
    raise Unavailable(NOT_RUNNING)


def command(line, timeout=COMMAND_TIMEOUT, paths=None):
    """Send a non-status request; return the text after "ok"."""
    reply = request(line, timeout, paths).strip()
    if reply.startswith('error'):
        raise RequestFailed(reply.partition(':')[2].strip() or reply)
    if reply != 'ok' and not reply.startswith('ok '):
        raise Unavailable(f'Unexpected reply from the GC573 driver: {reply[:80]!r}')
    return reply[3:].strip()


def parse_status(text):
    """key=value lines; decimal and 0x numbers become ints, the rest stay text."""
    values = {}
    for line in text.splitlines():
        if '=' in line:
            key, value = line.split('=', 1)
            try:
                values[key] = int(value, 16 if value.startswith('0x') else 10)
            except ValueError:
                values[key] = value
    return values


def status(timeout=STATUS_TIMEOUT, paths=None):
    values = parse_status(request('status', timeout, paths))
    if 'daemon_state' not in values:
        raise Unavailable('The GC573 driver sent an incomplete status reply.')
    return values


def validate(mode, color, brightness):
    if type(mode) is not int or mode not in range(3):
        raise ValueError('Select Rainbow, Solid or Off.')
    if type(color) is not int or not 0 <= color <= 0xffffff:
        raise ValueError('Color must be a six-digit RGB color.')
    if type(brightness) is not int or not 0 <= brightness <= 100:
        raise ValueError('Brightness must be between 0 and 100.')


def set_rgb(mode, color, brightness, paths=None):
    """Apply RGB lighting; the daemon saves it for its next start."""
    validate(mode, color, brightness)
    try:
        return command(f'rgb {mode} {color:#08x} {brightness}', paths=paths)
    except RequestFailed as exc:
        reason = str(exc)
        if 'busy' in reason:
            reason = 'the driver is busy setting up the card; try again in a moment'
        elif 'No such device' in reason:
            reason = 'the capture card is not running yet'
        raise RequestFailed(reason) from None


def set_mode(name, paths=None, timeout=MODE_TIMEOUT):
    """Switch mode. Returns "" when done, or "waiting: ..." while the
    daemon waits for an HDMI signal. The daemon saves an accepted mode."""
    if name not in MODES:
        raise ValueError('Mode must be one of ' + ', '.join(MODES) + '.')
    return command('mode ' + name, timeout, paths)


def describe(values):
    """(headline, detail) when the daemon has no card status to show, else None."""
    state = values.get('daemon_state')
    if state == 'test-pattern':
        return ('Test pattern', 'gc573d --test-pattern is publishing synthetic video and '
                'audio; no capture card is in use.')
    if state == 'stopped':
        error = str(values.get('daemon_last_error', '') or '')
        return ('Capture card stopped', error or
                f"Startup failed (error {values.get('daemon_result', '?')}); the gc573d log has details.")
    mode = values.get('daemon_mode', 'capture')
    if values.get('daemon_busy') == 1:
        return ('Starting the capture card…', f'Setting up {mode} mode. This can take up to a minute.')
    if 'input_present' in values:
        return None
    if state == 'waiting':
        return ('Waiting for an HDMI signal', 'Connect an active HDMI source; '
                'the driver finishes setup by itself.')
    return ('Starting the capture card…', f'Setting up {mode} mode.')


def background(work, deliver):
    """Run WORK() on a thread, then DELIVER(result, error) on that thread."""
    def run():
        try:
            result, error = work(), None
        except (OSError, RuntimeError, ValueError) as exc:
            result, error = None, exc
        deliver(result, error)
    thread = threading.Thread(target=run, name='gc573-request', daemon=True)
    thread.start()
    return thread


class StatusPoller:
    """Fetches status on a background thread every INTERVAL seconds.

    DELIVER(values, error) is called on that thread: values is the status
    dict, or None with the exception when the daemon cannot be reached.
    """

    def __init__(self, deliver, interval=1.0, fetch=status):
        self.deliver = deliver
        self.interval = interval
        self.fetch = fetch
        self.stopping = threading.Event()
        self.wake = threading.Event()
        self.thread = threading.Thread(target=self.run, name='gc573-status', daemon=True)

    def start(self):
        self.thread.start()
        return self

    def refresh(self):
        self.wake.set()

    def run(self):
        while not self.stopping.is_set():
            try:
                values, error = self.fetch(), None
            except (OSError, ValueError) as exc:
                values, error = None, exc
            if not self.stopping.is_set():
                self.deliver(values, error)
            self.wake.wait(self.interval)
            self.wake.clear()

    def stop(self):
        self.stopping.set()
        self.wake.set()
        if self.thread.is_alive() and self.thread is not threading.current_thread():
            self.thread.join(timeout=STATUS_TIMEOUT + 1)
