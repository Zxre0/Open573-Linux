#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""GC573 Preview's capture decisions and pipelines, without a window."""
import importlib.util
from pathlib import Path
import sys
import unittest

APP = Path(__file__).resolve().parents[1] / 'app'
sys.path.insert(0, str(APP))
spec = importlib.util.spec_from_file_location('preview', APP / 'gc573_preview.py')
preview = importlib.util.module_from_spec(spec)
spec.loader.exec_module(preview)


class PreviewTest(unittest.TestCase):
    def test_measured_capture_rate_and_stream_counter_reset(self):
        rate = preview.FrameRate()
        self.assertIsNone(rate.update(500, 1))
        self.assertIsNone(rate.update(560, 1.5))
        self.assertEqual(rate.update(620, 2), 120)
        self.assertEqual(rate.update(740, 4), 60)
        self.assertIsNone(rate.update(0, 4.5))
        self.assertEqual(rate.update(120, 5.5), 120)

    def test_native_capture_requires_both_link_capacity_and_combined_mode(self):
        state = dict(scaled_capture=1, capture_native_1440p120=1, input_width=2560)
        self.assertEqual(preview.preview_format(state), (2560, 1440, 120))
        self.assertEqual(preview.preview_format(state, False), (1920, 1080, 60))
        self.assertEqual(preview.preview_format(dict(state, capture_native_1440p120=0)), (1920, 1080, 60))
        self.assertEqual(preview.preview_format(dict(state, scaled_capture=0)), (1920, 1080, 60))
        self.assertEqual(preview.preview_format(dict(state, input_width=1280)), (1280, 720, 60))

    def test_capture_guards_do_not_treat_registered_passthrough_as_video(self):
        good = dict(hdmi_ready=1, input_present=1, input_width=1920, input_height=1080)
        self.assertIsNone(preview.capture_problem(good))
        for bad in (dict(passthrough_only=1), dict(hdmi_ready=0), dict(input_present=0),
                    dict(hdmi_error=-110), dict(input_width=2560, input_height=1440)):
            with self.subTest(bad=bad):
                self.assertIsNotNone(preview.capture_problem(dict(good, **bad)))

    def test_scaled_capture_accepts_1440_only_in_combined_mode(self):
        state = dict(scaled_capture=1, combined_ready=1, hdmi_ready=1,
                     input_present=1, input_width=2560, input_height=1440)
        self.assertIsNone(preview.capture_problem(state))
        self.assertIsNotNone(preview.capture_problem(dict(state, combined_error=-110)))
        self.assertIsNotNone(preview.capture_problem(dict(state, input_width=3840, input_height=2160)))

    def test_scaled_format_wait_clears_when_supported_input_returns(self):
        state = dict(scaled_capture=1, combined_ready=1, hdmi_ready=1,
                     input_present=1, input_width=2560, input_height=1440,
                     external_active=0, external_waiting=1)
        self.assertIsNone(preview.capture_problem(state))
        self.assertIn('resume automatically', preview.capture_problem(
            dict(state, external_format_rejected=1)))
        self.assertIsNone(preview.capture_problem(dict(state, external_format_rejected=0)))

    def test_slow_renderer_discards_stale_frames(self):
        slot = preview.LatestFrame()
        for i in range(100):
            slot.put(i)
        self.assertEqual(slot.take(), 99)
        self.assertIsNone(slot.take())
        self.assertEqual(slot.count, 100)

    def test_daemon_states_decide_whether_to_capture(self):
        ready = dict(daemon_state='ready', daemon_busy=0, hdmi_ready=1, input_present=1,
                     input_width=1920, input_height=1080)
        self.assertEqual(preview.plan(ready, None), ('run', (1920, 1080, 60), None))
        action, message, _status = preview.plan(None, 'nothing listens')
        self.assertEqual((action, message), ('stop', 'nothing listens'))
        # Startup holds the card: keep any stream, PipeWire carries it over.
        self.assertEqual(preview.plan(dict(daemon_state='starting', daemon_busy=1), None)[0], 'keep')
        self.assertEqual(preview.plan(None, preview.client.NoAnswer('switching'))[0], 'keep')
        action, message, _status = preview.plan(
            dict(daemon_state='stopped', daemon_busy=0, daemon_last_error='IOMMU disabled'), None)
        self.assertEqual(action, 'stop')
        self.assertIn('IOMMU disabled', message)
        self.assertEqual(preview.plan(dict(daemon_state='waiting', daemon_busy=0), None)[0], 'stop')
        self.assertEqual(preview.plan(dict(ready, input_present=0), None)[0], 'stop')
        self.assertEqual(preview.plan(dict(daemon_state='test-pattern', daemon_busy=0), None),
                         ('run', (1920, 1080, 60), None))
        native = dict(ready, scaled_capture=1, combined_ready=1, capture_native_1440p120=1,
                      input_width=2560, input_height=1440)
        self.assertEqual(preview.plan(native, None)[1], (2560, 1440, 120))
        self.assertEqual(preview.plan(native, None, False)[1], (1920, 1080, 60))

    def test_preview_joins_a_stream_another_client_runs(self):
        ready = dict(daemon_state='ready', daemon_busy=0, hdmi_ready=1, input_present=1,
                     input_width=1920, input_height=1080, pw_connected=1)
        obs = dict(ready, pw_video_running=1, pw_video_width=1280, pw_video_height=720,
                   pw_video_rate='60000/1001')
        self.assertEqual(preview.plan(obs, None)[1], (1280, 720, '60000/1001'))
        # Once joined, the preview keeps that format while the stream shows it.
        joined = (1280, 720, '60000/1001')
        self.assertEqual(preview.plan(obs, None, streaming=True, joined=joined)[1], joined)
        # Its own stream is what the status shows while the preview runs.
        self.assertEqual(preview.plan(obs, None, streaming=True)[1], (1920, 1080, 60))
        self.assertEqual(preview.plan(dict(obs, pw_video_running=0), None)[1], (1920, 1080, 60))
        self.assertEqual(preview.plan(dict(obs, pw_video_rate='0/1'), None)[1], (1920, 1080, 60))
        self.assertIn('framerate=60000/1001', preview.video_pipeline(1280, 720, '60000/1001'))
        self.assertEqual(preview.plan(dict(ready, pw_connected=0), None)[0], 'stop')

    def test_pipelines_use_the_pipewire_nodes(self):
        video = preview.video_pipeline(2560, 1440, 120)
        audio = preview.audio_pipeline()
        self.assertIn('pipewiresrc name=camera target-object=gc573_video', video)
        self.assertIn('format={ BGR, BGRx, BGRA },width=2560,height=1440,framerate=120/1', video)
        self.assertIn('max-buffers=1 drop=true', video)
        self.assertIn('pulsesrc name=console device=gc573_audio', audio)
        self.assertIn('pulsesink client-name="GC573 Preview"', audio)
        self.assertIn('volume name=volume', audio)
        for old in ('v4l2src', 'alsasrc', 'hw:', '/dev/'):
            self.assertNotIn(old, video + audio)

    def test_pipelines_parse(self):
        try:
            import gi
            gi.require_version('Gst', '1.0')
            from gi.repository import Gst
        except (ImportError, ValueError):
            self.skipTest('GStreamer introspection is not installed')
        Gst.init(None)
        for elements, description in ((preview.VIDEO_ELEMENTS, preview.video_pipeline(1920, 1080, 60)),
                                      (preview.AUDIO_ELEMENTS, preview.audio_pipeline())):
            with self.subTest(description=description):
                missing = [name for name in elements if not Gst.ElementFactory.find(name)]
                if missing:
                    self.skipTest(', '.join(missing) + ' not installed')
                Gst.parse_launch(description).set_state(Gst.State.NULL)

if __name__ == '__main__':
    unittest.main()
