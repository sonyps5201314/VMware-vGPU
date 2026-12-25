#!/bin/sh
# Build VoodooHDA.kext from the fork in VoodooHDA/ on the Tahoe guest, install it into
# /Library/Extensions and approve it. Afterwards the guest has to be restarted (shut down and start
# it again; see guest-kext-approve.py).
#
#   P=<guest sudo password> sh scripts/guest-voodoohda.sh
#
# Run from the repository root on the host. The password only goes onto the ssh command line.
# The build runs in ~/m2vtools/voodoohda-build on the guest (guest/voodoohda/Makefile).
set -eu
: "${P:?set P to the guest sudo password}"
SSH="ssh -F artifacts/tahoe-ssh/config -o BatchMode=yes tahoe"
DIR='~/m2vtools/voodoohda-build'

git -C VoodooHDA diff --quiet HEAD || echo "note: VoodooHDA/ has uncommitted changes, building them"
echo "VoodooHDA $(git -C VoodooHDA rev-parse --short HEAD) on $(git -C VoodooHDA rev-parse --abbrev-ref HEAD)"

# Fresh sources every time; -m stamps them with the guest's clock, so make never keeps stale objects.
$SSH "rm -rf $DIR/src $DIR/build && mkdir -p $DIR/src"
tar -C VoodooHDA --exclude='*.xcodeproj' --exclude='English.lproj' -cf - tranc | $SSH "tar -m -C $DIR/src -xf -"
tar -C guest/voodoohda -cf - Makefile kmod_info.c | $SSH "tar -m -C $DIR -xf -"
$SSH "cd $DIR && make -s 2>&1 | grep -vE '^(codesign|build/)' || true; test -f build/VoodooHDA.kext/Contents/_CodeSignature/CodeResources"

# Install, then ask kmutil to load it: that registers the new build and gives "not approved".
$SSH "P='$P' sh -s" <<'EOF'
S() { echo "$P" | sudo -S -p '' "$@"; }
K=~/m2vtools/voodoohda-build/build/VoodooHDA.kext
codesign -v --strict "$K"
S rm -rf /Library/Extensions/VoodooHDA.kext
S cp -R "$K" /Library/Extensions/
S chown -R root:wheel /Library/Extensions/VoodooHDA.kext
S chmod -R 755 /Library/Extensions/VoodooHDA.kext
S kmutil load -p /Library/Extensions/VoodooHDA.kext 2>&1 | tail -3 || true
EOF

$SSH "P='$P' /usr/local/bin/python3 -I - VoodooHDA" < scripts/guest-kext-approve.py
