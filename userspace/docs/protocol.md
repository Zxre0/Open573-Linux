# gc573d: how the userspace driver reaches the card

This page covers the optional userspace driver `gc573d`. The register protocol
itself (HDMI path, external output, video and audio DMA, lighting, scaling,
the combined and high-rate HDMI modes, and the hardware observations behind
them) is described in the root [docs/protocol.md](../../docs/protocol.md). It
is implemented once, in `driver/` at the repository root, and shared by the
kernel module and `gc573d`: `userspace/Makefile` compiles those files without
the kernel-only ones (`gc573_pci.c`, `gc573_capture.c`, `gc573_audio.c`) and
links them with the daemon in `userspace/daemon/`. The register sequences are
the same in both drivers; the hardware observations in the root document were
made with the kernel module.

## Differences from the kernel module

- **Hardware access.** The kernel module is a PCI driver. `gc573d` opens the
  card through `vfio-pci` (see [Hardware access through VFIO](#hardware-access-through-vfio)).
  DMA addresses are IOVAs mapped through VFIO instead of addresses from the
  kernel DMA API; descriptor layout, guard regions and alignment are the same.
- **READ START timing.** The kernel module issues each I2C READ START and its
  first status sample with local interrupts disabled (root
  [docs/protocol.md](../../docs/protocol.md#first-read-status-sample-0453)).
  A userspace process cannot disable interrupts: `gc573d` instead raises the
  calling thread to `SCHED_FIFO` (bounded by `RLIMIT_RTPRIO`; the service
  sets `LimitRTPRIO=20`) for those two accesses and measures the gap between
  them. `start_read_max_us` reports the largest gap and `start_read_late`
  counts gaps over 100 µs, where a short transaction may have completed
  unobserved. Whether this is enough on the card is not yet known. The rest of
  the transaction handling (arming completion from the early sample,
  rejecting a stale DONE, failure handling) is the shared code.
- **PCIe bandwidth.** The kernel module asks the kernel's
  `pcie_bandwidth_available` helper whether the upstream link allows native
  2560×1440 capture. `gc573d` computes the same value itself from
  `current_link_speed`/`current_link_width` of each upstream port in sysfs
  (the narrowest link, including line encoding), at registration and again
  before enabling DMA.
- **Media interfaces.** Video and audio are the PipeWire nodes described
  below, not a V4L2 device and an ALSA card. The audio DMA periods feed a
  ring that the `gc573_audio` node reads.
- **Lighting and modes.** The kernel module exposes lighting as private V4L2
  controls and selects modes by reloading with module parameters. `gc573d`
  takes the same three lighting values (`rgb MODE COLOR BRIGHTNESS`: mode 0
  rainbow, 1 solid, 2 off, a 0xRRGGBB color, brightness 0–100) and mode
  changes through its [control socket](#control-socket), also during streaming.
- **Startup.** The module's checked startup is driven by `tools/start-capture.py`
  and module parameters; in `gc573d` the same sequence runs inside the daemon
  (see [Checked startup and checkpoint](#checked-startup-and-checkpoint)).
- **Status.** The status text keeps the module's key names and formats, with
  `daemon_*` and `pw_*` lines before and a few `gc573d` keys after (see
  [Control socket](#control-socket)).

## Hardware access through VFIO

`gc573d` uses the kernel's in-tree `vfio-pci` driver with the VFIO
group/container API and a type1 IOMMU (`userspace/daemon/vfio.c`):

- The card must be bound to vfio-pci. `gc573d.service` runs
  `/usr/local/lib/gc573/vfio-bind USER` as root before the daemon starts
  (`userspace/tools/vfio-bind.sh`): it refuses a card bound to any other driver, checks
  that every other device of the IOMMU group is unbound or on vfio-pci,
  pcieport or pci-stub, sets `driver_override`, binds the card and gives
  `/dev/vfio/GROUP` to the desktop user (mode 0600). `vfio-bind --release`
  undoes the binding for `./uninstall.sh`.
- On open the daemon checks the vendor, device and subsystem IDs in the
  configuration space, **refuses a device whose bus mastering is already
  enabled** (it may be doing DMA), enables memory decoding and maps BAR0
  (`0x80000` bytes, or the sparse areas VFIO allows, with pread/pwrite for the
  rest). Bus mastering is set and cleared by the engine, as the kernel module did.
- Interrupt vector 0 is routed to an eventfd: MSI-X when VFIO offers it, else
  MSI. An interrupt thread waits on it. Which one the card offers is not yet known.
- DMA memory is anonymous, pinned memory mapped with `VFIO_IOMMU_MAP_DMA`.
  IOVAs come from the IOMMU's reported usable ranges, are kept below 4 GiB,
  contiguous per allocation and aligned to the allocation size rounded up to a
  power of two, as the kernel DMA API aligned them. The engine pins about
  46 MiB; the type1 IOMMU counts this against `RLIMIT_MEMLOCK`, which the
  service sets to `infinity`. Unmapping failures keep the range reserved.
- vfio-pci may reset the function when the device is opened and when it is
  closed. The test PC reports only a secondary bus reset for the card. The
  daemon keeps the device open for its whole run, including mode switches, so
  this can happen only at service start and stop. Its effect on the card is
  not yet known.

`gc573d --check` reports the card, its IOMMU group and group members, the
vfio-pci binding, access to `/dev/vfio/vfio` and `/dev/vfio/GROUP`, and the
memlock limit, without opening the device.

## Checked startup and checkpoint

`userspace/daemon/startup.c` brings the card to the requested mode one checked step at
a time. Each step loads the card with one set of options (the former module
parameters, now internal), reads the complete key=value status text, checks
expected values and unloads again, unless the step leaves the capture device
loaded. The cold sequence is: receiver identification, receiver table
initialization, receiver calibration, splitter startup, splitter preparation,
splitter TX finish, then (phase 6) the capture device and RGB are loaded and
the HDMI worker continues the remaining, signal-dependent phases in the
background: receiver power, receiver input, source power, splitter input and
EDID, link lock, TX1 activation and output, receiver lock and output, and
supported FPGA input. The worker polls every 500 ms while it waits;
successful phases advance once, and writes that fail stop the worker. Waits
only read status and never replay GPIO, reset or calibration writes.

Startup first reads the board state. A cold card (GPIO `0x0001f850`) gets the
full sequence; a card whose FPGA already reports a supported 720p/1080p input
takes the short path to the capture load. A checkpoint
`startup-BDF.json` (in `/run/gc573` for the service, `~/.local/state/gc573`
when started by hand) records the next phase, whether a hardware-writing
phase is in progress, the PCI address and the Linux boot ID. A partly
initialized card without a checkpoint, an interrupted writing phase, or an
invalid checkpoint is refused rather than reset; a checkpoint from an earlier
boot is discarded. Mode switches between capture, scaled and passthrough use
the same checked steps, including the splitter relock when leaving a high
TMDS ratio.

Single diagnostic steps are available as `gc573d --probe NAME`
(see [testing.md](testing.md#diagnostic-probes)).

## PipeWire nodes

`userspace/daemon/pw.c` publishes two streams on the desktop user's PipeWire:

- `gc573_video`: Video/Source, media role Camera, description
  "AVerMedia GC573". Formats BGR (the engine's own layout, copied as is),
  BGRx and BGRA; sizes 1920×1080 and 1280×720, plus 2560×1440 in the scaled
  profiles when the PCIe link allows it; rates up to the source's limit for
  each size.
- `gc573_audio`: Audio/Source, description "AVerMedia GC573 HDMI Audio",
  S16LE, 48 kHz, stereo, fed from the 10 ms (480-frame) DMA periods through a
  ring with rate matching against the graph clock.

A missing or restarting PipeWire is not an error; the connection is retried
in the background. When the card is reloaded (for a mode switch), the engine is
detached from the nodes first and open streams carry over to the new engine.
`gc573d` creates no V4L2 or ALSA device; applications that only read V4L2
do not see the card.

## Control socket

A Unix stream socket, mode 0600: `/run/gc573/control.sock` for the service,
`$XDG_RUNTIME_DIR/gc573/control.sock` for a daemon started by hand. A client
sends one line and reads the reply until EOF:

| Request | Reply |
| --- | --- |
| `status` | key=value lines |
| `version` | `ok 0.48.0` |
| `rgb MODE COLOR BRIGHTNESS` | MODE 0–2, COLOR decimal or `0x` hex up to `0xffffff`, BRIGHTNESS 0–100; `ok` or `error: reason` |
| `mode NAME` | `capture`, `scaled`, `passthrough` or `experimental-144hz`; replies after the checked startup ran: `ok`, `ok waiting: reason` or `error: reason` |

Each client is answered on its own thread, so `status` keeps answering during
a mode switch (`daemon_busy=1` while startup holds the card). The daemon saves
accepted RGB settings in `~/.config/gc573-control/settings.json` and an
accepted mode in `~/.config/gc573-control/mode`, and applies both at its next
start. `gc573d status|version|rgb|mode` and `userspace/app/gc573_client.py` are clients
of this socket; they try the service socket first.

The status text starts with `daemon_version`, `daemon_mode`, `daemon_state`
(`starting`, `ready`, `waiting`, `stopped` or `test-pattern`),
`daemon_result`, `daemon_last_error`, the `pw_*` lines and `daemon_busy`.
When a card is loaded the lines the kernel module writes to its status file
follow with the same names, order and formats (for compatibility,
`video_capture` still reads `v4l2-rgb24` for a capture load), then
`driver=gc573d`, `version`, `start_read_max_us` and `start_read_late`.
