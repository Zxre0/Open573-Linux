# gc573d capture modes

This page describes how the optional userspace driver `gc573d` selects and
switches modes and how its PipeWire nodes behave in each. Commands are run
from the repository root. What each mode does on the card, PS5 settings,
limitations and the hardware results (all measured with the kernel module)
are in the root [docs/modes.md](../../docs/modes.md); `gc573d` uses the same
register sequences. What has been checked with `gc573d` itself is in
[testing.md](testing.md#status).

## Mode selection

Modes are switched through the running driver, without sudo: in GC573
Control, with `gc573d mode NAME`, or with
`python3 userspace/tools/set-mode.py NAME` (which also follows HDMI setup for
up to 30 seconds afterwards; `--no-wait` returns at once). NAME is `capture`,
`scaled`, `passthrough` or `experimental-144hz`.

| Mode | What it does | Root documentation |
| --- | --- | --- |
| `scaled` (default) | Passthrough at source timing (up to 1440p120); capture at 1080p/720p, or native 1440p120 on Gen2 ×4 | [1440p passthrough with 1080p capture](../../docs/modes.md#1440p-passthrough-with-1080p-capture), [native 1440p120 capture](../../docs/modes.md#native-1440p120-capture) |
| `capture` | 1080p60 source, capture + passthrough; 2560×1440 is not offered | [README](../../README.md#capture-modes) |
| `passthrough` | High-rate HDMI OUT only (up to 1440p144 / 4K60); **no capture or audio** | [high-rate HDMI passthrough](../../docs/modes.md#high-rate-hdmi-passthrough) |
| `experimental-144hz` | Input-only 1440p144 profile, capture capped at 60 fps; needs a cold card | [opt-in 1440p144 input](../../docs/modes.md#opt-in-input-only-1440p144-with-capture-capped-at-60-fps) |

The driver saves an accepted mode in `~/.config/gc573-control/mode` and starts
in it next time. With nothing saved (or an unknown saved value) it starts in
`scaled`; the kernel module's boot service starts in `capture`. A daemon
started by hand with `gc573d --mode MODE` uses that mode without saving it.

Unlike the kernel module, where a mode change reloads the module and capture
applications must be closed first, applications may keep the PipeWire nodes
open while the mode changes: the engine is detached from the nodes during the
switch and the video node then offers the sizes the new mode allows. Switching
from an already loaded capture profile to `scaled` waits until HDMI is up and
then loads the scaled profile once. With `scaled` saved, a cold card is
loaded once, directly in scaled mode: the checked startup runs to phase 6,
then the HDMI worker finishes setup in the background whenever the source
turns on.

A 120 Hz source has been tested with `gc573d` by the owner; the `passthrough`
and `experimental-144hz` paths have not been run with it yet.

## GC573 Preview and other PipeWire consumers

Open **GC573 Preview** from your application menu (or run
`python3 userspace/app/gc573_preview.py`; add `--mute` to start without local
sound). It displays the `gc573_video` PipeWire node in a normal window
(through `pipewiresrc`) and plays the `gc573_audio` node through your
desktop's default output (through `pulsesrc`/`pulsesink`). The video node has
one negotiated format at a time: if another application such as OBS is
already reading it, the preview uses the size and rate that application chose.
The preview offers Pause/Resume, sound/volume controls, fullscreen (F11;
Escape to leave), and automatic recovery when a supported input returns. It
keeps only the newest video frame to avoid a growing preview delay. This is a
capture preview; play on HDMI OUT for the lowest latency.

For an existing installation, install the additional dependencies and launchers:

```sh
# Arch / CachyOS
sudo pacman -S --needed gstreamer gst-plugins-base gst-plugins-good gst-plugin-pipewire
# Debian / Ubuntu alternative:
# sudo apt-get install gir1.2-gstreamer-1.0 gir1.2-gst-plugins-base-1.0 \
#   gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-pulseaudio \
#   gstreamer1.0-pipewire
./userspace/tools/install-app.sh
python3 userspace/tools/set-mode.py scaled  # if passthrough-only mode was enabled
~/.local/bin/gc573-preview
```

`./install.sh --userspace` includes these dependencies.

In your Discord call, choose **Share Your Screen** and select the **GC573 Preview**
window in the system picker. Enable sound/select the preview's audio stream if
your client offers that option. The app never joins calls or starts a broadcast.
Remote audio support depends on the Discord client and Linux audio/portal setup;
local playback does not prove that viewers hear it. See
[Discord's screen-sharing guide](https://support.discord.com/hc/en-us/articles/360040816151-Go-Live-and-Screen-Share).
An actual Discord call has not been tested by this project.

The preview works in **capture** and **scaled** modes with HDCP disabled. It
shows HDMI input resolution/rate separately from preview resolution and its
capture frame-rate limit. Passthrough-only mode does not provide host capture.

Other consumers: OBS's **Video Capture Device (PipeWire)** source (untested
with `gc573d`), GStreamer `pipewiresrc target-object=gc573_video`, and
browsers through the camera portal. Applications that only read V4L2 devices
do not see the card with `gc573d`.

## Native 1440p120 capture

In the `scaled` mode on a PCIe Gen2 ×4 link, `gc573_video` offers
**2560×1440 at up to 120 fps** (BGR, BGRx or BGRA). Selecting 2560×1440
bypasses the FPGA scaler; selecting 1080p or 720p uses it. HDMI OUT keeps the
source timing in either case. The `capture` mode does not offer 2560×1440.

```sh
python3 userspace/tools/set-mode.py scaled
```

In OBS, choose the **Video Capture Device (PipeWire)** source for the GC573,
**2560×1440** and **120 fps** (untested with `gc573d`). Requests between 60
and 120 fps fall back to 60 fps. GC573 Preview selects native 1440p120
automatically when the input and PCIe connection support it; to keep the
lighter 1080p60 preview, use `gc573-preview --limit-1080p`.

The source must actually output 1440p120 RGB8 SDR with HDCP disabled; a 60 Hz
source produces 60 captured frames per second. With `gc573d`, 2560×1440 has
been captured only from a 1440p59.94 source (120 frames through GStreamer).
The 120 Hz results and their history are in the root
[docs/modes.md](../../docs/modes.md#native-1440p120-capture).

## Opt-in input-only 1440p144 (`experimental-144hz`)

This mode exists only in `gc573d`; the kernel module offers the same profile
only as a temporary test option (`tools/start-capture.py --experimental-144hz`),
not as a saved mode. What the profile does is described in the root
[docs/modes.md](../../docs/modes.md#opt-in-input-only-1440p144-with-capture-capped-at-60-fps).
In short: input-only, nothing needed on HDMI OUT, capture paced at **at most
60 fps**, status shows `scaled_capture=1` and `capture_experimental_144hz=1`.

```sh
gc573d mode experimental-144hz
```

It needs a cold card: the driver accepts it only when no other capture profile
is loaded and the checked startup can hand off at phase 6. Because the service
starts in the saved mode at boot, a card running another mode refuses this
request (and the refused mode is not saved). On a fresh boot it is accepted
only if the service started in this mode. One way to get there, not yet tried
with `gc573d`: write `experimental-144hz` into `~/.config/gc573-control/mode`
and reboot. A card started past phase 6, or one with a different capture
profile loaded, is refused; interrupted writing phases remain stopped.

`gc573d` saves this mode like the others when it is accepted, so the next
start also uses it; switch back with `gc573d mode capture` (or `scaled`).
**Do this before switching back to the kernel module** (`./install.sh`): its
boot service accepts only `capture`, `scaled` and `passthrough` as the saved
mode and stops with "Unknown GC573 mode preference" otherwise. Deleting
`~/.config/gc573-control/mode` also works.

## Passthrough and latency

Connect the gaming display to the card's **HDMI OUT** before the driver starts
when testing physical passthrough. An OBS or GC573 Preview picture goes
through capture, PCIe, PipeWire, application processing and display
presentation; its delay does not establish HDMI passthrough delay. With
`gc573d`, passthrough has not been checked separately; the kernel-module
results are in the root
[docs/modes.md](../../docs/modes.md#passthrough-and-latency).
