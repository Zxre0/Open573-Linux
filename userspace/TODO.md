# gc573d (userspace driver) work

Open items of the optional userspace driver `gc573d` (VFIO + PipeWire),
version 0.48.0. The kernel module, the repository's default driver, and the
register protocol both drivers share are tracked in the root
[TODO](../TODO.md). Hardware validation and implementation are tracked
separately; an unchecked item has not been demonstrated complete.

## Userspace driver

`gc573d` uses the register-protocol code of the kernel module unchanged;
hardware access, interrupts, DMA memory, the media interfaces (PipeWire
instead of V4L2/ALSA), startup and installation are its own. **It has had one
first run on the card and nothing more** (see
[docs/testing.md](docs/testing.md#status)).

- [x] Build the register protocol without kernel code: `userspace/Makefile`
  compiles the shared files in `driver/` and leaves out the kernel glue.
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
  vfio-pci binding, retirement of the kernel-module installation;
  `./install.sh --userspace` from the repository root, and switching back
  with `./install.sh`.
- [x] First run on the card (2026-12-02, CachyOS `7.3.7-2-cachyos-eac`): the
  service started, 1080p59.94 input detected in `capture` mode; after
  `gc573d mode scaled`, 120 frames at 2560×1440 from a 1440p59.94 source
  through GStreamer, and HDMI audio recorded with `pw-record`.
- [x] 120 Hz source, tested by the owner.
- [ ] Rest of the [first hardware run checklist](docs/testing.md#first-hardware-run-checklist):
  long runs, OBS, service restarts, reboot, the `passthrough` and
  `experimental-144hz` modes, RGB during capture, uninstall.
- [ ] Run on the card: start in `scaled` with no saved mode, and 2560×1440
  offered only in the scaled profiles. Both pass the tests only.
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
- [ ] Repeat the kernel-module hardware results (root [TODO](../TODO.md) and
  [docs/testing.md](../docs/testing.md)) with `gc573d`.
