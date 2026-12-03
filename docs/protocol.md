# Implemented protocol

This is an original implementation derived from observations of the target
GC573 and analysis of AVerMedia's official drivers. Proprietary binaries and
private captures are excluded from the source distribution. No community driver
is installed, linked, or used as a source dependency.

Target: PCI `1461:0054`, subsystem `1461:5730`, FPGA ID `20201015`, board ID
`57300102`, BAR0 size `0x80000`. Other revisions are rejected by capture setup.
All addresses below are byte offsets. `driver/` contains the bounded protocol
operations as portable C with no kernel code; the daemon (`daemon/`) and the
fake-I/O test harnesses for receiver/splitter transactions share it.

Up to 0.47.0 this code ran in a kernel module. Since 0.48.0 it runs in the
userspace driver `gc573d`; the register sequences are unchanged. Hardware
observations in this document were made with the kernel module. How the daemon
reaches the card is described in [the daemon sections](#userspace-driver-gc573d)
at the end.

## HDMI path

The board has a separate capture receiver at I²C address `0x48` (identity `54 49 05 68`)
and a splitter control endpoint at `0x2c` (`54 49 63 66`). The splitter's receiver
maps to `0x38` (`54 49 64 66`). Splitter transmitter 1 feeds that capture receiver.
The implemented path is RGB 8-bit, unencrypted 1080p60, with no scaler or color
conversion. Initialization includes GPIO sequencing, reference-clock measurements,
clock-dependent timers, EDID/DDC configuration, calibration and transmitter output.

The block I²C engine lives at `0x180` onward; `0x1a4` is its status. Completion
is armed and observed per transaction rather than accepting stale status. Tests
cover timeout, partial transfer, bank restoration and readback failures. The old
byte-register layout at `0x108` is not this board's active I²C engine.

## External output startup (0.42.0)

TX2 at I²C `0x36` reported a newly connected sink (`reg03=0x17`) while TX1
remained `0x9f`. The official driver's port-indexed activation, measurement,
analog setup and RGB8 output sequence applies to both ports. Our implementation
now accepts ports 1 and 2 explicitly, with the same bounded register allowlists.
TX2 activation sets only its bit in shared control `0x08`; transmitter register
writes target `0x36`. TX1 is neither reset nor reconfigured.

The hardware attempt completed six activation writes followed by 59 output
writes with 38 readback checks. TX2 then reported `0x9f`, with `C1=0x08` after
clearing the output-disable bit. These are electrical/control observations;
the user subsequently confirmed physical HDMI OUT video on 0.42.0. Output
audio and numerical latency remain separate validation steps; the user reports
very good passthrough latency in use.

Before registering capture, a one-shot helper checks the sink and TX2 controls.
It preserves an active output without chip writes, initializes the known cold
state, or completes a previously activated state. Unknown states stop the
passthrough attempt; missing sinks do not prevent capture registration. No worker
polls or reconfigures TX2 during capture, avoiding unsynchronized access to the
I²C engine shared with audio preparation. Output hotplug remains pending.

## Video DMA

The official GC573 Windows driver's descriptor layout and target hardware tests
establish 16-byte descriptors: low/high DMA address, length in DWORDs, control
`0x80008000`. Descriptors cover at most 4096 bytes each. Only addresses the
DMA allocator returned are submitted (in `gc573d`, IOVAs mapped through VFIO;
see below). Each frame bank ends in an untouched guard region checked after
each frame.

Four descriptor slots begin at `0x308`, 12 bytes apart. `0x304` arms an individual
slot. Completion comes from interrupt-status `0x10` bit 1 and slot status
`0x300 & 7`. `0x1000` selects RGB24 and enables video. Input geometry is at
`0x1008/0x100c`; `0x1010` is the frame period in 100 MHz clock ticks. Video reset
uses `0x0c` and completion bit 3. Global `0x08` bit 1 is **audio DMA**.

The engine produces BGR24 with bounded 1920×1080 and 1280×720 geometry;
0.46.0 also exposes 2560×1440 on a suitable PCIe link (see native capture below).
Descriptor count, queue payload and clip dimensions follow the selected mode.
1080p60 is hardware verified; additional modes still need source testing.
Frame intervals report source timing, and the app reads the measured input rate.
Stopping video preserves an active audio engine. The worker waits without DMA
when its expected FPGA input is lost and resumes after that input returns.
The user confirms signal-loss recovery on the current setup; detailed cable,
source-power and mode-change coverage remains pending. Teardown disables both
engines and drains PCI transactions before releasing DMA allocations; failed
draining retains memory instead of risking DMA into freed allocations.

## Audio DMA

The official target driver's audio initializer configures format at `0x200`,
period length in DWORDs at `0x204`, sample count at `0x21c`, and two DMA addresses
at `0x208–0x214`. This driver implements stereo S16_LE, 48 kHz, 480 frames per
period. Each 1920-byte payload has a guard region inside its owned 4096-byte
allocation. Audio uses global enable `0x08` bit 1, interrupt bit 5 and completion
slot `0x14 & 3`. The consumer (then ALSA, now the `gc573_audio` PipeWire node)
reads an independent software ring.

Receiver PCM/rate observations and output enable precede capture. Starting
audio rechecks the source format before enabling its DMA engine. DMA and
ALSA period delivery were verified on hardware with the kernel module,
including simultaneous video.
Initial samples were zero; a subsequent OBS recording contains non-silent
stereo audio. Content synchronization and channel labeling are still unverified.
Period interrupts alone do not establish working sound.

## Lighting

The LED sequencer divider is `0x800`, control `0x804`; fifteen start/end pairs
begin at `0x808`, and program memory begins at `0x2000`. The implementation
creates its own 30-step RGB palette, and supports solid color and off. It does
not redistribute the vendor's factory animation table.

Video reset restores the blinking-red default on the observed FPGA. The driver
reapplies lighting after reset. An empirical read-only keepalive reads LED control
registers every 250 ms; a two-second read gap previously caused red fallback.
The write-only program memory cannot be verified through readback. Control
persistence has been tested; physical color appearance needs direct observation.

The kernel module exposed lighting as private V4L2 controls. `gc573d` takes
the same three values through its control socket: `rgb MODE COLOR BRIGHTNESS`
with mode 0 rainbow, 1 solid, 2 off, a 0xRRGGBB color and brightness 0–100.
They are available during streaming.

## References

Protocol research used the official GC573 Windows package, driver version
2.2802.64.107, and related official AVerMedia CL511 driver objects. These are
research inputs, not runtime dependencies or files for redistribution.

Linux interface references:
- [VFIO](https://www.kernel.org/doc/html/latest/driver-api/vfio.html)
- [PipeWire](https://docs.pipewire.org/)

## Experimental external high-rate path (0.44.0)

External HDMI OUT is splitter TX2 (I2C 0x36); TX1 feeds the capture receiver.
The optional passthrough worker owns I2C while host capture/audio readiness stays
false. It reads at most 512 bytes of display EDID through TX2 DDC in 32-byte chunks,
filters to display-advertised HDMI 2.0 RGB8 SDR timings, and programs 256 bytes of
source-facing volatile splitter EDID SRAM at 0x6c (wire address 0xd8). This is not
EEPROM or firmware programming. HPD is held low and source DDC disabled while
programming. SRAM offsets 0x7f/0xff are omitted; checksum substitution registers
C9/CA are written/read back separately, matching observed hardware behavior.

DDC operations save and restore TX controls. Sink bus errors/timeouts use a
bounded documented abort; upstream I2C failures stop without further writes.
The SCDC API permits only source-version/TMDS configuration writes and selected
status reads. Above 340 MHz, TX2 high-ratio/scrambling controls and downstream
TMDS_CONFIG=3 are configured. TX C0 bits 0x44 did not retain their written values
before handshake on this board; verification checks the writable 0x02 bit and
actual downstream configuration instead. Post-enable scrambler/channel-lock
status is exposed separately from the initial transmitter setup result.

Stable input snapshots precede output reconfiguration. The legacy capture path
keeps its original format/rate limits. Normal mode switches restore the prior
source EDID and clear external SCDC, then reinitialize the splitter once to
reacquire a low-rate source. A failed initialization is not automatically replayed.
The worker is experimental: monitor replacement, arbitrary source format changes,
HDR metadata, deep color, VRR, FRL and simultaneous high-rate capture are not
implemented or validated by this path.

## Capture scaling and combined HDMI mode (0.45.0)

Exact-target official-driver register observations identify Xilinx scaler blocks
at BAR0 `0x40000` (horizontal), `0x60000` (vertical), reset `0x50000`. The IP
configuration is RGB, four pixels/clock, six taps, 64 phases and Q12 coefficients.
The layout and phase format were corroborated with the
[official Xilinx VPSS scaler source](https://github.com/Xilinx/linux-xlnx/blob/master/drivers/media/platform/xilinx/xilinx-vpss-scaler.c).
The implementation and coefficient generator are original; no vendor filter
arrays or proprietary runtime are shipped.

The horizontal geometry registers are +10 output height, +18 input width,
+20 output width, +28 RGB=0, +30 Q16 input/output pixel step. Vertical registers
are +10 input height, +18 input width, +20 output height and +28 Q16 line step.
Coefficients start at +800, with pairs of signed 16-bit values. Horizontal
phase memory starts at +2000: 1024 64-bit words, each containing four 10-bit
lanes (phase:6, input index:3, output enable:1). Unused words are cleared.
Memory and geometry readbacks precede AP_START|AUTO_RESTART. No IRQ is enabled
for either scaler. The capture control's bit7 routes pixels through the scaler;
clip geometry stays at input size, while owned DMA descriptors use output size.

Reset writes 0 then 3 with 5/2 ms settling. Reconfiguration requires capture
bit0 clear. A failed readback prevents DMA activation. Loss/change of input
stops DMA, then rebuilds the output descriptors/scaler only after HDMI readiness
and supported FPGA input geometry return. The output queue size stays fixed.

Earlier low-rate tests did not establish the effect of the vendor's capture
pacing bit5 and `0x103c = 148500000 / fps`. A later native high-rate experiment
confirmed that `0x103c` limits DMA cadence even with bit5 clear: its reset value
2475000 capped delivery at 60 fps despite four queued slots. Changing it to
1237500 immediately produced approximately 119.8 fps from 119.89 Hz input.
Version 0.46.1 programs and verifies this timer before enabling capture. For
native high-rate output the period is the larger of 148500000/120 and the HDMI
period converted from 100 MHz to 148.5 MHz (rounded up). This avoids doubling
60 Hz input through the continuous ring. Lower rates retain the 60 fps hardware
timer and software-paced single-frame requests. Stream start and recovery both
reapply the timer after reset. `capture_timer_period` exposes the live value.
The scaler and external HDMI output run independently.

For RGB dual-TTL, traced receiver bank1 changes select C1 bit1, C0 bit0,
BD[5:4]=1 and C4=0x20; C6 releases the second lane and C5's reset/release sequence
finishes output. The branch is limited to supported progressive RGB8 geometry
and measured clocks. Both TX ports use bounded SCDC transactions above 340 MHz.
The new source EDID is intersected with the monitor's timings and excludes HDR,
VRR, 144 Hz and 4K. This path still needs real 1440p120 validation.

Runtime splitter snapshots and audio preparation serialize through one mutex.
Read-only identification tolerates only explicitly owned video/audio IRQ bits
0x22; I2C IRQ ownership and unknown pending bits remain rejected. Cold GPIO/reset
preflights keep their stricter idle requirements.


## Scaled input packing and negotiation recovery (0.45.1)

BAR0 `0x1088` selects the receiver interface: 0 single SDR, 1 dual SDR,
2 single DDR, 3 dual DDR. The traced dual output also sets `0x1040` bit5.
The combined worker programs and verifies these only with capture/DMA idle.
On the tested 2560×1440 RGB8 input, `0x1008` reports 640 interface clock periods
and `0x100c` reports 1440 lines. Expanding horizontal periods by the selected
packing gives pixels for scaler geometry, clipping and input guards. Real
1920×1080 output frames verify the dual-DDR path; no source-sized DMA buffer is
allocated. Video reset clears packing, so reset saves/restores it and verifies
the result under the shared HDMI/audio control mutex.

Format validation precedes TX reset/analog programming. A rejected RGB/depth/
geometry snapshot with restored bank and completed read enters a format wait;
transport failures and incomplete programming still stop. Link loss during
initial read-only validation is retryable. Capture follows stable source timing
independently of the external monitor's RxSense, while external setup waits for
that monitor. Input geometry/rate changes clear capture readiness and re-run
internal HDMI setup. Physical 60↔120 changes remain to be tested.


### Deferred transmitter link readiness (0.45.2)

A failed final TX register-3 link check is retryable only when the output setup
completed, the bank is verified at zero and the last single-byte read completed.
The continuation remeasures the same transmitter's clock before further output
writes. A >10% rate change or a crossing of the 340 MHz TMDS-ratio threshold
invalidates the pending setup. Otherwise it validates the current format and
finishes the two output-control writes once the link is ready. It does not replay
analog/reset programming merely because a lock bit is late. Source snapshot
changes cancel the pending continuation; I2C errors and incomplete writes still
stop. Both TX1 and TX2 expose their pending state and last link status in the status text.


### First read-status sample (0.45.3)

A live failure at 1440p59.94 stopped the snapshot at RX address 0x38 register
0x55: initial, prepared, final and cleanup status were all 4, completion_armed
was 0, and no FIFO bytes were consumed. A stopped diagnostic also found status
4. The driver could not establish freshness, consistent with missing the busy
interval between START and the first scheduled poll.

The kernel module issued READ START and immediately read status with local IRQs
saved/disabled for those two MMIO operations only. A userspace process cannot
disable interrupts: `gc573d` instead raises the calling thread to `SCHED_FIFO`
(bounded by `RLIMIT_RTPRIO`; the service sets `LimitRTPRIO=20`) for those two
accesses and measures the gap between them. `start_read_max_us` reports the
largest gap and `start_read_late` counts gaps over 100 µs, where a short
transaction may have completed unobserved. Whether this is enough on the card
is not yet known. The generic transaction uses
this early sample to arm completion; the ordinary sleeping poll follows with IRQs
restored. An unchanged stale DONE still times out. Invalid BAR reads, actual
busy timeouts and write errors retain their existing failure handling; no
transaction is retried or accepted merely because a timeout ended with DONE.
Runtime status exposes the last link-read address, register, prepared/start/final
status and completion_armed so future failures need no private memory inspection.


### Native 1440p capture buffers and link gate (0.46.0)

The combined receiver path already supplies dual-pixel DDR 2560×1440 at up to
120 Hz. Native capture now bypasses the scaler at matching input/output size,
using 11,059,200-byte BGR24 frames: 2,700 descriptors of 4,096 bytes each in
169 coherent 64 KiB chunks per bank. Four banks each own one hardware slot and a separate 64 KiB-aligned
descriptor list; the last 16 KiB of each data bank remains a checked guard
region. Native high-rate capture queues all four slots and only rearms each
bank after its completed frame has been copied. IRQ handling tracks sequential
slot completions, including coalesced interrupts, and ignores invalid or
already-completed slots. A slow consumer exhausts the queued requests rather
than allowing DMA to overwrite an unread frame. Lower-rate output keeps its
existing single-transfer pacing.
DMA addresses still come only from the DMA allocator. Legacy receiver initialization
continues to accept only its original 720p/1080p single-TTL modes.

The new output geometry requires at least 16000 Mb/s of upstream PCIe
bandwidth, computed as the kernel's
[pcie_bandwidth_available](https://www.kernel.org/doc/html/next/driver-api/pci/pci.html)
helper does: the narrowest upstream link, including line encoding. `gc573d`
reads `current_link_speed`/`current_link_width` of each upstream port in sysfs.
Capacity is checked at registration and again before enabling DMA. Narrower
connections retain the old output modes. Native frame intervals include 120
and 120000/1001; changing back to 1080p clamps the capture limit to 60.
A missing/smaller input cannot arm a larger output transfer.


### Bounded recovery of a stalled transmitter (0.46.2)

A 60-to-120 Hz transition left TX1 and TX2 at status 0x97 after successful
analog/SCDC configuration. TX1's sink reported TMDS_CONFIG=3, scrambling=1 and
channel lock=0x0f, but FPGA input stayed absent while the worker only waited.
One replay of the existing, validated TX1 setup changed status to 0x9f without
source HPD or EDID changes; receiver and FPGA input then recovered at 119.89 Hz.

Pending output setup now permits one port-local restart after six completed,
same-rate lock observations. Every observation still remeasures the clock and
validates format. Missing sink/source preconditions do not count. A >10% rate
change or a crossing of 340 MHz still abandons the pending setup. An incomplete
programming/readback transaction stops; it is never treated as a late-lock wait.
If the restarted setup also waits, subsequent polls only observe it until a new
source configuration. `combined_link_wait_polls`/`combined_link_restarts` and
`external_link_wait_polls`/`external_link_restarts` expose this state.


### Receiver startup after reboot (0.46.3)

The failed 2026-09-27 boot left GPIO at 0x1f850 and block status at 1, with no
IRQ owner or pending IRQ. Receiver identification rejected this state before any
MMIO write, so startup never reached video/audio registration. Its preflight
now accepts GC573_BLOCK_WRITE_DONE, consistent with the shared block-read and
splitter-startup paths. GPIO ordering/readbacks, IRQ checks and fresh read
completion requirements are unchanged. This is not a generic busy/error retry.


### Runtime display-status read recovery (0.46.4)

A live stop at combined phase 3 showed external_error=-5 while FPGA input and
both transmitter link flags remained locked. The retained SCDC transaction
reported DDC status 0x23, cleanup_error=0 and a completed readback of restored
control 0x28. The former code latched every runtime SCDC error as fatal.

SCDC reads now mark a downstream NACK/timeout retryable only after bounded
DDC abort and successful control restoration. A sink disappearing before any
control write is also retryable for reads. Each call clears that classification
first; failed upstream I2C transfers, incomplete cleanup, and SCDC writes remain
fatal. Only runtime status observations at 0x21/0x40 consume this classification.
They invalidate stale status, record external_scdc_error/failures, and keep the
configured capture path running. The ordinary polling schedule observes the
monitor again; no source HPD, EDID replacement or transmitter reset is repeated.


## Userspace driver (gc573d)

### Hardware access through VFIO

`gc573d` uses the kernel's in-tree `vfio-pci` driver with the VFIO
group/container API and a type1 IOMMU (`daemon/vfio.c`):

- The card must be bound to vfio-pci. `gc573d.service` runs
  `/usr/local/lib/gc573/vfio-bind USER` as root before the daemon starts
  (`tools/vfio-bind.sh`): it refuses a card bound to any other driver, checks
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

### Checked startup and checkpoint

`daemon/startup.c` brings the card to the requested mode one checked step at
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

### PipeWire nodes

`daemon/pw.c` publishes two streams on the desktop user's PipeWire:

- `gc573_video`: Video/Source, media role Camera, description
  "AVerMedia GC573". Formats BGR (the engine's own layout, copied as is),
  BGRx and BGRA; sizes 1920×1080 and 1280×720, plus 2560×1440 when the mode
  and the PCIe link allow it; rates up to the source's limit for each size.
- `gc573_audio`: Audio/Source, description "AVerMedia GC573 HDMI Audio",
  S16LE, 48 kHz, stereo, fed from the 10 ms (480-frame) DMA periods through a
  ring with rate matching against the graph clock.

A missing or restarting PipeWire is not an error; the connection is retried
in the background. When the card is reloaded (for a mode switch), the engine is
detached from the nodes first and open streams carry over to the new engine.
There is no V4L2 or ALSA device.

### Control socket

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
start. `gc573d status|version|rgb|mode` and `app/gc573_client.py` are clients
of this socket; they try the service socket first.

The status text starts with `daemon_version`, `daemon_mode`, `daemon_state`
(`starting`, `ready`, `waiting`, `stopped` or `test-pattern`),
`daemon_result`, `daemon_last_error`, the `pw_*` lines and `daemon_busy`.
When a card is loaded the lines the kernel module wrote to its status file
follow with the same names, order and formats (for compatibility,
`video_capture` still reads `v4l2-rgb24` for a capture load), then
`driver=gc573d`, `version`, `start_read_max_us` and `start_read_late`.
