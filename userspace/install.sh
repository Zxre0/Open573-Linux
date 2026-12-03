#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
case ${1:-} in
    --help|-h)
        echo "Usage: $0 [--skip-deps]   (from the repository root: ./install.sh --userspace [--skip-deps])"
        echo 'Install dependencies, build gc573d, install GC573 Control/Preview and start the gc573d service.'
        echo 'Replaces a kernel-module installation of this project; ./install.sh (no option) switches back.'
        echo 'Run as your normal desktop user. sudo is requested for system changes.'
        exit 0 ;;
    ''|--skip-deps) ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
esac
[[ $# -le 1 ]] || { echo 'Expected at most one option.' >&2; exit 2; }
[[ $EUID -ne 0 ]] || { echo 'Run ./install.sh --userspace as your normal desktop user, without sudo.' >&2; exit 1; }
[[ $(stat -c %u "$project") == "$UID" ]] || { echo 'The checkout must belong to your desktop account.' >&2; exit 1; }
command -v sudo >/dev/null || { echo 'Install sudo and grant your account administrator access first.' >&2; exit 1; }
[[ -d /run/systemd/system ]] || { echo 'Automatic installation requires a running systemd system.' >&2; exit 1; }
trap 'echo "Installation did not finish. Correct the error and rerun ./install.sh --userspace; ./uninstall.sh removes a partial installation." >&2' ERR

# gc573d needs a C compiler, make, pkg-config and libpipewire-0.3 headers;
# GC573 Preview needs GTK 4 and GStreamer with the PipeWire source element.
# No kernel headers or module signing: the card is driven through vfio-pci.
if [[ ${1:-} != --skip-deps ]]; then
    if command -v pacman >/dev/null; then
        sudo pacman -S --needed base-devel git libpipewire python python-gobject gtk4 \
            gstreamer gst-plugins-base gst-plugins-good gst-plugin-pipewire kmod sudo obs-studio
    elif command -v apt-get >/dev/null; then
        sudo apt-get update
        sudo apt-get install build-essential pkg-config git libpipewire-0.3-dev python3 python3-gi \
            gir1.2-gtk-4.0 gir1.2-gstreamer-1.0 gir1.2-gst-plugins-base-1.0 \
            gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-pulseaudio \
            gstreamer1.0-pipewire kmod sudo obs-studio
    elif command -v dnf >/dev/null; then
        sudo dnf install gcc make pkgconf-pkg-config git pipewire-devel python3 python3-gobject gtk4 \
            gstreamer1 gstreamer1-plugins-base gstreamer1-plugins-good pipewire-gstreamer \
            kmod sudo obs-studio
    else
        echo 'Automatic dependencies support Arch/CachyOS, Debian/Ubuntu and Fedora.' >&2
        echo 'Install the README dependencies for your distro, then run ./install.sh --userspace --skip-deps.' >&2
        exit 1
    fi
fi

# Validate everything we can before any system change or enabling startup.
pkg-config --exists libpipewire-0.3 || {
    echo 'The libpipewire-0.3 development files are missing (see the README dependencies).' >&2; exit 1;
}
python3 -c "import gi; gi.require_version('Gtk', '4.0'); from gi.repository import Gtk"
python3 - <<'PY'
import gi
gi.require_version('Gst', '1.0')
gi.require_version('GstApp', '1.0')
gi.require_version('GstVideo', '1.0')
from gi.repository import Gst
Gst.init(None)
missing = [name for name in ('pipewiresrc', 'appsink', 'pulsesrc', 'pulsesink',
                             'audioconvert', 'audioresample', 'volume')
           if not Gst.ElementFactory.find(name)]
if missing:
    raise SystemExit('Missing preview plugins: ' + ', '.join(missing))
PY
python3 "$project/tools/find-card.py"
# Built as you; only the finished binary is copied to /usr/local as root.
make -C "$project"
# Kernel-module era login startup lives in this account; the system part is
# retired by install-system.sh. Saved settings in ~/.config/gc573-control stay.
python3 "$project/tools/remove-user.py" --legacy
"$project/tools/install-app.sh"
status=0
sudo "$project/tools/install-system.sh" || status=$?
case $status in
    0) ;;
    3)
        printf '\nInstallation complete, but the old gc573_native kernel module is still loaded.\n'
        printf 'Reboot; gc573d.service then starts the card automatically.\n'
        exit 0 ;;
    *) exit "$status" ;;
esac

started=0
if sudo systemctl restart gc573d.service; then
    started=1
fi
echo
systemctl status gc573d.service --no-pager || true
echo
echo 'Readiness check (as the service runs it):'
sudo systemd-run --quiet --wait --pipe --collect --uid="$(id -un)" \
    -p LimitMEMLOCK=infinity /usr/local/bin/gc573d --check || started=0
if [[ $started == 0 ]]; then
    printf '\ngc573d did not start cleanly; fix the problems above, then run:\n'
    printf '  sudo systemctl restart gc573d.service\n'
    printf 'Logs: journalctl -u gc573d.service -b --no-pager\n'
    exit 1
fi
printf '\nInstallation complete; gc573d.service is running and starts at every boot.\n'
printf 'RGB and HDMI passthrough work without a desktop session; video and audio appear in PipeWire after you log in.\n'
printf 'Open GC573 Control from your application menu. Connect an active RGB8 SDR HDMI source (up to 1440p120).\n'
printf 'For a simple console window to share in Discord, open GC573 Preview with OBS closed.\n'
printf 'Check the driver: systemctl status gc573d.service --no-pager, or gc573d status\n'
printf 'OBS video/audio setup is in userspace/README.md, under "Using the card".\n'
printf 'After updating or editing this checkout, rerun ./install.sh --userspace --skip-deps to install the new build.\n'
