#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Hands the GC573 to vfio-pci for gc573d. Installed root-owned as
# /usr/local/lib/gc573/vfio-bind and run as root by gc573d.service
# (ExecStartPre=+...) before the daemon starts as the desktop user:
#
#   vfio-bind USER       bind the card to vfio-pci and give USER its VFIO group
#   vfio-bind --release  unbind it from vfio-pci again (used by ./uninstall.sh)
#
# It never unbinds a driver other than vfio-pci and never runs anything from
# a location the desktop user can write: fixed PATH, no sourced files.
set -euo pipefail
umask 022

# BEGIN system paths. Tests replace this block to use a fake sysfs and /dev.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
sysfs=/sys
dev=/dev
# The group node must be a real character device, never a planted link.
is_device() { [[ -c $1 && ! -L $1 ]]; }
wait_step() { sleep 0.1; }
is_root() { [[ $EUID -eq 0 ]]; }
# END system paths.

vendor=0x1461 device=0x0054 subsystem_vendor=0x1461 subsystem_device=0x5730

fail() {
    printf 'gc573 vfio-bind: %s\n' "$*" >&2
    exit 1
}

usage() {
    echo 'Usage: vfio-bind USER | vfio-bind --release' >&2
    exit 2
}

driver_of() {
    local link=$1/driver
    if [[ -L $link ]]; then
        basename -- "$(readlink -- "$link")"
    fi
}

# A sysfs ID attribute in lower case, or nothing when it cannot be read.
id_of() {
    local value=
    [[ ! -r $1/$2 ]] || read -r value < "$1/$2" || true
    printf '%s' "${value,,}"
}

find_card() {
    local path found=() odd=
    for path in "$sysfs"/bus/pci/devices/*; do
        [[ $(id_of "$path" vendor) == "$vendor" && $(id_of "$path" device) == "$device" ]] || continue
        if [[ $(id_of "$path" subsystem_vendor) == "$subsystem_vendor" &&
              $(id_of "$path" subsystem_device) == "$subsystem_device" ]]; then
            found+=("${path##*/}")
        else
            odd=${path##*/}
        fi
    done
    if ((${#found[@]} == 0)); then
        [[ -z $odd ]] || fail "$odd is a 1461:0054 device with another subsystem ID; only the GC573 (subsystem 1461:5730) is supported."
        fail 'No AVerMedia GC573 (PCI 1461:0054, subsystem 1461:5730) found. Check that the card is seated and listed by lspci.'
    fi
    ((${#found[@]} == 1)) || fail "Found ${#found[@]} GC573 cards (${found[*]}); only a single card is supported."
    bdf=${found[0]}
    # PCI addresses are DDDD:BB:DD.F; anything else is not a name we write to sysfs.
    [[ $bdf =~ ^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$ ]] || fail "Unexpected PCI address $bdf."
    card=$sysfs/bus/pci/devices/$bdf
}

release() {
    find_card
    local driver
    driver=$(driver_of "$card")
    # Clear the override first so nothing rebinds vfio-pci behind our back.
    if [[ -e $card/driver_override && $(<"$card/driver_override") == vfio-pci ]]; then
        printf '\n' > "$card/driver_override"
    fi
    if [[ $driver == vfio-pci ]]; then
        printf '%s' "$bdf" > "$sysfs/bus/pci/drivers/vfio-pci/unbind"
        echo "Released $bdf from vfio-pci."
    elif [[ -n $driver ]]; then
        echo "$bdf is bound to $driver, not vfio-pci; left unchanged."
    else
        echo "$bdf is not bound to a driver."
    fi
}

bind() {
    local account=$1 uid driver group member other node i
    # Systemd and shell-safe user names only; never root.
    [[ $account =~ ^[a-zA-Z_][a-zA-Z0-9_-]*$ && $account != root ]] || fail "Invalid user name '$account'."
    uid=$(id -u -- "$account" 2>/dev/null) || fail "No such user '$account'."
    [[ $uid =~ ^[0-9]+$ && $uid -gt 0 ]] || fail "Refusing to give the card to uid $uid."

    find_card
    driver=$(driver_of "$card")
    case $driver in
        ''|vfio-pci) ;;
        gc573_native)
            fail "$bdf is still driven by the old gc573_native kernel module. Rerun ./install.sh --userspace (it unloads the module), or reboot; if it loads again at boot, remove the module from /lib/modules." ;;
        *)
            fail "$bdf is bound to the $driver driver. Unload or uninstall that driver first; gc573d never unbinds another driver itself." ;;
    esac

    [[ -L $card/iommu_group ]] || fail "$bdf has no IOMMU group, so the IOMMU is off. Intel: enable VT-d in the firmware setup and boot with intel_iommu=on. AMD: enable IOMMU/AMD-Vi (SVM) in the firmware setup and check that amd_iommu is not set to off."
    group=$(basename -- "$(readlink -- "$card/iommu_group")")
    [[ $group =~ ^[0-9]+$ ]] || fail "Unexpected IOMMU group '$group' for $bdf."

    # VFIO only opens a group whose every device is safe to hand to userspace.
    for member in "$sysfs/kernel/iommu_groups/$group/devices"/*; do
        [[ -e $member || -L $member ]] || continue
        [[ ${member##*/} != "$bdf" ]] || continue
        other=$(driver_of "$member")
        case $other in
            ''|vfio-pci|pcieport|pci-stub) ;;
            *) fail "${member##*/} shares IOMMU group $group with the card and is bound to $other. VFIO cannot use the group until that device is unbound or bound to vfio-pci; move the card to another slot or change the device's driver." ;;
        esac
    done

    if [[ ! -d $sysfs/bus/pci/drivers/vfio-pci ]]; then
        modprobe vfio-pci || fail 'Could not load the vfio-pci kernel module.'
    fi
    if [[ $driver != vfio-pci ]]; then
        printf 'vfio-pci' > "$card/driver_override"
        printf '%s' "$bdf" > "$sysfs/bus/pci/drivers_probe" || true
        for ((i = 0; i < 50; i++)); do
            [[ $(driver_of "$card") != vfio-pci ]] || break
            wait_step
        done
        if [[ $(driver_of "$card") != vfio-pci ]]; then
            printf '\n' > "$card/driver_override"
            fail "vfio-pci did not bind $bdf; see the kernel log (journalctl -k)."
        fi
        echo "Bound $bdf to vfio-pci (IOMMU group $group)."
    fi

    is_device "$dev/vfio/vfio" || fail "$dev/vfio/vfio is missing; the vfio module did not load."
    node=$dev/vfio/$group
    # udev creates the group node shortly after binding.
    for ((i = 0; i < 100; i++)); do
        is_device "$node" && break
        wait_step
    done
    is_device "$node" || fail "$node did not appear after binding $bdf."
    chown -- "$uid" "$node"
    chmod 0600 -- "$node"
    echo "Gave $node to $account."
}

(($# == 1)) || usage
is_root || fail 'Run by gc573d.service as root (or through sudo by ./uninstall.sh).'
case $1 in
    --release) release ;;
    -*) usage ;;
    *) bind "$1" ;;
esac
