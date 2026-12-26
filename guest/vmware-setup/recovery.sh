#!/bin/sh
# Run from macOS Recovery's Terminal, from the OpenCore volume (scripts/install-macos-vm.ps1 types
# it): erases the VM's one internal disk as "Macintosh HD" and runs the offline installer's
# install-macos.sh, which ends in startosinstall restarting the VM into the installer. Progress
# goes to /dev/console, which the VM's serial port carries to the host, as VGPU-AUTO lines.
#
#   sh /Volumes/OPENCORE/VMware-vGPU/recovery.sh
#
# Nothing put on the volume now reaches the installed system: the installer moves what the volume
# holds into "Previous Content" and makes the Data volume anew. The first-boot setup goes on after
# the install, from Recovery again (stage.sh).
#
# The installer and the OpenCore disk are on USB, so they are external: only a VM with exactly one
# internal disk is erased, and anything else stops here.

say() { echo "VGPU-AUTO $*" > /dev/console; echo "$*"; }

set -- $(diskutil list internal physical | awk '/^\/dev\/disk/ { print $1 }')
if [ $# -ne 1 ]; then
    say "FAIL internal disks: ${*:-none}"
    exit 1
fi
disk=$1
inst=/Volumes/Installer/install-macos.sh
if [ ! -f "$inst" ]; then
    say "FAIL no $inst: is the offline installer attached?"
    exit 1
fi

say "erase $disk"
if ! diskutil eraseDisk APFS "Macintosh HD" GPT "$disk" > /dev/console 2>&1; then
    say "FAIL erase $disk"
    exit 1
fi

say "install-macos.sh"
st=/tmp/vgpu-install-status
{ sh "$inst" 2>&1; echo $? > "$st"; } | tee /dev/console
status=$(cat "$st")
say "install-macos.sh exit $status"
exit "$status"
