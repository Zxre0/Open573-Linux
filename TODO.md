# GC573 driver work

Current driver: 0.48.0, the userspace driver `gc573d` (VFIO + PipeWire).
Hardware validation and implementation are tracked separately; an unchecked
item has not been demonstrated complete.

## Userspace driver (0.48.0)

0.48.0 replaces the `gc573_native` kernel module with `gc573d`. The register
sequences are unchanged; hardware access, interrupts, DMA memory, the media
interfaces (PipeWire instead of V4L2/ALSA), startup and installation are new.
**It has not been run on the real card yet.**

- [x] Move the register protocol out of kernel code: `driver/` is portable C
  shared by the daemon and the tests.
- [x] Reach the card through vfio-pci: BAR0 mapping, one MSI-X/MSI vector as
  an eventfd, pinned DMA memory mapped through the IOMMU below 4 GiB,
  refusal of a device with bus mastering already on. Unit tests only.
- [x] Publish `gc573_video` (BGR/BGRx/BGRA) and `gc573_audio` (S16LE 48 kHz
  stereo) PipeWire nodes. Verified with the test pattern only: GStreamer capture
  at 1080p60 and 1440p120 and an audio recording through a live PipeWire.
- [x] Port the checked startup, checkpoint and mode switching into the daemon;
  control socket with `status`, `version`, `rgb` and `mode`; status text with the
  kernel module's key names. Tested against fakes and a simulated FPGA.
- [x] System service running as the desktop user, root pre-start step for the
  vfio-pci binding, retirement of the kernel-module installation.
- [ ] **First run on the card** (checklist in
  [docs/testing.md](docs/testing.md#first-hardware-run-checklist)).
- [ ] Find out whether vfio-pci resets the card when the device is opened or
  closed. The test PC's `reset_method` for the card is `bus` (secondary bus
  reset only), and vfio-pci normally tries a reset at open and close, so each
  service start/stop may reset it. Check HDMI passthrough and FPGA/receiver
  state after `systemctl restart gc573d`. Mode switches keep the device open.
- [ ] Find out whether the card offers MSI-X or only MSI through VFIO, and
  that interrupts arrive.
- [ ] Measure I2C read-start timing. The kernel module sampled the first
  status with interrupts disabled; the daemon can only use real-time priority.
  Watch `start_read_max_us` and `start_read_late` under load.
- [ ] Check audio for dropouts: two 10 ms DMA buffers leave little slack for
  interrupt-thread latency.
- [ ] Test OBS's PipeWire camera source. It accepts BGRx/BGRA according to
  the OBS source, which is all that has been checked.
- [ ] Investigate the GStreamer `pipewiresrc` stall after a mid-stream size
  change (a plain PipeWire consumer did not stall), and the `pipewiresink`
  hang on shutdown that made Preview play audio through `pulsesink`.
- [ ] Repeat the kernel-module hardware results below with `gc573d`.

## Results from the kernel-module driver (0.40–0.47)

Checked items in this section were demonstrated with the kernel module on
hardware. They describe the shared register sequences; they are not results
for `gc573d` until repeated.

- [x] Deliver live native OBS video: 1920×1080 at 60 fps verified.
- [x] Implement RGB control: original generated rainbow, solid color, off,
  brightness, reset restoration, and read-only keepalive. Controls pass while
  video streams, and saved app settings are restored at startup.
- [x] Confirm physical RGB operation. The user reports that RGB works great
  on 0.42.0 (2026-09-22).
- [x] Install system boot startup with saved RGB restoration, bounded
  HDMI-lock waits and checkpoints for temporary retries.
- [x] Verify automatic loading after reboot with the startup fix. The user
  confirmed it works; delayed-lock/resume/failure cases also pass startup tests.
- [x] Fix a cleaned-up HDMI OUT status-read error stopping healthy capture.
  Retry monitor-side read errors on the ordinary polling schedule; preserve
  stopped handling for register-transfer, cleanup and configuration failures.
- [x] Fix the 2026-09-27 reboot failure at receiver startup: accept latched
  WRITE_DONE (status 1), while requiring a fresh read and preserving IRQ guards.
- [ ] Verify startup after a full power-off/power-on cycle, separately from reboot.
- [x] Register capture/audio and RGB before HDMI input is available; finish
  checked HDMI startup in the background without reloading.
  Hardware registration with zero FPGA input followed by 1080p60 acquisition passed.
- [ ] Verify a fresh boot with HDMI physically unplugged, then connect the source.
- [x] Retry restored receiver timing measurements during deferred startup instead
  of stopping permanently on a transient range error. PS5 capture recovered;
  simulated invalid geometry/clock followed by valid timing passes.
- [ ] Verify another fresh boot with the 0.43.1 receiver-timing retry fix.
- [x] Implement HDMI audio through dedicated guarded DMA buffers, stereo
  48 kHz S16_LE (then an ALSA device, now the `gc573_audio` PipeWire node).
  Audio/video run together; either stream can stop/restart independently.
- [x] Verify non-silent stereo HDMI audio reaches an OBS recording. The local
  30-second 18:59:54 test contains audio in both channels, peaks -34.1/-33.7 dBFS,
  no clipped samples, and audio/video track endpoints within 19 ms. This proves
  recorded samples, not content synchronization or channel labeling.
- [ ] Verify left/right channel order, source-relative levels and content A/V
  synchronization with a known reference stimulus.
- [x] Implement queue recovery when the same supported FPGA input disappears
  and returns. DMA stays stopped while the expected input is absent.
- [x] Implement bounded 720p geometry and source-timed 1080p frame intervals,
  dynamic descriptor lengths/clip geometry, and source-change handling.
- [ ] Validate 720p and additional 1080p rates with matching source signals.
- [x] Confirm signal-loss recovery in the current setup. The user reports it
  works great on 0.42.0 (2026-09-22); the exact loss/reconnect method was not specified.
- [ ] Document separate HDMI cable, source power and resolution-change recovery
  tests, including splitter/receiver relocking.
- [x] Add an experimental HDMI OUT mode with display EDID filtering, up to
  600 MHz RGB8 SDR output and SCDC configuration; keep host DMA disabled.
  Live PS5 3840×2160 negotiation reached monitor clock/channel lock and scrambling.
- [x] Add persistent capture/passthrough selection and checked return to capture.
- [ ] Validate physical 1440p120/144 and 1080p240 passthrough, output audio, and
  nominal 4K60 refresh. Correct the high-rate clock estimate before calling it measured 60 Hz.
- [ ] Implement HDR/deep-color passthrough and validate source/sink hotplug and
  cold startup in passthrough mode.
- [ ] Implement and validate native capture at 1080p240, 1440p144 and 4K60.
  Current host output uses RGB24 at up to 1080p60 (1440p120 on Gen2 ×4);
  higher-rate input uses an experimental dual-TTL path. High-rate RGB24
  exceeds a Gen 2 ×2 link's capacity. Lower-bandwidth formats and/or a
  suitable ×4 slot are needed.
- [x] Add TX2 activation and bounded RGB8 output setup alongside internal TX1.
  Hardware changed TX2 status from 0x17 to 0x9f; 38 output readbacks passed.
  Capture registration attempts TX2 setup and preserves an already enabled port.
- [x] Confirm HDMI OUT video after the TX2 fix. The user confirmed working
  physical output on 2026-09-22 with driver 0.42.0 and the current 1080p60 source.
- [x] Confirm acceptable passthrough latency in use. The user reports that
  latency is really good on 0.42.0 (2026-09-22).
- [ ] Verify HDMI OUT audio and measure passthrough latency independently of
  OBS preview. No numerical latency measurement has been recorded.
- [ ] Implement and verify external-output hotplug recovery after driver startup.
- [x] Add GC573 Preview: a shareable GTK4 console window with bounded video
  buffering, stereo audio playback, volume, pause and fullscreen controls.
  Live 1080p59.94 PS5 video and nonzero stereo audio observed locally
  (kernel-module era; Preview now reads the PipeWire nodes).
- [ ] Verify a Discord viewer receives both the preview picture and console audio.
- [x] Implement FPGA scaling with original generated six-tap filters, independent
  input/output geometry, and capture pacing before DMA. Real 1080p→720p capture
  and 60→30 fps pacing passed with intact guards and inspected picture.
- [x] Implement experimental combined `scaled` mode: monitor-derived EDID up to
  1440p120, separate TX1/TX2 setup, dual-TTL receiver output, shared I2C locking,
  persistent boot selection, and separate input/capture information in the apps.
- [x] Fix transient scaled-mode format rejection (`-95`) and link-readiness
  races; keep transport failures stopped. Validate retries with failure injection.
- [x] Configure FPGA dual-pixel DDR input, account for interface-period width,
  and preserve packing across capture reset. Hardware 1440p59.94 → 1080p59.94
  capture passed 300 frames and reopening, with intact guards and inspected image.
- [x] Confirm physical 1440p passthrough: user reports working output. This
  report does not specify 120 Hz or constitute a latency measurement.
- [x] Implement continuation after a completed HDMI setup waits for link-ready,
  rechecking source clock before output enable. A changed rate discards the
  pending setup; incomplete writes/transport errors remain stopped. TX1/TX2
  continuation, rate-change and transfer-failure tests pass.
- [x] Validate simultaneous **actual 1440p120 input/passthrough and 1080p60 capture**.
  On 0.45.3 the user confirmed 120 Hz working, and the driver measured
  2560×1440 at 119.89 Hz while delivering 1,200 1080p frames in 20 seconds
  (60.00 fps), with increasing nonzero PCM and intact video/audio DMA guards.
  The 0.45.1 final-link-check stop is addressed by the 0.45.2 continuation;
  0.45.3 also protects the first I2C status sample against missed busy intervals
  (with interrupts disabled, which `gc573d` cannot do; see above).
- [x] Observe automatic 60→120 recovery in combined mode without a driver reload.
- [x] Add native 2560×1440 BGR24 capture buffers, scaler bypass and 120 fps
  negotiation for Gen2 ×4 links, with upstream bandwidth checks.
  Preview selects native capture automatically, with a 1080p60 fallback option.
- [x] Find and fix the FPGA timer’s reset-time 60 fps cap. A five-second live
  119.89 Hz input test reached approximately 119.8 fps with zero capture errors
  and intact DMA guards. The native timer is also bounded by the source rate.
- [x] Recover a stalled internal HDMI transmitter with one port-local setup;
  validate 30 seconds of native 1440p120 delivery at 119.87 fps and inspect Preview.
  Add a bounded automatic recovery after six same-rate lock observations.
- [ ] Verify extended native 1440p120 capture, full-frame motion/uniqueness,
  audio and recovery through source-rate/resolution changes on the ×4 link.
- [ ] Validate repeated combined-mode 60↔120 transitions, physical HDMI OUT audio,
  cold boot and source/display hotplug. Check latency independently of preview.
- [x] Build and install a GTK4 desktop app with RGB controls, live measured
  resolution/frame rate, capture/audio state and disconnected/error feedback.
- [x] Prepare source for GitHub: portable paths and PCI discovery, GPL-2.0-only,
  contributor/protocol/testing documentation, CI, and clean-checkout tests.
  Source repository: https://github.com/Zxre0/Open573-Linux.
  Private captures,
  research binaries and generated files are excluded from the staged source.

The remaining hardware checks require reference playback, controlled
source/cable changes, latency measurements or a full power cycle. Passing registers, compilation,
simulated hardware and silent recordings cannot substitute for those checks.
