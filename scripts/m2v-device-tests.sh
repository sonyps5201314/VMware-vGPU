#!/usr/bin/env bash
# 逐进程跑 metal2vulkan 运行时的设备用例（--cfg m2v_gpu）。上游用 nextest 一例一进程，
# 设备用例也要求一个进程只开一个实例；本机没有 nextest，这里用测试二进制 --exact 逐个跑。
#
# 用法：scripts/m2v-device-tests.sh <过滤串…>
#   例：scripts/m2v-device-tests.sh tests::draw:: tests::no_attachment
# 结果：每例一行 ok/FAILED，日志在 artifacts/tmp/m2v-device-tests/<用例名>.log。
# 另一份 checkout（例如上游基线的 worktree）：M2V=<目录> OUT=<日志目录> scripts/m2v-device-tests.sh …
#   它要有自己的 target：cargo 给 workspace 包的 hash 与路径无关、dep-info 按包内相对路径记，共用 target 时
#   一边编出的产物比另一边的源文件新，另一边就直接拿来用（2026-12-23 主树因此链上了上游的 metal2vulkan）。
#
# 本机环境：
# - Intel 核显被同一 ICD 报成几个物理设备（12-29 是 4 个，NVIDIA 1 个），each_device 每个都跑一遍，用例因此慢几倍。
#   上游 d3f1b841d（2026-12-23）之前的 checkout 第二次到 Intel 时，标签检查会在跑用例体之前 panic（“ran on it
#   twice”）；那时 Intel 和 NVIDIA 的用例体都已跑完并通过，记为 ok-dup。之后没有这项检查，ok-dup 恒为 0。用 loader
#   过滤驱动行不通：本 shell 是提升权限，loader 会忽略 VK_LOADER_DRIVERS_SELECT。
# - tests::rows_attend:: 与 tests::opencl_arguments::hundreds_of_buffers_… 会占住核显（屏幕接在核显上时画面跟着卡），
#   后者主线程 panic 后别的线程还在转、进程不退出，要手动结束。有人在用电脑时别跑它们。
# - 无 Khronos 验证层：METAL2VULKAN_TEST_UNVALIDATED=1。
# - llvm-as/llvm-dis 默认取固定 nightly 的 rustup llvm-tools 组件（官方 Windows 安装版
#   LLVM 不带这两个工具），也可预先设 METAL2VULKAN_LLVM_AS/METAL2VULKAN_LLVM_DIS 指向别处。
#   缺了它，依赖 .ll 夹具的用例会打印 SKIPPED 后直接算通过。
# - 上游的 scripts/rustc-wrapper 是 bash 脚本，Windows 上置空 RUSTC_WRAPPER。
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
m2v=${M2V:-$root/metal2vulkan}
cd "$m2v" || exit 1
tools=$(cygpath -w "$(rustc --print sysroot)/lib/rustlib/x86_64-pc-windows-msvc/bin")
export METAL2VULKAN_LLVM_AS="${METAL2VULKAN_LLVM_AS:-$tools\\llvm-as.exe}"
export METAL2VULKAN_LLVM_DIS="${METAL2VULKAN_LLVM_DIS:-$tools\\llvm-dis.exe}"
if [[ ! -f $METAL2VULKAN_LLVM_AS ]]; then
  echo "缺 llvm-as（$METAL2VULKAN_LLVM_AS）：rustup component add llvm-tools（在 metal2vulkan 目录下执行）" >&2
  exit 1
fi
# tests::each_pixel 从 PATH 里找 spirv-val，找不到就败。本机没装 SPIRV-Tools，用 artifacts/tools 里的那份。
spirv=$root/artifacts/tools/spirv-tools
command -v spirv-val > /dev/null || { [[ -x $spirv/spirv-val.exe ]] && PATH=$spirv:$PATH; }
export RUSTC_WRAPPER= RUSTFLAGS='--cfg m2v_gpu' CARGO_TARGET_DIR=target/gpucfg
export METAL2VULKAN_TEST_UNVALIDATED=1
build=$(cargo test -p metal2vulkan-runtime --lib --no-run 2>&1)
status=$?
echo "$build" | tail -1
if (( status )); then
  echo "$build" | grep -E -A3 '^error' | head -40 >&2
  echo "构建失败，不跑（否则会跑到 target 里旧的测试二进制）" >&2
  exit 1
fi
# 测试二进制取 cargo 自己报的那个：target 里可能还有别的 checkout 编出的同名二进制。
exe=$(echo "$build" | sed -n 's/^ *Executable unittests src.lib\.rs (\(.*\))$/\1/p' | tail -1)
[[ -n $exe ]] || { echo "cargo 没报测试二进制的路径" >&2; exit 1; }
exe=$(cygpath -u "$exe")
out=${OUT:-$root/artifacts/tmp/m2v-device-tests}
rm -rf "$out"; mkdir -p "$out"
"$exe" --list "$@" 2>/dev/null | sed -n 's/: test$//p' > "$out/list.txt"
echo "$(wc -l < "$out/list.txt") 例"
one() {
  local exe=$1 out=$2 name=$3
  local log=$out/${name//::/__}.log
  if "$exe" --exact "$name" --nocapture --test-threads=1 > "$log" 2>&1; then
    if grep -q '^SKIPPED' "$log"; then echo "SKIPPED $name"; else echo "ok $name"; fi
  elif [[ $(grep -c 'panicked at' "$log") == 1 ]] &&
       grep -q '^Intel.*: the label .* ran on it twice in this test' "$log"; then
    echo "ok-dup $name"
  else
    echo "FAILED $name"
  fi
}
export -f one
xargs -P "${JOBS:-8}" -I{} bash -c 'one "$@"' _ "$exe" "$out" {} < "$out/list.txt" | sort > "$out/results.txt"
grep -v '^ok' "$out/results.txt"
n() { grep -c "^$1 " "$out/results.txt"; }
echo "ok $(n ok)，ok-dup $(n ok-dup)，SKIPPED $(n SKIPPED)，FAILED $(n FAILED)"
