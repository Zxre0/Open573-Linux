# GC573 Native — Linux driver and RGB control app

**AI-Slop development with Opus 5.5 & GPT-6 Astra (275 million tokens used so far)**, with hardware testing on the project owner's
AVerMedia Live Gamer 4K GC573. This is an original native Linux driver and GTK4
control app, developed through hardware testing and research of AVerMedia's
official driver protocol. It does not install or link a community driver or
require a proprietary runtime binary.

**Version: 0.48.0 · Status: experimental · License: GPL-2.0-only**

The driver is a userspace program, `gc573d`. It reaches the card through the
kernel's own `vfio-pci` driver and publishes video and HDMI audio as PipeWire
sources. There is no kernel module to build, sign or rebuild after a kernel
update, so it also works with Secure Boot and kernel lockdown. It provides RGB
lighting controls and live incoming resolution/frame-rate information.
This project is not affiliated with or endorsed by AVerMedia or OpenAI.

> **Status of 0.48.0: first hardware run done, little else.** Versions up to
> 0.47.0 were an out-of-tree kernel module (`gc573_native`, V4L2 + ALSA).
> 0.48.0 moves the same register sequences into userspace. On 2026-12-02 it
> ran on the owner's card: the service started, a 1080p59.94 input was
> detected in `capture` mode, and after `gc573d mode scaled` GStreamer
> captured 120 frames at 2560×1440 from a 1440p59.94 source and `pw-record`
> recorded HDMI audio. Not yet checked with `gc573d`: 120 Hz sources, long
> runs, OBS, service restarts and the passthrough modes. The other hardware
> results in this README and in [docs/](docs/testing.md) were measured with
> the kernel module. Open risks are listed under
> [Known risks](#known-risks-of-the-userspace-driver) and in [TODO](TODO.md).

**Contents:** [Tested systems](#tested-systems) ·
[What works](#what-works) · [Requirements](#requirements) · [Install](#install) ·
[Using the card](#using-the-card) · [Capture modes](#capture-modes) ·
[Manual install](#manual-install) · [Troubleshooting](#troubleshooting) ·
[Uninstall](#uninstall) · [Development](#development)

## Tested systems

| Distro | Kernel | Result |
| --- | --- | --- |
| CachyOS (x86_64) | `7.2.6-1-cachyos` | Kernel-module driver (≤0.47): capture, OBS, ALSA and RGB tested on hardware |
| Fedora 44 (x86_64) | `7.2.11-200.fc44.x86_64` | Kernel-module driver (≤0.47): worked with the manual install |
| CachyOS (x86_64) | `7.3.7-2-cachyos-eac` | `gc573d` 0.48.0: first hardware run (1440p59.94 capture and audio in `scaled` mode); see the status note above |
| Ubuntu 24.04 | CI | Builds `gc573d` and runs the hardware-independent tests in GitHub Actions |

Other distributions and board revisions still need testing. Exact test
package versions are in [docs/testing.md](docs/testing.md).

## What works

All hardware results below were measured with the previous kernel-module
driver (0.42–0.47). `gc573d` drives the card with the same register sequences,
but has not repeated these tests yet.

| Feature | Status (kernel-module driver) |
| --- | --- |
| 1080p60 capture | Hardware verified in OBS (RGB 8-bit input → BGR24) |
| 720p and lower-rate 1080p | Implemented; more source modes need testing |
| Native 1440p120 capture | Experimental; needs PCIe Gen2 ×4 ([details](docs/modes.md#native-1440p120-capture)) |
| 1440p120 HDMI OUT + 1080p60 capture | Verified on a PS5 ([details](docs/modes.md#1440p-passthrough-with-1080p-capture)) |
| High-rate HDMI OUT (up to 1440p144 / 4K60) | Experimental; disables capture ([details](docs/modes.md#high-rate-hdmi-passthrough)) |
| HDMI audio | Stereo 48 kHz recorded in OBS; channel order and A/V sync not yet verified |
| RGB lighting | Rainbow, solid, off and brightness; works during capture |
| HDMI passthrough | 1080p60 and 1440p120 confirmed; latency reported as very good but not measured |
| Startup without a source | Video/audio sources and RGB come up first; HDMI setup finishes when a source appears |
| 4K / 1440p144 capture, HDR, suspend/resume, multichannel audio | **Not supported** |

The card's [official specifications](https://www.avermedia.com/product-detail/GC573)
(1080p240, 1440p144, 4K60 HDR) describe the hardware, not this driver.
The driver targets PCI `1461:0054`, subsystem `1461:5730`, FPGA `20201015`, board
`57300102`, and rejects unknown revisions. HDCP-protected content is not supported.

### What changed in 0.48.0

- **Video and audio are PipeWire nodes, not V4L2/ALSA devices.** There is no
  `/dev/video*` device and no ALSA card any more. Applications that read
  PipeWire cameras work (OBS's **Video Capture Device (PipeWire)** source
  through the camera portal, GStreamer `pipewiresrc`, browsers through the
  portal). **Applications that only speak V4L2 are not supported.**
- No kernel headers, DKMS or module signing. Nothing to rebuild after a
  kernel update.
- An IOMMU is now required (see [Requirements](#requirements)).
- Modes are switched through the running driver (`gc573d mode`, GC573
  Control or `tools/set-mode.py`) without sudo and without reloading anything.

### Known risks of the userspace driver

None of these has been checked on the card yet:

- **Reset on open/close.** On the test PC the card's only kernel reset method
  is a secondary bus reset (`reset_method` reads `bus`), and vfio-pci normally
  tries a reset when the device is opened and again when it is closed. Each
  start or stop of `gc573d.service` may therefore reset the card (HDMI
  passthrough may blip; whether FPGA/receiver state survives is unknown).
  Mode switches keep the device open and do not do this. Startup reads the
  real board state each time: a cold card gets the full checked start, an
  initialized card takes the short path, and anything in between is refused
  with an error rather than replaying hardware writes.
- **Interrupts.** The daemon asks for MSI-X and falls back to MSI; which one
  the card offers through VFIO is unknown.
- **I2C read timing.** The kernel module issued each I2C read START and its
  first status sample with interrupts disabled. A userspace process cannot do
  that; `gc573d` raises the thread to real-time priority and counts samples
  that came late (`start_read_max_us`, `start_read_late` in `gc573d status`).
- **Audio latency.** Audio uses two 10 ms DMA buffers, so the interrupt
  thread must be scheduled promptly.
- **OBS** has not been tested with `gc573d`. Its PipeWire camera source
  accepts BGRx/BGRA, which the driver offers; this was checked by reading the
  OBS source only.
- In testing with the test pattern, a GStreamer `pipewiresrc` consumer stalled
  after a mid-stream size change, while a plain PipeWire consumer did not.
  GStreamer `pipewiresink` hung on shutdown, which is why GC573 Preview plays
  audio through `pulsesink`.

## Requirements

- Exactly one GC573, sudo access and systemd.
- **An enabled IOMMU**: Intel VT-d or AMD-Vi (AMD IOMMU) switched on in the
  firmware setup. On Intel, boot with `intel_iommu=on` where the distribution
  does not enable it by default. Without it the card has no IOMMU group and
  vfio-pci cannot be used.
- Every other device in the card's IOMMU group must be unbound, bound to
  vfio-pci, or a PCI bridge on `pcieport`. If a different device shares the
  group, move the card to another slot.
- PipeWire (the session that receives video and audio).

`gc573d --check` reports all of this without touching the hardware (see
[Troubleshooting](#troubleshooting)).

## Install

Clone the repository into a stable folder owned by your normal desktop account,
then run the installer **without sudo** (it asks for sudo when needed):

```sh
git clone https://github.com/Zxre0/Open573-Linux.git gc573-native
cd gc573-native
./install.sh
```

The installer:

- installs build tools, the PipeWire development files, GTK/GStreamer and OBS
  (pacman on Arch/CachyOS, apt on Debian/Ubuntu, dnf on Fedora);
- builds `gc573d` as you and installs **GC573 Control** and **GC573 Preview**
  in your app menu;
- removes an older kernel-module installation (`tools/retire-legacy.sh`; if
  the old `gc573_native` module is still in use it asks you to reboot);
- copies the daemon to `/usr/local/bin/gc573d` and the bind helper to
  `/usr/local/lib/gc573/vfio-bind` (root-owned copies, never links into your
  checkout), and enables and starts the system service `gc573d.service`;
- runs `gc573d --check` the way the service runs it.

`gc573d.service` starts at boot. A root-only pre-start step binds the card to
vfio-pci and gives its `/dev/vfio/N` group node to your account; the daemon
itself runs as **your user, not root** (it refuses to run as root), because it
publishes to your PipeWire session. RGB and HDMI passthrough work before you
log in; video and audio appear in PipeWire once your session is running.

The installer's Fedora (dnf) and Debian/Ubuntu (apt) package lists have not
been run on a fresh system for 0.48.0; please report the result.
If you already installed the dependencies yourself, or use another distro, run
`./install.sh --skip-deps`. **After updating or editing the source, rerun
`./install.sh --skip-deps`**; otherwise the service keeps running the old copy.
Check it with `systemctl status gc573d.service --no-pager` or `gc573d status`.

## Using the card

Send **RGB 8-bit, SDR** video with HDCP off and **48 kHz stereo PCM** audio to
**HDMI IN**: up to 1440p120 in the default `scaled` mode, 1080p60 in `capture`
mode. Connect your display to **HDMI OUT**
before the driver starts if you want passthrough.

The driver publishes two PipeWire nodes:

| Node name | Class | Description | Formats |
| --- | --- | --- | --- |
| `gc573_video` | Video/Source (camera role) | AVerMedia GC573 | BGR, BGRx, BGRA; 1280×720, 1920×1080, and 2560×1440 where the mode and PCIe link allow |
| `gc573_audio` | Audio/Source | AVerMedia GC573 HDMI Audio | S16LE, 48 kHz, stereo |

The video node has one negotiated size and format at a time; a second
application reading it uses the format the first one chose.

### GC573 Control

Open **GC573 Control** from the app menu to set Rainbow, Solid or Off lighting
and brightness, switch the capture mode, and see the incoming resolution,
frame rate and signal state. The driver saves the lighting in
`~/.config/gc573-control/settings.json` and restores it at the next start.
No sudo needed.

### OBS

Not yet tested with `gc573d` (see [Known risks](#known-risks-of-the-userspace-driver)).

1. Add **Video Capture Device (PipeWire)** and pick **AVerMedia GC573**
   (OBS asks through the camera portal).
2. Select **1920×1080** at **60 fps**.
3. For sound, add an **Audio Input Capture** and pick
   **AVerMedia GC573 HDMI Audio**. Set OBS audio to 48 kHz stereo too.

### GStreamer

```sh
gst-launch-1.0 pipewiresrc target-object=gc573_video ! videoconvert ! autovideosink
```

### GC573 Preview (Discord, no OBS)

**GC573 Preview** shows the capture in a normal window with console audio,
Pause/Resume, volume and fullscreen (F11). Video comes from `gc573_video`
through `pipewiresrc`; audio from `gc573_audio` through `pulsesrc`/`pulsesink`
(PipeWire's PulseAudio server). In Discord, choose **Share Your Screen** and
pick the preview window. Discord calls themselves have not been tested. For
the lowest latency, play on HDMI OUT.

While the preview window is open, your Discord status shows the project's
Discord application with **AVerMedia GC573 running on Linux**, your
distribution (for example *Fedora Linux 45*) and an elapsed-time counter. It is cleared when the
preview closes. Other people also see an **Open573-Linux on GitHub** button
linking to this repository. This uses the Discord desktop app's local connection (native,
Flatpak or Snap), with no login or extra packages. If Discord isn't running,
the preview works as usual and connects once Discord starts. To hide it,
turn off **Share your detected activities with others** in Discord's
Activity Privacy settings.

### Command line

The same binary talks to the running driver over its control socket
(`/run/gc573/control.sock` for the service):

```sh
gc573d status                    # key=value status lines
gc573d version
gc573d rgb 1 0x00ff00 80         # MODE 0 rainbow, 1 solid, 2 off; COLOR; BRIGHTNESS 0-100
gc573d mode scaled               # capture | scaled | passthrough | experimental-144hz
```

`gc573d status` prints `daemon_*` lines (version, mode, state, result, last
error), `pw_*` lines (PipeWire connection and stream state), `daemon_busy`,
and then, once the card is loaded, every key the kernel module's status file
had, with the same names and formats, followed by `driver=gc573d`, `version`,
`start_read_max_us` and `start_read_late`.

## Capture modes

Switch modes in GC573 Control, with `gc573d mode NAME`, or with
`python3 tools/set-mode.py NAME`, which also follows HDMI setup afterwards.
No sudo is needed and capture apps can stay open. The driver saves an accepted
mode in `~/.config/gc573-control/mode` and starts in it next time; with nothing
saved it starts in `scaled`.

| Mode | What it does |
| --- | --- |
| `scaled` (default) | Passthrough at source timing (up to 1440p120); capture at 1080p/720p, or native 1440p120 on Gen2 ×4 |
| `capture` | 1080p60 source, capture + passthrough; 2560×1440 is not offered |
| `passthrough` | High-rate HDMI OUT only (up to 1440p144 / 4K60); **no capture or audio** |
| `experimental-144hz` | Input-only 1440p144 profile, capture capped at 60 fps; needs a cold card |

These modes are experimental. PS5 settings, limitations and test results are in
[docs/modes.md](docs/modes.md).

## Manual install

Use this on other distributions, or if you prefer individual steps. Build on
the machine that has the card (not in a container).

### 1. Dependencies

`gc573d` needs a C compiler (gcc or clang), make, pkg-config and the
libpipewire-0.3 development files. GC573 Preview also needs GTK 4, PyGObject
and GStreamer with the `pipewiresrc`, `pulsesrc` and `pulsesink` elements.

```sh
# Arch / CachyOS
sudo pacman -S --needed base-devel git libpipewire python python-gobject gtk4 \
  gstreamer gst-plugins-base gst-plugins-good gst-plugin-pipewire kmod sudo obs-studio

# Debian / Ubuntu / Mint
sudo apt-get update
sudo apt-get install build-essential pkg-config git libpipewire-0.3-dev python3 python3-gi \
  gir1.2-gtk-4.0 gir1.2-gstreamer-1.0 gir1.2-gst-plugins-base-1.0 \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-pulseaudio \
  gstreamer1.0-pipewire kmod sudo obs-studio

# Fedora
sudo dnf install gcc make pkgconf-pkg-config git pipewire-devel python3 python3-gobject gtk4 \
  gstreamer1 gstreamer1-plugins-base gstreamer1-plugins-good pipewire-gstreamer \
  kmod sudo obs-studio
```

These are the lists `./install.sh` uses. No kernel headers are needed.

### 2. Build, check and install

```sh
git clone https://github.com/Zxre0/Open573-Linux.git gc573-native
cd gc573-native
make                              # builds .build/gc573d; no sudo
.build/gc573d --check             # IOMMU, vfio binding, permissions, memlock limit
sudo tools/install-system.sh      # installs and enables gc573d.service for your account
sudo systemctl start gc573d.service
./tools/install-app.sh            # GC573 Control and GC573 Preview launchers
```

`tools/install-system.sh` copies the daemon and `tools/vfio-bind.sh` to
root-owned locations and fills in `packaging/gc573d.service.in` for the
account that ran sudo. It never runs files from your checkout, so **rerun it
after updating the source**. (`./install.sh --skip-deps` does all of step 2.)

Before the service has run once, `--check` reports that the card is not bound
to vfio-pci and that `/dev/vfio/N` is missing; the service's pre-start step
fixes both. A memlock-limit problem only matters when you start `gc573d` by
hand: the service sets `LimitMEMLOCK=infinity` (VFIO counts the 64 MiB of
pinned DMA memory against it) and `LimitRTPRIO=20`.

### Running by hand

Stop the service first (`sudo systemctl stop gc573d.service`); only one
process can hold the card. Run as your desktop user with a raised memlock
limit, for example through `systemd-run` as `tools/probe.sh` does.
`gc573d --mode MODE` starts in a mode without saving it, and `--bdf ADDRESS`
selects the card. A daemon started by hand serves its control socket at
`$XDG_RUNTIME_DIR/gc573/control.sock` and keeps its startup checkpoint in
`~/.local/state/gc573`.

## Troubleshooting

Start with the readiness check and the service log:

```sh
gc573d --check
systemctl status gc573d.service --no-pager
journalctl -u gc573d.service -b --no-pager
gc573d status
```

`--check` prints one `ok:` or `problem:` line per item and never opens the
device. Example on a system where the service has not run yet:

```text
ok: found the AVerMedia GC573 at 0000:05:00.0
problem: 0000:05:00.0 is not bound to vfio-pci; run ./install.sh to bind it to vfio-pci
ok: 0000:05:00.0 is in IOMMU group 16
ok: 0000:04:00.0 shares IOMMU group 16 and is bound to pcieport, which VFIO accepts
ok: this user can read and write /dev/vfio/vfio
problem: /dev/vfio/16 does not exist; it appears once the card is bound to vfio-pci; run ./install.sh
```

- **No IOMMU group:** enable VT-d / AMD-Vi in the firmware setup; on Intel add
  `intel_iommu=on` to the kernel command line.
- **Another device in the IOMMU group:** the pre-start step refuses to bind
  while a device other than a bridge on `pcieport` shares the group with a
  driver VFIO does not accept. Move the card to another slot.
- **Bound to `gc573_native`:** the old kernel module is still loaded. Rerun
  `./install.sh` or reboot.
- **Service starts but `daemon_state=stopped`:** `daemon_last_error` and the
  journal say which startup step failed. A partly initialized card is refused
  rather than reset blindly; a reboot gives a cold card.
- **`daemon_state=waiting`:** startup is waiting for an HDMI signal and
  retries by itself. Use a supported 1080p60 RGB8 SDR source with HDCP off,
  and check `hdmi_ready`, `hdmi_waiting`, `hdmi_error` and `input_present`.
- **No video/audio in applications:** check `pw_connected=1` in
  `gc573d status` and that the nodes are listed by `pw-cli ls Node`. Before
  login PipeWire is not running; the driver keeps retrying.
- **No audio:** set the source to 48 kHz stereo PCM over HDMI and check its
  volume. Compressed and multichannel audio aren't supported.

Diagnostics (read-only):

```sh
python3 app/gc573_control.py --status   # status as JSON
python3 tools/collect.py                # PCI facts, IOMMU, daemon status and --check
```

When reporting a problem, include `uname -r`, `/etc/os-release`, the
`tools/collect.py` output and the journal.

## Uninstall

Close OBS, GC573 Preview and GC573 Control, then from the same checkout and account:

```sh
./uninstall.sh                  # or --keep-settings to keep lighting and mode preferences
```

This stops and removes `gc573d.service`, releases the card from vfio-pci,
removes `/usr/local/bin/gc573d` and `/usr/local/lib/gc573`, app launchers,
saved settings and generated build files, and any leftovers of a kernel-module
installation. It keeps shared packages (OBS, GTK, PipeWire), OBS configuration,
recordings and the source checkout. Card registers are not reset.

## Development

```sh
make                          # .build/gc573d
./tools/test.sh               # protocol, daemon and Python tests; about a minute
.build/gc573d --test-pattern  # colour bars and a 440 Hz tone on the same PipeWire nodes; no card needed
tools/probe.sh identity       # one diagnostic step on the card (stops the service around it)
```

The test pattern lets you try applications and the apps without the card.
See [test evidence, probes and version history](docs/testing.md),
[capture modes](docs/modes.md), [protocol and daemon notes](docs/protocol.md),
[contributing](CONTRIBUTING.md) and [TODO](TODO.md).

Source layout: `driver/` holds the portable register-protocol code (no kernel
code); `daemon/` holds VFIO access (`vfio.c`), the capture/audio/LED engine
(`engine.c`), card loading and the HDMI worker (`card.c`), status text
(`status.c`), the checked startup sequence (`startup.c`), the PipeWire nodes
(`pw.c`), the test pattern (`testsrc.c`), the control socket (`control.c`)
and the command line (`main.c`). `app/` holds GC573 Control, GC573 Preview
and the shared socket client.

## Credits and license

The native driver, control app, tests and installation tooling were developed
with **AI assistance from GPT-6 Astra**, with iterative hardware testing on the
owner's GC573. (This is AI slop it works well in my experience)
AVerMedia's official driver packages were used to research the hardware protocol;
their binaries are not distributed with this source.

Licensed under [GPL-2.0-only](LICENSE). Private recordings, proprietary research
inputs, local logs, editor backups and generated build products are excluded
from Git and source exports.
