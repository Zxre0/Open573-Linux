#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Runs one gc573d diagnostic step (gc573d --probe NAME) and saves its output
# in reports/probe-*.log. Only one process can hold the card, so the service
# is stopped around the probe and started again afterwards if it was running.
# The probe runs as you, with the service's memory-lock limit and its
# /run/gc573 state (startup checkpoint), through systemd-run; sudo asks for
# your password. Uses .build/gc573d when built, else the installed daemon.
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
installed=/usr/local/bin/gc573d
bind=/usr/local/lib/gc573/vfio-bind
if [[ $# != 1 || ! $1 =~ ^[a-z][a-z0-9-]*$ ]]; then
    echo "Usage: $0 NAME   (a gc573d --probe name, for example identity)" >&2
    exit 2
fi
[[ $EUID -ne 0 ]] || { echo 'Run as your desktop user; sudo is requested when needed.' >&2; exit 1; }
daemon=$project/.build/gc573d
[[ -x $daemon ]] || daemon=$installed
[[ -x $daemon ]] || { echo 'Build gc573d first: make -C userspace' >&2; exit 1; }
[[ -x $bind ]] || { echo 'Install first: ./install.sh --userspace' >&2; exit 1; }
user=$(id -un)

was_active=0
if systemctl is-active --quiet gc573d.service; then
    was_active=1
    sudo systemctl stop gc573d.service
    trap 'sudo systemctl start gc573d.service || echo "Could not restart gc573d.service." >&2' EXIT
fi
# Binds the card if this boot has not started the service yet; no-op otherwise.
sudo "$bind" "$user" >/dev/null
mkdir -p -- "$project/reports"
log=$(mktemp "$project/reports/probe-$(date -u +%Y%m%dT%H%M%SZ)-$1-XXXXXX.log")
printf 'Probe output: %s\n' "$log"
# Preserve the probe's failure status even though output is also saved.
set +e
sudo systemd-run --quiet --wait --pipe --collect --uid="$user" \
    -p LimitMEMLOCK=infinity -p LimitRTPRIO=20 \
    -p RuntimeDirectory=gc573 -p RuntimeDirectoryMode=0700 -p RuntimeDirectoryPreserve=yes \
    "$daemon" --probe "$1" 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
set -e
((was_active)) || printf 'gc573d.service was not running and stays stopped.\n'
exit "$status"
