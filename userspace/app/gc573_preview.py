#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""A local GC573 video/audio preview window for desktop screen sharing.

Video and audio come from the PipeWire nodes gc573d publishes; status comes
from its control socket, read on a background thread.
"""
import argparse
import re
import sys
import threading
import time

import gc573_client as client
from gc573_discord import DiscordPresence

VIDEO_NODE = 'gc573_video'
AUDIO_NODE = 'gc573_audio'
VIDEO_ELEMENTS = ('pipewiresrc', 'appsink')
AUDIO_ELEMENTS = ('pulsesrc', 'pulsesink', 'audioconvert', 'audioresample', 'volume')


class LatestFrame:
    """One copied frame, never an unbounded queue of captured console frames."""
    def __init__(self):
        self.lock = threading.Lock()
        self.frame = None
        self.count = 0

    def put(self, frame):
        with self.lock:
            self.frame = frame
            self.count += 1

    def take(self):
        with self.lock:
            frame, self.frame = self.frame, None
            return frame


class FrameRate:
    def __init__(self):
        self.previous = None
        self.value = None

    def update(self, count, now):
        if self.previous is not None:
            old_count, old_time = self.previous
            if count < old_count:
                self.value = None
            elif now - old_time < 1:
                return self.value
            else:
                self.value = (count - old_count) / (now - old_time)
        self.previous = count, now
        return self.value


def capture_problem(values):
    if values.get('passthrough_only'):
        return 'Passthrough-only mode. Switch to capture mode to preview or share your PS5.'
    if values.get('combined_error'):
        return f"Scaled capture setup stopped (error {values['combined_error']}). Check GC573 Control."
    if values.get('scaled_capture') and values.get('external_format_rejected'):
        return 'Waiting for a supported RGB 8-bit SDR signal. Capture will resume automatically.'
    if values.get('hdmi_error'):
        return f"HDMI setup stopped (error {values['hdmi_error']}). Check GC573 Control."
    if not values.get('hdmi_ready', 1) or not values.get('input_present'):
        return 'Waiting for your console. Use SDR with HDCP disabled.'
    allowed = ((1920, 1080), (1280, 720), (2560, 1440)) if values.get('scaled_capture') else ((1920, 1080), (1280, 720))
    if (values.get('input_width'), values.get('input_height')) not in allowed:
        return 'Unsupported input. Use 1080p SDR, or 1440p SDR in scaled capture mode.'
    return None


def preview_format(values, prefer_native=True):
    if (prefer_native and values.get('scaled_capture') and
            values.get('capture_native_1440p120') and values.get('input_width') == 2560):
        return 2560, 1440, 120
    return (1280, 720, 60) if values.get('input_width') == 1280 else (1920, 1080, 60)


def video_pipeline(width, height, fps):
    # One copied frame at a time: appsink keeps only the newest buffer.
    # BGR is the card's own layout; the 32-bit formats let the preview join
    # a stream another application (OBS uses BGRx) already negotiated.
    rate = fps if isinstance(fps, str) else f'{fps}/1'
    return (f'pipewiresrc name=camera target-object={VIDEO_NODE} client-name=gc573-preview ! '
            f'video/x-raw,format={{ BGR, BGRx, BGRA }},width={width},height={height},framerate={rate} ! '
            'appsink name=frames emit-signals=true max-buffers=1 drop=true '
            'sync=false enable-last-sample=false')


def audio_pipeline():
    # PipeWire's PulseAudio server names the source after the node. Audio
    # stays off pipewiresrc/pipewiresink: with GStreamer 1.28 and PipeWire
    # 1.6, a pipewiresink playback pipeline hung when stopped and stalled
    # the video pipeline that shares its PipeWire connection.
    # "GC573 Preview" is the name Discord and volume mixers show.
    return (f'pulsesrc name=console device={AUDIO_NODE} client-name="GC573 Preview" '
            'buffer-time=40000 latency-time=10000 ! '
            'audio/x-raw,format=S16LE,rate=48000,channels=2 ! '
            'audioconvert ! audioresample ! volume name=volume ! '
            'pulsesink client-name="GC573 Preview" buffer-time=40000 latency-time=10000')


def shared_format(values):
    """(width, height, "num/den") of a video stream another client already
    runs, which a second consumer has to match, else None."""
    size = values.get('pw_video_width'), values.get('pw_video_height')
    rate = str(values.get('pw_video_rate', ''))
    if (values.get('pw_video_running') == 1 and size in ((1920, 1080), (1280, 720), (2560, 1440))
            and re.fullmatch(r'[1-9][0-9]*/[1-9][0-9]*', rate)):
        return size + (rate,)
    return None


def plan(values, error, prefer_native=True, streaming=False, joined=None):
    """What the preview should do for one status poll.

    Returns ('stop', message, status) to show a message without capture,
    ('keep', message, status) to leave any running capture alone, or
    ('run', size, None) to capture SIZE = (width, height, fps).
    STREAMING says whether the preview's own capture is running; JOINED is
    the format it adopted from another client's stream, if it did. The
    status cannot tell the preview's own stream from another client's, so a
    joined format is kept while the stream still shows it.
    """
    if isinstance(error, client.NoAnswer):
        # Busy with a mode switch; PipeWire streams carry over afterwards.
        return 'keep', str(error), 'The GC573 driver is busy'
    if values is None:
        return 'stop', str(error or client.NOT_RUNNING), 'Waiting for the GC573 driver'
    if values.get('pw_connected') == 0:
        return 'stop', 'The GC573 driver is not connected to PipeWire yet.', 'Waiting for PipeWire'
    shared = shared_format(values)
    if shared and (not streaming or shared == joined):
        return 'run', shared, None
    if values.get('daemon_state') == 'test-pattern':
        return 'run', (1920, 1080, 60), None
    summary = client.describe(values)
    if summary and values.get('daemon_busy') == 1:
        # Startup holds the card; PipeWire streams carry over when it is done.
        return 'keep', summary[0], summary[1]
    if summary:
        return 'stop', summary[0] + '\n' + summary[1], summary[0]
    problem = capture_problem(values)
    if problem:
        return 'stop', problem, 'No supported capture signal'
    return 'run', preview_format(values, prefer_native), None


def run_gui(args):
    import gi
    gi.require_version('Gtk', '4.0')
    gi.require_version('Gdk', '4.0')
    gi.require_version('Gst', '1.0')
    gi.require_version('GstApp', '1.0')
    gi.require_version('GstVideo', '1.0')
    from gi.repository import Gtk, Gdk, GLib, Gst, GstApp, GstVideo
    Gst.init(None)
    missing = [name for name in VIDEO_ELEMENTS if not Gst.ElementFactory.find(name)]
    if missing:
        raise RuntimeError('Missing GStreamer plugins: ' + ', '.join(missing) + '. Rerun ./install.sh --userspace or see the README manual install dependencies.')
    missing_audio = [name for name in AUDIO_ELEMENTS if not Gst.ElementFactory.find(name)]

    class Preview(Gtk.Application):
        def __init__(self):
            super().__init__(application_id='io.github.gc573.Preview')
            self.video = self.audio = None
            self.frames = LatestFrame()
            self.capture_rate = FrameRate()
            self.rendered = 0
            self.last_frame = 0
            self.want_running = True
            self.audio_enabled = not args.mute and not missing_audio
            self.audio_failed = False
            self.audio_message = ''
            self.active_size = None
            self.joined = None
            self.sources = []
            self.presence = None
            self.poller = None

        def do_activate(self):
            if self.get_active_window():
                self.get_active_window().present()
                return
            if not args.smoke_seconds:
                # Discord status for as long as the preview is open.
                self.presence = DiscordPresence().start()
            self.win = Gtk.ApplicationWindow(application=self, title='GC573 Preview')
            self.win.set_default_size(1100, 700)
            self.win.connect('close-request', self.close)
            self.header = Gtk.HeaderBar()
            self.header.set_title_widget(Gtk.Label(label='GC573 Preview'))
            self.pause = Gtk.Button(label='Pause')
            self.pause.connect('clicked', self.toggle_play)
            self.header.pack_start(self.pause)
            self.sound = Gtk.ToggleButton(label='Sound', active=self.audio_enabled)
            self.sound.connect('toggled', self.toggle_audio)
            if missing_audio:
                self.sound.set_sensitive(False)
                self.sound.set_tooltip_text('Sound needs the GStreamer plugins ' + ', '.join(missing_audio) +
                                            ' (gst-plugins-good). Rerun ./install.sh --userspace.')
            self.header.pack_start(self.sound)
            self.volume = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 1)
            self.volume.set_size_request(100, -1)
            self.volume.set_value(70)
            self.volume.set_tooltip_text('Console audio volume')
            self.volume.connect('value-changed', self.set_volume)
            self.header.pack_start(self.volume)
            fullscreen = Gtk.Button(label='Fullscreen')
            fullscreen.connect('clicked', lambda *_: self.fullscreen())
            self.header.pack_end(fullscreen)
            help_button = Gtk.MenuButton(label='Share in Discord')
            popover = Gtk.Popover()
            help_text = Gtk.Label(label='In Discord, join your call and choose Share Your Screen.\n'
                                 'Select the GC573 Preview window in the screen picker.\n'
                                 'If offered, enable sound and select GC573 Preview audio.\n\n'
                                 'Keep this app running. OBS can capture at the same time\n'
                                 'when it uses the same resolution as this preview.\n'
                                 'Sound sharing depends on your Discord client.\n'
                                 'The app does not join calls or start sharing for you.')
            help_text.set_margin_top(18)
            help_text.set_margin_bottom(18)
            help_text.set_margin_start(18)
            help_text.set_margin_end(18)
            popover.set_child(help_text)
            help_button.set_popover(popover)
            self.header.pack_end(help_button)
            self.win.set_titlebar(self.header)
            box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
            self.picture = Gtk.Picture()
            self.picture.set_content_fit(Gtk.ContentFit.CONTAIN)
            self.picture.set_hexpand(True)
            self.picture.set_vexpand(True)
            overlay = Gtk.Overlay()
            overlay.set_child(self.picture)
            self.message = Gtk.Label(label='Connecting to your console…', wrap=True)
            self.message.set_justify(Gtk.Justification.CENTER)
            overlay.add_overlay(self.message)
            box.append(overlay)
            self.status = Gtk.Label(label='Starting preview', xalign=0)
            self.status.set_margin_start(14)
            self.status.set_margin_end(14)
            self.status.set_margin_top(8)
            self.status.set_margin_bottom(8)
            box.append(self.status)
            self.win.set_child(box)
            css = Gtk.CssProvider()
            css.load_from_data(b'window { background: #101318; color: #eef1f6; } '
                               b'picture { background: black; } headerbar { background: #1c222c; }')
            Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), css,
                                                      Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
            keys = Gtk.EventControllerKey()
            keys.connect('key-pressed', self.key)
            self.win.add_controller(keys)
            self.sources = [GLib.timeout_add(16, self.draw)]
            self.win.present()
            # Status is read on a worker thread and handed to the main loop.
            self.poller = client.StatusPoller(
                lambda values, error: GLib.idle_add(self.status_arrived, values, error),
                interval=0.5).start()
            if args.smoke_seconds:
                self.sources.append(GLib.timeout_add_seconds(args.smoke_seconds, self.smoke_done))

        def fullscreen(self):
            full = not self.win.is_fullscreen()
            self.header.set_visible(not full)
            self.status.set_visible(not full)
            self.win.fullscreen() if full else self.win.unfullscreen()

        def key(self, _controller, key, _code, _state):
            if key == Gdk.KEY_F11 or (key == Gdk.KEY_Escape and self.win.is_fullscreen()):
                self.fullscreen()
                return True
            return False

        def toggle_play(self, _button):
            self.want_running = not self.want_running
            self.pause.set_label('Pause' if self.want_running else 'Resume')
            if not self.want_running:
                self.stop()
            self.refresh()

        def toggle_audio(self, button):
            self.audio_enabled = button.get_active()
            self.audio_failed = False
            self.audio_message = ''
            if not self.audio_enabled:
                self.stop_pipeline('audio')
            self.refresh()

        def set_volume(self, scale):
            if self.audio:
                self.audio.get_by_name('volume').set_property('volume', scale.get_value() / 100)

        def watch(self, pipeline, kind):
            bus = pipeline.get_bus()
            bus.add_signal_watch()
            bus.connect('message', self.bus_message, kind)

        def bus_message(self, _bus, message, kind):
            if message.type == Gst.MessageType.ERROR:
                error, _debug = message.parse_error()
                print(f'{kind}: {error.message}', file=sys.stderr, flush=True)
                if kind == 'audio':
                    self.stop_pipeline('audio')
                    self.audio_failed = True
                    self.audio_message = 'Audio unavailable — toggle Sound to retry.'
                else:
                    self.stop()
                    self.want_running = False
                    self.pause.set_label('Retry')
                    self.show_message('Could not receive video from the GC573. If OBS is capturing at another '
                                      'resolution, match it or close OBS, then press Retry.')
                    self.status.set_text(error.message)
            elif message.type == Gst.MessageType.LATENCY:
                pipeline = self.audio if kind == 'audio' else self.video
                if pipeline:
                    pipeline.recalculate_latency()

        def sample(self, sink):
            sample = sink.emit('pull-sample')
            if sample is None:
                return Gst.FlowReturn.EOS
            info = GstVideo.VideoInfo.new_from_caps(sample.get_caps())
            buffer = sample.get_buffer()
            ok, mapped = buffer.map(Gst.MapFlags.READ)
            if not ok:
                return Gst.FlowReturn.ERROR
            try:
                # Copy before PipeWire reuses its buffer. GTK texture creation
                # stays on the main thread; replacing this slot drops stale frames.
                data = GLib.Bytes.new(mapped.data)
                packed = info.finfo.format == GstVideo.VideoFormat.BGR
                self.frames.put((info.width, info.height, info.stride[0], data, packed))
            finally:
                buffer.unmap(mapped)
            return Gst.FlowReturn.OK

        def draw(self):
            frame = self.frames.take()
            if frame is not None and self.video:
                width, height, stride, data, packed = frame
                layout = Gdk.MemoryFormat.B8G8R8 if packed else Gdk.MemoryFormat.B8G8R8X8
                texture = Gdk.MemoryTexture.new(width, height, layout, data, stride)
                self.picture.set_paintable(texture)
                self.message.set_visible(False)
                self.last_frame = time.monotonic()
                self.rendered += 1
            return True

        def show_message(self, text):
            self.picture.set_paintable(None)
            self.message.set_text(text)
            self.message.set_visible(True)

        def stop_pipeline(self, kind):
            pipeline = getattr(self, kind)
            setattr(self, kind, None)
            if pipeline:
                pipeline.get_bus().remove_signal_watch()
                self.change_state(pipeline, Gst.State.NULL, kind)

        def change_state(self, pipeline, state, kind):
            # Never on the GTK main loop: pipewiresrc can wait inside a state
            # change for as long as PipeWire does not settle the format (seen
            # while another client held the node in a different format).
            def run():
                if (pipeline.set_state(state) == Gst.StateChangeReturn.FAILURE and
                        state == Gst.State.PLAYING):
                    GLib.idle_add(self.start_failed, pipeline, kind)
            threading.Thread(target=run, name=f'gc573-{kind}-state', daemon=True).start()

        def start_failed(self, pipeline, kind):
            if getattr(self, kind) is not pipeline:
                return GLib.SOURCE_REMOVE  # already replaced or stopped
            if kind == 'audio':
                self.stop_pipeline('audio')
                self.audio_failed = True
                self.audio_message = 'Audio could not start. Toggle Sound to retry.'
            else:
                self.stop()
                self.want_running = False
                self.pause.set_label('Retry')
                self.show_message('Could not start the PipeWire video stream. Press Retry.')
            return GLib.SOURCE_REMOVE

        def stop(self):
            self.stop_pipeline('audio')
            self.stop_pipeline('video')
            self.frames.take()
            self.active_size = self.joined = None
            self.last_frame = 0
            self.audio_failed = False
            self.audio_message = ''

        def start_video(self, width, height, fps):
            self.capture_rate = FrameRate()
            self.video = Gst.parse_launch(video_pipeline(width, height, fps))
            self.video.get_by_name('frames').connect('new-sample', self.sample)
            self.watch(self.video, 'video')
            self.active_size = (width, height, fps)
            self.last_frame = time.monotonic()
            self.change_state(self.video, Gst.State.PLAYING, 'video')

        def start_audio(self):
            self.audio = Gst.parse_launch(audio_pipeline())
            self.set_volume(self.volume)
            self.watch(self.audio, 'audio')
            self.change_state(self.audio, Gst.State.PLAYING, 'audio')

        def refresh(self):
            self.show_paused()
            if self.poller:
                self.poller.refresh()

        def show_paused(self):
            if not self.want_running and self.pause.get_label() != 'Retry':
                self.show_message('Preview paused')
                self.status.set_text('Resume to view your console')

        def status_arrived(self, values, error):
            if not self.poller:
                return GLib.SOURCE_REMOVE  # closed while this result was queued
            try:
                self.apply_status(values, error)
            except (RuntimeError, GLib.Error) as exc:
                self.stop()
                self.want_running = False
                self.pause.set_label('Retry')
                self.show_message(str(exc))
            return GLib.SOURCE_REMOVE

        def apply_status(self, values, error):
            if not self.want_running:
                self.show_paused()
                return
            streaming = self.video is not None
            action, detail, note = plan(values, error, not args.limit_1080p, streaming, self.joined)
            if action == 'keep':
                if not self.video:
                    self.show_message(detail)
                self.status.set_text(note)
                return
            if action == 'stop':
                self.stop()
                self.show_message(detail)
                self.status.set_text(note)
                return
            size = detail
            if self.video and self.active_size != size:
                self.stop()
            if not self.video:
                self.start_video(*size)
                self.joined = size if size == shared_format(values) else None
            if self.audio_enabled and not self.audio and not self.audio_failed:
                self.start_audio()
            if time.monotonic() - self.last_frame > 3:
                self.show_message('Waiting for video frames…')
            sound = self.audio_message or ('Sound on' if self.audio else
                                           'No sound: GStreamer pulse plugins missing' if missing_audio else 'Sound off')
            if values.get('daemon_state') == 'test-pattern':
                self.status.set_text(f'Test pattern  →  Preview {size[0]} × {size[1]} · {sound}')
                return
            input_fps = values.get('input_fps_milli', 0) / 1000
            capture_fps = min(input_fps, values.get('capture_fps_limit', 60))
            measured = self.capture_rate.update(values.get('capture_frames', 0), time.monotonic())
            cadence = f'{measured:.1f} fps captured' if measured is not None else f'up to {capture_fps:.2f} fps'
            source = f"HDMI {values['input_width']} × {values['input_height']} · {input_fps:.2f} Hz"
            self.status.set_text(f'{source}  →  Preview {size[0]} × {size[1]} · {cadence} · {sound}')

        def close(self, *_args):
            for source in self.sources:
                GLib.source_remove(source)
            self.sources = []
            if self.poller:
                self.poller.stop()
                self.poller = None
            self.stop()
            if self.presence:
                self.presence.stop()
                self.presence = None
            return False

        def smoke_done(self):
            print(f'preview_received={self.frames.count} preview_rendered={self.rendered} '
                  f'audio_running={int(self.audio is not None)}', flush=True)
            self.close()
            self.quit()
            return False

    app = Preview()
    result = app.run([])
    if args.smoke_seconds and not app.rendered:
        return 1
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mute', action='store_true', help='Start without local console audio')
    parser.add_argument('--limit-1080p', action='store_true', help='Use up to 1080p60 even when native 1440p120 is available')
    parser.add_argument('--smoke-seconds', type=int, default=0, help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        sys.exit(run_gui(args))
    except (ImportError, ValueError, RuntimeError) as exc:
        sys.exit(f'GC573 Preview could not start: {exc}')
