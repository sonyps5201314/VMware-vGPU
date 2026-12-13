#!/bin/bash
# 仅读取本机可见的代码签名身份和指定扩展的签名，不请求管理员权限。
set -u
set -o pipefail
export LC_ALL=C
oid=1.2.840.113635.100.6.1.18

if [ "$#" -gt 1 ]; then
    printf '用法：/bin/bash %s [扩展.kext]\n' "$0" >&2
    exit 2
fi

identities=$(/usr/bin/security find-identity -v -p codesigning) || {
    printf '无法查询当前用户可见的签名身份。\n' >&2
    exit 1
}
printf '当前会话有效代码签名身份数 %s\n' "$(printf '%s\n' "$identities" | /usr/bin/awk '/^[[:space:]]*[0-9]+\)/ {n++} END {print n+0}')"

candidates=$(printf '%s\n' "$identities" | /usr/bin/awk '/^[[:space:]]*[0-9]+\)/ && /"Developer ID Application: / {print toupper($2)}')
found=0
if [ -n "$candidates" ]; then
    certs=$(/usr/bin/security find-certificate -a -p -c 'Developer ID Application:') || {
        printf '读取开发者公钥证书失败。\n' >&2
        exit 1
    }
    cert=''
    while IFS= read -r line; do
        case "$line" in
            '-----BEGIN CERTIFICATE-----') cert='' ;;
        esac
        cert="$cert$line"$'\n'
        [ "$line" = '-----END CERTIFICATE-----' ] || continue
        fingerprint=$(/usr/bin/openssl x509 -noout -sha1 -fingerprint <<<"$cert" |
            /usr/bin/awk -F= '{gsub(/:/,"",$2); print toupper($2)}') || continue
        printf '%s\n' "$candidates" | /usr/bin/grep -Fxq "$fingerprint" || continue
        team=$(/usr/bin/openssl x509 -noout -subject -nameopt sep_multiline <<<"$cert" |
            /usr/bin/awk -F= '/^[[:space:]]*OU[[:space:]]*=/ {gsub(/[[:space:]]/,"",$2); print $2; exit}') || continue
        [[ "$team" =~ ^[A-Z0-9]{10}$ ]] || continue
        if /usr/bin/openssl x509 -noout -text <<<"$cert" |
            /usr/bin/awk -v key="$oid:" '$1==key {matched=1} END {exit !matched}'; then
            printf '本机 kext 签名候选证书的 Team ID 为 %s，含 kext 签名扩展。\n' "$team"
            found=$((found+1))
        else
            printf 'Team ID %s 的 Developer ID 证书未检出 kext 签名扩展。\n' "$team"
        fi
    done <<<"$certs"
fi
printf '本机检出的 kext 签名候选身份数 %d\n' "$found"

if [ "$#" -eq 0 ]; then
    printf '若要确认某个已签名驱动的 Team ID，请把该 .kext 的路径作为唯一参数传入。\n'
    exit 0
fi

path=$1
case "$path" in
    /*) ;;
    *) path="$PWD/$path" ;;
esac
if [ ! -d "$path" ] || [ ! -f "$path/Contents/Info.plist" ]; then
    printf '未找到扩展目录或 Info.plist。\n' >&2
    exit 2
fi
kind=$(/usr/libexec/PlistBuddy -c 'Print :CFBundlePackageType' "$path/Contents/Info.plist") || exit 2
if [ "$kind" != KEXT ]; then
    printf '包类型为 %s，需要提供真正的 KEXT 扩展包。\n' "$kind" >&2
    exit 2
fi
printf '正在检查 %s\n' "$path"
if ! details=$(/usr/bin/codesign -d --verbose=4 "$path" 2>&1); then
    printf '无法读取代码签名，不能确认 Team ID。\n' >&2
    exit 3
fi
team=$(printf '%s\n' "$details" | /usr/bin/sed -n 's/^TeamIdentifier=//p')
if ! [[ "$team" =~ ^[A-Z0-9]{10}$ ]]; then
    printf '未找到可验证的 10 位 Team ID。\n' >&2
    exit 3
fi
if ! /usr/bin/codesign --verify --strict -R="anchor apple generic and certificate leaf[field.$oid] exists" "$path"; then
    printf '未通过 Apple 签名链、kext 证书扩展或包完整性检查。\n' >&2
    exit 4
fi
printf '%s\n' "$details" | /usr/bin/grep -E '^(Identifier|TeamIdentifier|Authority)='
printf '以上 Team ID 仅属于这个包的签名方，不能证明本机持有其签名身份，也不代表系统已批准加载。\n'
