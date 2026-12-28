#!/bin/sh
# Run from macOS Recovery's Terminal after macOS is installed and has started once, from the
# OpenCore volume (scripts/install-macos-vm.ps1 types it): puts the first-boot setup (firstboot.sh,
# its LaunchDaemon and the account it makes) on the installed system's Data volume, which the
# system runs at its next start.
#
#   NAME=... FULLNAME=... PASSWORD=... [SSHKEY=...] sh /Volumes/OPENCORE/VMware-vGPU/stage.sh [DATA]
#
# DATA is the Data volume's mount point; without it, the one volume in /Volumes that holds a local
# directory (private/var/db/dslocal) but not the system (the sealed system volume shows the Data
# volume's directories through its firmlinks) is it. Its name follows the installer's language
# ("Macintosh HD - Data", "Macintosh HD - 数据"), so it isn't looked up by name.

set -e
case $0 in
    */*) here=${0%/*} ;;
    *) here=. ;;
esac
say() { echo "VGPU-AUTO $*" > /dev/console; echo "$*"; }
fail() { say "FAIL stage: $*"; exit 1; }

find_data() {
    t= n=0
    for v in /Volumes/*; do
        if [ ! -L "$v" ] && [ -d "$v/private/var/db/dslocal/nodes/Default" ] &&
            [ ! -f "$v/System/Library/CoreServices/SystemVersion.plist" ]; then
            t=$v
            n=$((n + 1))
        fi
    done
}
t=$1
if [ -z "$t" ]; then
    find_data
    if [ "$n" -eq 0 ]; then
        # Recovery mounts the Data volume itself; if it hasn't, mount the internal APFS volumes.
        for d in $(diskutil list internal virtual | awk '$NF ~ /^disk[0-9]+s[0-9]+$/ { print $NF }'); do
            diskutil mount "$d" > /dev/null 2>&1 || true
        done
        find_data
    fi
    [ "$n" -eq 1 ] || fail "$n volumes in /Volumes look like a system's Data volume"
fi
[ -d "$t/Library" ] && [ ! -L "$t" ] || fail "no volume $t"
[ -n "$NAME" ] && [ -n "$PASSWORD" ] || fail "NAME and PASSWORD"

sup="$t/Library/Application Support/VMware-vGPU"
mkdir -p "$t/Library/LaunchDaemons" "$sup"
cp "$here/firstboot.sh" "$sup/firstboot.sh"
cp "$here/local.vmware-vgpu.firstboot.plist" "$t/Library/LaunchDaemons/local.vmware-vgpu.firstboot.plist"
chown -R root:wheel "$t/Library/LaunchDaemons/local.vmware-vgpu.firstboot.plist" "$sup"
chmod 755 "$sup" "$sup/firstboot.sh"
chmod 644 "$t/Library/LaunchDaemons/local.vmware-vgpu.firstboot.plist"

# Each value in single quotes, a single quote in it as '\''.
q() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }
umask 077
{
    echo "NAME=$(q "$NAME")"
    echo "FULLNAME=$(q "$FULLNAME")"
    echo "PASSWORD=$(q "$PASSWORD")"
    echo "SSHKEY=$(q "$SSHKEY")"
} > "$sup/account.conf"
chown root:wheel "$sup/account.conf"
# VMware Tools (the darwin.iso of the host's VMware, which the host put on the OpenCore volume
# beside this folder): firstboot.sh installs it. Its PAM service, which vmrun's guest operations
# log in through (without it PAM falls back to "other", which denies everyone), goes in here:
# with SIP on, the running system lets nobody write /etc/pam.d, Apple's installer included.
iso="$here/../VMware-Tools/darwin.iso"
if [ -f "$iso" ]; then
    umask 022
    cp "$iso" "$sup/darwin.iso"
    chown root:wheel "$sup/darwin.iso"
    [ -d "$t/private/etc/pam.d" ] || fail "no $t/private/etc/pam.d"
    printf '#%%PAM-1.0\nauth    required pam_opendirectory.so\naccount required pam_opendirectory.so\n' \
        > "$t/private/etc/pam.d/vmtoolsd"
    chown root:wheel "$t/private/etc/pam.d/vmtoolsd"
    chmod 644 "$t/private/etc/pam.d/vmtoolsd"
    say "VMware Tools in place"
fi
say "staged first-boot setup for $NAME"
