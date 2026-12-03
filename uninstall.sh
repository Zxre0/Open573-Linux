#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
case ${1:-} in
    --help|-h)
        echo "Usage: $0 [--keep-settings]"
        echo 'Stop and remove gc573d.service, give the card back from vfio-pci, remove the app, settings and generated build files.'
        echo 'Also removes a kernel-module era installation (boot/login startup, helper access, loaded module).'
        echo 'Preserves source, recordings, OBS configuration and shared distribution packages.'
        echo 'Close OBS and GC573 Control first. Run as the account that installed the project.'
        exit 0 ;;
    ''|--keep-settings) ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
esac
[[ $# -le 1 ]] || { echo 'Expected at most one option.' >&2; exit 2; }
[[ $EUID -ne 0 ]] || { echo 'Run ./uninstall.sh as your normal desktop user, without sudo.' >&2; exit 1; }

status=0
sudo "$project/tools/remove-system.sh" || status=$?
[[ $status == 0 || $status == 3 ]] || exit "$status"
python3 "$project/tools/remove-user.py" "$@"
printf '\nGC573 uninstalled: service, driver binding, control app and generated build files removed.\n'
printf 'Shared packages, source, recordings and OBS configuration were preserved.\n'
if [[ $status == 3 ]]; then
    printf 'The old gc573_native kernel module is still in use; reboot to unload it.\n'
fi
