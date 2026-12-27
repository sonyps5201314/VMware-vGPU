#!/bin/sh
# Build VoodooHDA.kext from the fork in VoodooHDA/ on the Tahoe guest and bring it back to
# out/guest/VoodooHDA.kext, where make-opencore.ps1 picks it up (OpenCore injects it, so there is
# nothing to install or approve in the guest). Remake a VM's boot disk to try it:
#   scripts\refresh-bootdisk.ps1 -VmDir <VM folder>   (the VM shut down), then start the VM.
#
#   sh scripts/guest-voodoohda.sh
#
# Run from the repository root on the host. The build runs in ~/m2vtools/voodoohda-build on the guest
# (guest/voodoohda/Makefile), which needs the Command Line Tools.
set -eu
SSH="ssh -F artifacts/tahoe-ssh/config -o BatchMode=yes tahoe"
DIR='~/m2vtools/voodoohda-build'

git -C VoodooHDA diff --quiet HEAD || echo "note: VoodooHDA/ has uncommitted changes, building them"
echo "VoodooHDA $(git -C VoodooHDA rev-parse --short HEAD) on $(git -C VoodooHDA rev-parse --abbrev-ref HEAD)"

# Fresh sources every time; -m stamps them with the guest's clock, so make never keeps stale objects.
$SSH "rm -rf $DIR/src $DIR/build && mkdir -p $DIR/src"
tar -C VoodooHDA --exclude='*.xcodeproj' --exclude='English.lproj' -cf - tranc | $SSH "tar -m -C $DIR/src -xf -"
tar -C guest/voodoohda -cf - Makefile kmod_info.c | $SSH "tar -m -C $DIR -xf -"
$SSH "cd $DIR && make -s 2>&1 | grep -vE '^(codesign|build/|ld: warning: object file)' || true; test -f build/VoodooHDA.kext/Contents/_CodeSignature/CodeResources"

mkdir -p out/guest
rm -rf out/guest/VoodooHDA.kext
$SSH "tar -C $DIR/build -cf - VoodooHDA.kext" | tar -C out/guest -xf -
echo "out/guest/VoodooHDA.kext: $(grep -A1 CFBundleVersion out/guest/VoodooHDA.kext/Contents/Info.plist | tail -1 | sed 's/<[^>]*>//g; s/[[:space:]]//g')"
