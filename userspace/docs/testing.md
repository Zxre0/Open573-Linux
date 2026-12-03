# gc573d validation

This page covers the optional userspace driver `gc573d` (0.48.0). Commands are
run from the repository root. Test evidence for the kernel module, the
repository's default driver, and for the shared register protocol is in the
root [docs/testing.md](../../docs/testing.md).

## Status

On 2026-12-02 `gc573d` ran on the owner's card for the first time (CachyOS,
kernel `7.3.7-2-cachyos-eac`, card at `0000:05:00.0` in IOMMU group 16, shared
only with a bridge on `pcieport`):

- `gc573d.service` started, and a 1080p59.94 input was detected in `capture`
  mode.
- After `gc573d mode scaled`, GStreamer `pipewiresrc` captured 120 frames at
  2560×1440 from a 1440p59.94 source.
- `pw-record` recorded HDMI audio from `gc573_audio`.

The owner has since tested a 120 Hz source. Not yet checked with `gc573d`:
long runs, OBS, service restarts, and the `passthrough` and
`experimental-144hz` modes. Two later
changes (start in `scaled` when no mode is saved; 2560×1440 offered only in the
scaled profiles) pass the tests below but have not been run on the card yet.
The rest of the [first hardware run checklist](#first-hardware-run-checklist)
is still open.

Before that run, `gc573d` was verified without hardware only:

- `userspace/tools/test.sh`: the daemon unit tests against fakes and a
  simulated FPGA, Python tests and shell checks (below).
- `gc573d --test-pattern` through a live PipeWire 1.6: GStreamer
  `pipewiresrc` captured the video node at 1080p60 and 1440p120, and the
  audio node was recorded. In that testing a `pipewiresrc` consumer stalled
  after a mid-stream size change while a plain PipeWire consumer did not, and
  GStreamer `pipewiresink` hung on shutdown (GC573 Preview therefore plays
  audio through `pulsesink`).

OBS has not been tested with the PipeWire nodes; that its PipeWire camera
source accepts BGRx/BGRA was checked by reading the OBS source only.

The other hardware results of this project were measured with the kernel
module. The register sequences are the same code, so those results describe
the protocol, but they are not results for `gc573d` until repeated.

## Automated tests

`userspace/tools/test.sh` builds `gc573d` (`make -C userspace`), then runs,
with AddressSanitizer and UndefinedBehaviorSanitizer:

- the daemon unit tests `userspace/tests/daemon/*_test.c`, built with the
  shared `driver/*.c` protocol code where they need it, each against a fake (no card,
  no PipeWire): the control socket (`control_test`), VFIO helpers such as card
  discovery, IOMMU-group checks, link bandwidth and the IOVA allocator
  (`vfio_test`), the status text (`status_test`), the capture/audio/LED engine
  against a simulated FPGA (`engine_test`), startup sequencing and the
  checkpoint (`startup_test`), and the card lifecycle with the real and a
  stand-in engine (`card_test`, `card_stub_test`);
- `python3 -m unittest discover -s tests -p '*_test.py'` in `userspace/`:
  apps, socket client, mode tool, diagnostics, installer/uninstaller, probe
  runner and `vfio-bind` against a simulated filesystem;
- `bash -n` on every shell script in `userspace/` and `userspace/tools/`, and
  shellcheck when installed.

It needs no card and no root and takes about a minute. The register-protocol
harnesses (`tests/*_test.c` against `driver/*.c`, with fake I/O for transfer
failures, stale completion flags, readback mismatches, timeouts, cleanup,
bank/address guards, DMA bounds and LED-program generation) are run by the
repository's `tools/test.sh`, not by `userspace/tools/test.sh`. CI (GitHub
Actions, Ubuntu 24.04) installs `build-essential pkg-config
libpipewire-0.3-dev python3 shellcheck` among the kernel-module build
dependencies and runs both `tools/test.sh` and `userspace/tools/test.sh`.
Neither has a PCI card attached.
The fakes do not simulate an entire HDMI source or establish analog
calibration quality. Do not describe compilation, simulated hardware or
period interrupts as proof of working video/audio content.

`userspace/tests/daemon/pw_demo.c` is a manual PipeWire demo (it publishes
the test source through `pw.c` and can swap sources, force renegotiation or
inject errors); `userspace/tools/test.sh` does not run it.

## Test pattern

`gc573d --test-pattern` needs no card: it publishes moving colour bars with a
frame counter and a quiet 440 Hz tone on the same `gc573_video` and
`gc573_audio` nodes (1280×720 and 1920×1080 up to 60 fps, 2560×1440 up to
120 fps). `gc573d status` then reports `daemon_state=test-pattern` and the
`pw_*` lines; `mode` requests are refused. Stop the service first if it is
running, or run the pattern on a machine without the card.

## Diagnostic probes

`gc573d --probe NAME` runs one diagnostic step on the card, prints its
key=value status text and exits. It is the `gc573d` counterpart of the kernel
module's `tools/load-probe.sh --NAME` and module parameters. Only one process
can hold the card, so stop the service first; `userspace/tools/probe.sh NAME`
does that for you (and restarts it), runs the probe as your user with the
service's limits and `/run/gc573` state through `systemd-run`, and saves the
output in `userspace/reports/probe-*.log`.

Probe names (from `userspace/daemon/startup.c`): `identity`, `board-state`,
`fpga-status`, `i2c-id`, `i2c-layout`, `block-id`, `gpio-prepare`,
`receiver-id`, `receiver-status`, `receiver-write-test`, `receiver-init`,
`receiver-calibrate`, `receiver-clock`, `receiver-timing`,
`receiver-edid-read`, `receiver-edid-configure`, `receiver-input`,
`receiver-video`, `receiver-output`, `splitter-id`, `splitter-startup`,
`splitter-prepare`, `splitter-clock`, `splitter-timing`, `splitter-map`,
`splitter-rx-calibrate`, `splitter-rx-setup`, `splitter-rx-finish`,
`splitter-tx-prepare`, `splitter-tx-ports`, `splitter-tx-initialize`,
`splitter-tx-finish`, `splitter-link-status`, `splitter-input`,
`splitter-edid-read`, `splitter-edid-enable`, `splitter-port1-activate`,
`splitter-port1-clock`, `splitter-port1-setup`, `splitter-port1-output`,
`splitter-port2-activate`, `splitter-port2-output`, `sink-edid`,
`capture-once`, `capture-profile`.

`identity`, `board-state` and `fpga-status` only read registers. Many of the
others write to the receiver or splitter, and those changes stay after the
probe; the probe then prints a note saying so. Probes do not update the
startup checkpoint, so after a writing probe the next service start may refuse
the card as partially initialized; a reboot gives a cold card again. While
the service runs, a probe cannot open the card (its VFIO group is in use).

## First hardware run checklist

Work through this with the card and record the results under
[Status](#status). The 2026-12-02 run covered the installation and parts of
steps 4–6 (capture-mode input detection, scaled-mode GStreamer capture,
`pw-record` audio); the other steps, including the details asked for in
step 3, are still open.

1. Before installing: `make -C userspace && userspace/.build/gc573d --check`.
   Expect `ok:` for the card and IOMMU group; the vfio-pci binding and
   `/dev/vfio/GROUP` problems are expected until the service has run once.
2. `./install.sh --userspace` (or `./install.sh --userspace --skip-deps`). It
   ends with the service status and `gc573d --check` as the service runs it;
   all lines should be `ok:`.
3. After the first start, read `journalctl -u gc573d.service -b --no-pager` and
   `gc573d status`. Note `daemon_state`, `daemon_result` and
   `daemon_last_error`; whether the card was treated as cold (full checked
   start) or initialized; anything vfio-pci logged about a reset
   (`journalctl -k`); and whether interrupts arrive (MSI-X or MSI).
4. With a 1080p60 RGB8 SDR source: `hdmi_ready=1`, `input_present`, and
   `capture_error=0`. Check HDMI OUT picture.
5. `gst-launch-1.0 pipewiresrc target-object=gc573_video ! videoconvert !
   autovideosink`, then GC573 Preview, then OBS's PipeWire camera source.
   Compare `pw_video_fps` and `pw_video_frames` with the input rate; check
   `capture_guard_ok=1`, `capture_error=0` and `pw_video_dropped`.
6. Audio: record from `gc573_audio` for a minute; check for dropouts and
   `pw_audio_overruns`, `pw_audio_underruns`, `pw_audio_resyncs`,
   `audio_guard_errors` and `audio_nonzero_bytes`.
7. Note `start_read_max_us` and `start_read_late` at idle and under CPU load.
8. RGB from GC573 Control and `gc573d rgb`, during capture.
9. Mode switches: `gc573d mode scaled`, `passthrough`, back to `capture`, with
   an application holding the video node open; `experimental-144hz` from a
   cold card.
10. `sudo systemctl restart gc573d.service`, then repeat step 3. This is where
    a vfio-pci reset on close and open would show: check whether HDMI
    passthrough blips and whether startup takes the short path, the full
    path, or refuses the card.
11. Reboot and repeat steps 3–4 (cold start from boot, with the saved mode).
12. `./uninstall.sh`, and check that `lspci -k` shows the card with no driver.
13. Switch back: `./install.sh` (kernel module), then `./install.sh --userspace`
    again; check that each removes the other.

## Kernel-module results

Hardware results measured with the kernel module `gc573_native` (0.40–0.47:
OBS capture, V4L2 compliance, ALSA audio, TX2 output, 1440p120 passthrough
with 1080p60 capture, native 1440p capture, reboot startup fixes) are in the
root [docs/testing.md](../../docs/testing.md). They are evidence for the
shared register sequences, not results for `gc573d`.
