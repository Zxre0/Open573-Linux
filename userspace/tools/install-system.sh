#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Installs gc573d system-wide for the account that ran sudo: root-owned copies
# (never links into this checkout) of the daemon and of vfio-bind, the only
# code the service runs as root, plus gc573d.service. Called by ./install.sh
# after it built .build/gc573d as that account. Retires a kernel-module era
# installation first.
# Exit 3: installed and enabled, but the old module is still loaded (reboot).
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
umask 022
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
bin=/usr/local/bin/gc573d
lib=/usr/local/lib/gc573
unit=/etc/systemd/system/gc573d.service
[[ $# == 0 ]] || { echo "Usage: sudo $0" >&2; exit 2; }
[[ $EUID -eq 0 ]] || { echo "Run with sudo: sudo $0" >&2; exit 1; }

account=${SUDO_USER:-}
# Also keeps the name free of systemd specifiers and quoting.
[[ $account =~ ^[a-zA-Z_][a-zA-Z0-9_-]*$ && $account != root ]] || {
    echo 'Run from your normal desktop account through sudo.' >&2; exit 1;
}
uid=$(id -u -- "$account")
[[ $uid =~ ^[0-9]+$ && $uid -gt 0 ]] || { echo "Refusing to run gc573d as uid $uid." >&2; exit 1; }
[[ -f $project/.build/gc573d && -x $project/.build/gc573d ]] || {
    echo 'Build gc573d first (make -C userspace, as your user).' >&2; exit 1;
}

staging=$(mktemp -d)
trap 'rm -rf -- "$staging"' EXIT
sed -e "s/@USER@/$account/g" -e "s/@UID@/$uid/g" \
    "$project/packaging/gc573d.service.in" > "$staging/gc573d.service"
! grep -q '@[A-Z]*@' "$staging/gc573d.service" || { echo 'Unfilled unit template.' >&2; exit 1; }
bash -n "$project/tools/vfio-bind.sh"

legacy=0
"$project/tools/retire-legacy.sh" || legacy=$?
[[ $legacy == 0 || $legacy == 3 ]] || exit "$legacy"

# Replace, never follow, whatever is at the target paths.
[[ ! -L $lib ]] || rm -f -- "$lib"
install -d -o root -g root -m 0755 "$lib"
install -o root -g root -m 0755 "$project/tools/vfio-bind.sh" "$lib/.vfio-bind.new"
mv -f -- "$lib/.vfio-bind.new" "$lib/vfio-bind"
install -o root -g root -m 0755 "$project/.build/gc573d" "$bin.new"
mv -f -- "$bin.new" "$bin"
install -o root -g root -m 0644 "$staging/gc573d.service" "$unit.new"
mv -f -- "$unit.new" "$unit"
systemctl daemon-reload
systemctl enable gc573d.service
printf 'Installed %s, %s/vfio-bind and %s for %s.\n' "$bin" "$lib" "$unit" "$account"
exit "$legacy"
