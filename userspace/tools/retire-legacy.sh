#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Removes what the kernel-module versions (up to 0.47) installed system-wide:
# boot services, the root-owned source copy, the password-free probe helper,
# runtime checkpoints and the loaded gc573_native module. Run as root by
# tools/install-system.sh and tools/remove-system.sh. Fixed system paths only.
# Exit 3: everything is removed, but the module is still loaded (reboot).
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
[[ $EUID -eq 0 && $# == 0 ]] || { echo 'Run by ./install.sh or ./uninstall.sh only.' >&2; exit 1; }

reload=
for unit in gc573-native-boot.service gc573-native-system.service; do
    if [[ -e /etc/systemd/system/$unit || -L /etc/systemd/system/$unit ]]; then
        systemctl disable --now "$unit" || true
        rm -f -- "/etc/systemd/system/$unit"
        reload=1
        echo "Removed the kernel-module era $unit."
    fi
done
[[ -z $reload ]] || systemctl daemon-reload
rm -f -- /etc/sudoers.d/gc573-codex /usr/local/sbin/gc573-codex-probe
rm -rf -- /usr/local/lib/gc573-native /usr/local/lib/gc573-native.old /usr/local/lib/.gc573-native.*
rm -rf -- /run/gc573-codex /run/gc573-native-boot

if [[ -d /sys/module/gc573_native ]]; then
    # Its capture and ALSA nodes may still be open (OBS, WirePlumber); no
    # forced unload. Nothing loads it again, so a reboot finishes the job.
    if rmmod gc573_native; then
        echo 'Unloaded the old gc573_native kernel module.'
    else
        echo 'The old gc573_native kernel module is still in use and stays loaded until you reboot.' >&2
        exit 3
    fi
fi
