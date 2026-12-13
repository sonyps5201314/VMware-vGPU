#!/bin/sh
# 仅用于已确认 Tahoe 许可的新测试机，从恢复环境安装到空的 APFS 宗卷。
set -eu
target='/Volumes/Macintosh HD'
pkg=/Volumes/Installer/InstallAssistant.pkg
app="$target/Applications/Install macOS Tahoe.app"
link="$target"Applications
size=18388869343

fail() {
    echo "$1" >&2
    exit 1
}

[ "$(id -u)" = 0 ] || fail '请在 macOS 恢复环境运行'
[ -f "$pkg" ] && [ "$(stat -f %z "$pkg")" = "$size" ] || fail '安装包不完整'
[ -d "$target" ] && [ ! -L "$target" ] || fail '未挂载 Macintosh HD'
dev=$(stat -f %d "$target")
[ "$dev" != "$(stat -f %d /Volumes)" ] && [ "$dev" != "$(stat -f %d "$pkg")" ] || fail '目标不是独立宗卷'
[ ! -e "$target/System/Library/CoreServices/SystemVersion.plist" ] && [ ! -e "$target/Users" ] || fail '目标上已有系统或用户目录'
[ ! -L "$target/Applications" ] && [ ! -e "$app" ] && [ ! -L "$app" ] || fail '应用目录异常或安装器已经存在'
[ ! -e "$link" ] && [ ! -L "$link" ] || fail '临时路径已占用'
diskutil info "$target" | grep -i APFS >/dev/null || fail '未找到 APFS 宗卷'
mkdir -p "$target/Applications"

# 包内 link_shared_support.bash 会直接在目标参数后拼上 Applications。
ln -s "$target/Applications" "$link"
cleanup() {
    if [ -L "$link" ] && [ "$(stat -f %Y "$link")" = "$target/Applications" ]; then
        unlink "$link"
    fi
}
trap cleanup EXIT
echo '正在将 Tahoe 26.7.3 安装器复制到 Macintosh HD'
CM_BUILD=CM_BUILD /usr/sbin/installer -pkg "$pkg" -target "$target"
cleanup
trap - EXIT
start="$app/Contents/Resources/startosinstall"
support="$app/Contents/SharedSupport/SharedSupport.dmg"
[ -x "$start" ] || fail '找不到可执行的 startosinstall'
[ -f "$support" ] && [ "$(stat -f %z "$support")" = "$size" ] || fail 'SharedSupport.dmg 未完整复制'
echo '开始安装，准备完成后系统将重启'
exec "$start" --agreetolicense --volume "$target"
