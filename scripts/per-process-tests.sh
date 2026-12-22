#!/usr/bin/env bash
# 把一个 Rust 测试二进制里的用例逐进程跑（上游用 nextest 一例一进程；cargo test 同进程并发时，
# 读写进程全局状态的用例会互相干扰而失败）。
# 用法：scripts/per-process-tests.sh <测试二进制> <日志目录> [过滤串…]
#   环境：JOBS 并行数（默认 8）；CARGO_MANIFEST_DIR 等由调用者按需设。
# 结果：<日志目录>/results.txt 每例一行 ok/FAILED，失败的日志在 <日志目录>/<用例名>.log。
set -u
exe=$1 out=$2; shift 2
rm -rf "$out"; mkdir -p "$out"
"$exe" --list "$@" 2>/dev/null | sed -n 's/: test$//p' > "$out/list.txt"
echo "$(wc -l < "$out/list.txt") 例"
one() {
  local exe=$1 out=$2 name=$3
  local log=$out/${name//::/__}.log
  if "$exe" --exact "$name" --nocapture --test-threads=1 > "$log" 2>&1; then
    echo "ok $name"; rm -f "$log"
  else
    echo "FAILED $name"
  fi
}
export -f one
xargs -P "${JOBS:-8}" -I{} bash -c 'one "$@"' _ "$exe" "$out" {} < "$out/list.txt" | sort > "$out/results.txt"
grep -v '^ok' "$out/results.txt"
echo "ok $(grep -c '^ok ' "$out/results.txt")，FAILED $(grep -c '^FAILED ' "$out/results.txt")"
