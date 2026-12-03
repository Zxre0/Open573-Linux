#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Fixed system paths only; called by uninstall.sh through sudo. Stops and
# removes gc573d.service and its files, gives the card back (no driver, no
# vfio-pci override), and removes a kernel-module era installation.
# Exit 3: removed, but the old gc573_native module stays loaded until reboot.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
[[ $EUID -eq 0 && $# == 0 ]] || { echo 'Use ./uninstall.sh from your desktop account.' >&2; exit 1; }

unit=/etc/systemd/system/gc573d.service
if [[ -e $unit || -L $unit ]]; then
    systemctl disable --now gc573d.service || true
    rm -f -- "$unit"
    systemctl daemon-reload
fi
# The daemon has exited, so nothing holds the VFIO group any more.
"$project/tools/vfio-bind.sh" --release ||
    echo 'The card could not be released from vfio-pci (see above); a reboot does that.' >&2
rm -f -- /usr/local/bin/gc573d
rm -rf -- /usr/local/lib/gc573 /run/gc573
"$project/tools/retire-legacy.sh"
