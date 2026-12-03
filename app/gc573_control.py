#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""GC573 Control: RGB lighting, capture mode and live HDMI input status.

Talks to the gc573d driver over its control socket; the driver saves the
lighting and mode it accepts and restores them when it starts.
"""
import argparse
import json
import sys

import gc573_client as client
from gc573_client import parse_status, validate  # noqa: F401  (used by tools and tests)

MODES = ('Rainbow', 'Solid', 'Off')
CAPTURE_MODES = (('capture', 'Capture · 1080p60 with HDMI OUT'),
                 ('scaled', 'Scaled · HDMI OUT at source timing'),
                 ('passthrough', 'Passthrough only · no capture'),
                 ('experimental-144hz', 'Experimental 144 Hz input'))


def card_text(values):
    """(signal, details, audio) for a status that carries the card keys."""
    if values.get('audio_prepare_error'):
        audio = 'HDMI audio needs a 48 kHz stereo PCM signal'
    elif values.get('audio_registered'):
        audio = 'HDMI audio · 48 kHz stereo · ' + ('Capturing' if values.get('audio_running') else 'Ready')
    else:
        audio = 'HDMI audio unavailable · requires 48 kHz stereo PCM'
    if values.get('input_present'):
        fps = values.get('input_fps_milli', 0) / 1000
        signal = f"{values.get('input_width', 0)} × {values.get('input_height', 0)}  ·  {fps:.2f} fps"
        active = values.get('capture_streaming', 0) == 1
        details = 'HDMI signal detected  •  ' + ('Capturing' if active else 'Ready')
    else:
        signal = 'No HDMI signal'
        details = 'Connect an active HDMI source.'
    if values.get('capture_error') == -67:
        details = 'Waiting for supported HDMI input to return…'
    elif values.get('capture_error', 0):
        details = 'Capture needs recovery; input status is shown above.'
    if values.get('hdmi_error', 0):
        details = f"HDMI setup stopped at phase {values.get('hdmi_phase', 0)} (error {values['hdmi_error']})."
    elif values.get('hdmi_deferred') and not values.get('hdmi_ready'):
        details = ('Waiting for stable HDMI timing…' if values.get('hdmi_phase') == 16
                   else 'Driver loaded · waiting for supported HDMI input…')
        audio = 'HDMI audio · waiting for input'
    if values.get('scaled_capture'):
        if values.get('combined_error'):
            details = f"Scaled capture setup stopped: {values['combined_error']} (phase {values.get('combined_phase', 0)})"
        elif values.get('external_format_rejected'):
            details = 'Waiting for RGB 8-bit SDR input · capture resumes automatically'
        elif values.get('combined_ready'):
            output = 'HDMI OUT keeps the input mode' if values.get('external_active') else 'HDMI OUT waiting for display'
            details = (f"Capture {values.get('capture_width', 1920)} × {values.get('capture_height', 1080)} · "
                       f"up to {values.get('capture_fps_limit', 60)} fps · {output}")
        else:
            details = 'Waiting for HDMI and scaled capture setup…'
    if values.get('passthrough_only'):
        if values.get('external_active'):
            signal = (f"{values.get('external_width', 0)} × {values.get('external_height', 0)} · "
                      f"{values.get('external_fps_milli', 0) / 1000:.2f} Hz (estimate)")
            details = 'HDMI OUT active · experimental SDR passthrough'
        elif values.get('external_error'):
            signal = 'HDMI OUT setup stopped'
            details = f"Phase {values.get('external_phase', 0)} · error {values['external_error']}"
        else:
            signal = 'HDMI OUT · waiting for signal'
            details = 'Negotiating the display’s supported modes…'
        audio = 'Passthrough mode · OBS video/audio capture disabled'
    return signal, details, audio


def status_text(values, error=None):
    """(signal, details, audio) for any poll result, including no daemon."""
    if values is None:
        if isinstance(error, client.NoAnswer):
            return 'Driver not responding', str(error), ''
        return 'Driver not running', str(error or client.NOT_RUNNING), ''
    summary = client.describe(values)
    if summary:
        return summary + ('',)
    return card_text(values)


def run_gui():
    import gi
    gi.require_version('Gtk', '4.0')
    from gi.repository import Gtk, Gdk, GLib

    class Control(Gtk.Application):
        def __init__(self):
            super().__init__(application_id='io.github.gc573.Control')
            self.initialized = False
            self.mode_known = False
            self.busy = False
            self.values = None
            self.poller = None

        def do_activate(self):
            if self.get_active_window():
                self.get_active_window().present()
                return
            win = Gtk.ApplicationWindow(application=self, title='GC573 Control')
            win.set_default_size(590, 580)
            win.connect('close-request', self.close)
            css = Gtk.CssProvider()
            css.load_from_data(b"""
                window { background: #151922; color: #edf2fa; }
                .title { font-size: 28px; font-weight: 700; }
                .signal { font-size: 23px; font-weight: 600; }
                .muted { color: #a6b5ca; }
                .panel { background: #202938; border-radius: 16px; padding: 20px; }
                button { padding: 9px 16px; border-radius: 9px; }
                .apply { background: #587fe9; color: white; }
            """)
            Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
            outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
            for side in ('top', 'bottom', 'start', 'end'):
                getattr(outer, 'set_margin_' + side)(26)
            win.set_child(outer)
            def label(text, style):
                widget = Gtk.Label(label=text, xalign=0)
                if style:
                    widget.add_css_class(style)
                return widget
            outer.append(label('GC573 Control', 'title'))
            outer.append(label('HDMI input, capture mode and lighting', 'muted'))
            panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
            panel.add_css_class('panel')
            panel.set_margin_top(14)
            self.signal = label('Looking for your capture card…', 'signal')
            self.details = label('', 'muted')
            self.details.set_wrap(True)
            self.audio = label('', 'muted')
            panel.append(self.signal)
            panel.append(self.details)
            panel.append(self.audio)
            outer.append(panel)
            grid = Gtk.Grid(column_spacing=24, row_spacing=15)
            grid.set_margin_top(18)
            self.capture_mode = Gtk.DropDown.new_from_strings([text for _name, text in CAPTURE_MODES])
            self.switch_button = Gtk.Button(label='Switch')
            self.switch_button.connect('clicked', self.switch_mode)
            mode_row = Gtk.Box(spacing=10)
            self.capture_mode.set_hexpand(True)
            mode_row.append(self.capture_mode)
            mode_row.append(self.switch_button)
            self.mode = Gtk.DropDown.new_from_strings(MODES)
            self.color = Gtk.ColorButton()
            rgba = Gdk.RGBA(); rgba.parse('#ffffff'); self.color.set_rgba(rgba)
            self.color.connect('color-set', lambda _: self.mode.set_selected(1))
            self.brightness = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 1)
            self.brightness.set_value(100)
            self.brightness.set_digits(0)
            rows = (('Capture mode', mode_row), ('Lighting', self.mode),
                    ('Solid color', self.color), ('Brightness', self.brightness))
            for row, (name, widget) in enumerate(rows):
                grid.attach(label(name, ''), 0, row, 1, 1)
                widget.set_hexpand(True)
                grid.attach(widget, 1, row, 1, 1)
            outer.append(grid)
            self.apply_button = Gtk.Button(label='Apply lighting')
            self.apply_button.add_css_class('apply')
            self.apply_button.set_halign(Gtk.Align.END)
            self.apply_button.set_margin_top(10)
            self.apply_button.connect('clicked', self.commit)
            outer.append(self.apply_button)
            self.message = label('Changes apply without interrupting OBS.', 'muted')
            self.message.set_wrap(True)
            outer.append(self.message)
            self.update_sensitivity()
            # The socket is only ever used from worker threads; results come
            # back to the GTK main loop through idle callbacks.
            self.poller = client.StatusPoller(
                lambda values, error: GLib.idle_add(self.show_status, values, error)).start()
            win.present()

        def close(self, *_args):
            if self.poller:
                self.poller.stop()
                self.poller = None
            return False

        def update_sensitivity(self):
            values = self.values
            card = values is not None and values.get('daemon_state') != 'test-pattern'
            self.apply_button.set_sensitive(card and not self.busy and 'rgb_mode' in values)
            self.switch_button.set_sensitive(card and not self.busy)

        def commit(self, _):
            rgba = self.color.get_rgba()
            color = (round(rgba.red * 255) << 16) | (round(rgba.green * 255) << 8) | round(rgba.blue * 255)
            values = (self.mode.get_selected(), color, round(self.brightness.get_value()))
            self.busy = True
            self.update_sensitivity()
            self.message.set_text('Applying lighting…')
            client.background(lambda: client.set_rgb(*values),
                              lambda _result, error: GLib.idle_add(self.lighting_done, error))

        def lighting_done(self, error):
            self.busy = False
            if error is None:
                self.message.set_text('Lighting applied and saved.')
            else:
                self.message.set_text(f'Lighting was not applied: {error}')
            self.update_sensitivity()
            return GLib.SOURCE_REMOVE

        def switch_mode(self, _):
            name = CAPTURE_MODES[self.capture_mode.get_selected()][0]
            self.busy = True
            self.update_sensitivity()
            note = ' Passthrough disables host video and audio capture.' if name == 'passthrough' else ''
            self.message.set_text(f'Switching to {name} mode… this can take up to a minute.{note}')
            client.background(lambda: client.set_mode(name),
                              lambda result, error: GLib.idle_add(self.mode_done, name, result, error))

        def mode_done(self, name, result, error):
            self.busy = False
            if error is not None:
                self.message.set_text(f'{name.capitalize()} mode was not started: {error}')
                self.mode_known = False
            elif result:
                reason = result.partition(':')[2].strip() or result
                self.message.set_text(f'{name.capitalize()} mode saved; {reason}.')
            else:
                self.message.set_text(f'{name.capitalize()} mode active and saved.')
            self.update_sensitivity()
            if self.poller:
                self.poller.refresh()
            return GLib.SOURCE_REMOVE

        def show_status(self, values, error):
            if values is None and self.busy and isinstance(error, client.NoAnswer):
                return GLib.SOURCE_REMOVE  # the daemon answers once the switch is done
            self.values = values
            signal, details, audio = status_text(values, error)
            self.signal.set_text(signal)
            self.details.set_text(details)
            self.audio.set_text(audio)
            if values is None:
                self.initialized = self.mode_known = False
            else:
                names = [name for name, _text in CAPTURE_MODES]
                if not self.mode_known and not self.busy and values.get('daemon_mode') in names:
                    self.capture_mode.set_selected(names.index(values['daemon_mode']))
                    self.mode_known = True
                if not self.initialized and 'rgb_mode' in values:
                    self.mode.set_selected(min(values.get('rgb_mode', 0), 2))
                    rgba = Gdk.RGBA(); rgba.parse(f"#{values.get('rgb_color', 0xffffff):06x}")
                    self.color.set_rgba(rgba)
                    self.brightness.set_value(values.get('rgb_brightness', 100))
                    self.initialized = True
                if values.get('led_error', 0):
                    self.message.set_text('The driver reported a lighting error.')
            self.update_sensitivity()
            return GLib.SOURCE_REMOVE

    Control().run([sys.argv[0]])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--status', action='store_true', help='print live status as JSON')
    parser.add_argument('--mode', choices=['rainbow', 'solid', 'off'], help='set the RGB lighting, then exit')
    parser.add_argument('--color', default='ffffff')
    parser.add_argument('--brightness', type=int, default=100)
    args = parser.parse_args()
    try:
        if args.status:
            try:
                values = dict(client.status(), available=True)
            except client.Unavailable as exc:
                values = {'available': False, 'error': str(exc)}
            print(json.dumps(values, indent=2))
        elif args.mode:
            client.set_rgb(['rainbow', 'solid', 'off'].index(args.mode),
                           int(args.color.lstrip('#'), 16), args.brightness)
        else:
            run_gui()
    except (OSError, RuntimeError, ValueError) as exc:
        parser.exit(1, f'GC573: {exc}\n')


if __name__ == '__main__':
    main()
