#!/bin/sh
# First boot of a macOS that scripts/install-macos-vm.ps1 installed: make the administrator
# account, mark Setup Assistant done, turn on Remote Login, then remove itself and shut down: the
# host then takes the installer, VNC and serial port off the VM, remakes its OpenCore image without
# them, starts it and turns on automatic login if asked to. The sound driver (VoodooHDA) comes
# from the OpenCore image like the other kexts. Run by
# /Library/LaunchDaemons/local.vmware-vgpu.firstboot.plist as root.
#
# The account comes from account.conf beside this script, written in Recovery (owner root, mode
# 600): NAME, FULLNAME, PASSWORD and SSHKEY (a public key the host logs in with, or empty) lines
# in sh syntax. It is deleted before anything else runs.
#
# Automatic login is not set here: Setup Assistant is already running when this does (the system
# has no account yet when loginwindow starts), and its one-time automatic login of _mbsetupuser
# clears autoLoginUser and /etc/kcpassword afterwards.
# Progress goes to /dev/console, which the VM's serial port carries to the host.

dir='/Library/Application Support/VMware-vGPU'
say() { echo "VGPU-SETUP $*" > /dev/console; echo "VGPU-SETUP $*"; }

conf="$dir/account.conf"
if [ ! -f "$conf" ]; then
    say "FAIL no $conf"
    exit 1
fi
. "$conf"
rm -f "$conf"
if [ -z "$NAME" ] || [ -z "$PASSWORD" ]; then
    say "FAIL account.conf has no NAME or PASSWORD"
    exit 1
fi
[ -n "$FULLNAME" ] || FULLNAME=$NAME

# opendirectoryd answers once the local node is up.
i=0
until /usr/bin/dscl . -read /Groups/admin >/dev/null 2>&1; do
    i=$((i + 1))
    [ $i -gt 120 ] && { say "FAIL the local directory never came up"; exit 1; }
    sleep 1
done

if /usr/bin/id "$NAME" >/dev/null 2>&1; then
    say "account $NAME exists"
else
    /usr/sbin/sysadminctl -addUser "$NAME" -fullName "$FULLNAME" -password "$PASSWORD" -admin \
        -home "/Users/$NAME" > /dev/null 2>&1
    if ! /usr/bin/id "$NAME" >/dev/null 2>&1; then
        say "FAIL sysadminctl made no $NAME"
        exit 1
    fi
    /usr/sbin/createhomedir -c -u "$NAME" > /dev/null 2>&1
    say "made account $NAME"
fi
PASSWORD=

# The new account's own first-login assistant: nothing to see.
ver=$(/usr/bin/sw_vers -productVersion)
build=$(/usr/bin/sw_vers -buildVersion)
prefs="/Users/$NAME/Library/Preferences"
/bin/mkdir -p "$prefs"
sa="$prefs/com.apple.SetupAssistant.plist"
for k in DidSeeAccessibility DidSeeActivationLock DidSeeAppearanceSetup DidSeeApplePaySetup \
    DidSeeAvatarSetup DidSeeCloudSetup DidSeeiCloudLoginForStorageServices DidSeeIntelligence \
    DidSeePrivacy DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup DidSeeSyncSetup2 \
    DidSeeTermsOfAddress DidSeeTouchIDSetup DidSeeTrueTonePrivacy DidSeeWalletSetup; do
    /usr/bin/defaults write "$sa" "$k" -bool true
done
/usr/bin/defaults write "$sa" LastSeenCloudProductVersion "$ver"
/usr/bin/defaults write "$sa" LastSeenBuddyBuildVersion "$build"
/usr/bin/defaults write "$sa" LastPreLoginTasksPerformedVersion "$ver"
/usr/bin/defaults write "$sa" LastPreLoginTasksPerformedBuild "$build"
/usr/sbin/chown -R "$NAME:staff" "/Users/$NAME/Library"

if [ -n "$SSHKEY" ]; then
    /bin/mkdir -p "/Users/$NAME/.ssh"
    printf '%s\n' "$SSHKEY" >> "/Users/$NAME/.ssh/authorized_keys"
    /bin/chmod 700 "/Users/$NAME/.ssh"
    /bin/chmod 600 "/Users/$NAME/.ssh/authorized_keys"
    /usr/sbin/chown -R "$NAME:staff" "/Users/$NAME/.ssh"
fi

# The system's Setup Assistant: done. Analytics and Siri stay off, as a VM wants them.
/usr/bin/touch /var/db/.AppleSetupDone
/usr/bin/defaults write /Library/Application\ Support/CrashReporter/DiagnosticMessagesHistory.plist AutoSubmit -bool false
/usr/bin/defaults write /Library/Application\ Support/CrashReporter/DiagnosticMessagesHistory.plist ThirdPartyDataSubmit -bool false

# Remote Login, so the host can reach the VM with ssh.
/bin/launchctl enable system/com.openssh.sshd
/bin/launchctl bootstrap system /System/Library/LaunchDaemons/ssh.plist 2>/dev/null
say "remote login on"

# The address the host reaches the VM at (VMware's DHCP keeps giving it to the VM's MAC).
i=0
ip=
while [ -z "$ip" ] && [ $i -lt 60 ]; do
    nic=$(/sbin/route -n get default 2>/dev/null | /usr/bin/awk '/interface:/ { print $2 }')
    [ -n "$nic" ] && ip=$(/usr/sbin/ipconfig getifaddr "$nic")
    [ -n "$ip" ] || sleep 1
    i=$((i + 1))
done
say "ip ${ip:-unknown}"

# Setup Assistant again, last, as it runs beside this script: on Tahoe .AppleSetupDone alone
# still shows "Terms and Conditions" at the login window, by a .AppleSetupTermsOfService that
# appears during this start. A Mac set up by hand has instead .AppleDiagnosticsSetupDone and
# PostMacBuddyCleanupCompleted.
/bin/rm -f /var/db/.AppleSetupTermsOfService
/usr/bin/touch /var/db/.AppleSetupDone /var/db/.AppleDiagnosticsSetupDone
/bin/chmod 0400 /var/db/.AppleSetupDone /var/db/.AppleDiagnosticsSetupDone
/usr/bin/defaults write /Library/Preferences/com.apple.SetupAssistant PostMacBuddyCleanupCompleted -bool true

# VMware Tools, from the darwin.iso stage.sh put here (its PAM service too). Not by its installer:
# that writes /etc/pam.d, which SIP keeps the running system out of, so the whole install rolls
# back. Its user-space part goes in as the package lays it out: copy and paste, drag and drop,
# resolution, time sync, power operations and the shared folders' mount. Not VMwareGfx.kext:
# it would drive the SVGA device, which shows our picture. vmhgfs.kext (shared folders) is left in
# /var/vmware-vgpu for the host, which puts it on the OpenCore image: injected there it needs no
# approval, and services.sh loads it from the boot kernel collection by bundle ID.
iso="$dir/darwin.iso"
if [ -f "$iso" ]; then
    mnt=$(/usr/bin/mktemp -d /tmp/vmtools.XXXXXX)
    exp="$mnt.pkg"
    tools='/Library/Application Support/VMware Tools'
    if /usr/bin/hdiutil attach -nobrowse -readonly -mountpoint "$mnt" "$iso" > /dev/null &&
        /usr/sbin/pkgutil --expand-full "$mnt/Install VMware Tools.app/Contents/Resources/VMware Tools.pkg" "$exp"; then
        r="$exp/files.pkg/Payload"
        /usr/bin/ditto "$r$tools" "$tools"
        /bin/mkdir -p /var/vmware-vgpu
        /bin/mv "$tools/vmhgfs.kext" /var/vmware-vgpu/
        /bin/chmod -R go+rX /var/vmware-vgpu
        /usr/bin/sed -i '' \
            -e "s#kextload '$tools/vmhgfs.kext'#kmutil load -b com.vmware.kext.vmhgfs#" \
            -e "s#kextunload '$tools/vmhgfs.kext'#kmutil unload -b com.vmware.kext.vmhgfs#" "$tools/services.sh"
        /bin/cp "$r/Library/LaunchDaemons/com.vmware.launchd.tools.plist" /Library/LaunchDaemons/
        /bin/cp "$r/Library/LaunchAgents/com.vmware.launchd.vmware-tools-userd.plist" /Library/LaunchAgents/
        /bin/chmod 644 /Library/LaunchDaemons/com.vmware.launchd.tools.plist \
            /Library/LaunchAgents/com.vmware.launchd.vmware-tools-userd.plist
        /usr/sbin/chown -R root:wheel "$tools" /Library/LaunchDaemons/com.vmware.launchd.tools.plist \
            /Library/LaunchAgents/com.vmware.launchd.vmware-tools-userd.plist
        /bin/rm -rf /Library/Filesystems/vmhgfs.fs
        /bin/mkdir -p /Library/Filesystems/vmhgfs.fs/Contents/Resources
        /bin/ln -s "$tools/mount_vmhgfs" /Library/Filesystems/vmhgfs.fs/Contents/Resources/
        say "VMware Tools $(/usr/bin/defaults read "$r$tools/Uninstall VMware Tools.app/Contents/Info" CFBundleShortVersionString 2>/dev/null) installed"
    else
        say "VMware Tools not installed: the iso or its package did not open"
    fi
    /usr/bin/hdiutil detach -quiet "$mnt" 2>/dev/null
    /bin/rm -rf "$mnt" "$exp" "$iso"
fi

/bin/rm -f /Library/LaunchDaemons/local.vmware-vgpu.firstboot.plist
say "done, shutting down"
/sbin/shutdown -h now
