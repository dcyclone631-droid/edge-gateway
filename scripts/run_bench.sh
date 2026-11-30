#!/usr/bin/env bash
# wrk 压测（阶段 6/7 用）：三轮并发取中位数，结果写入 docs/benchmark.md
#
# 用法: ./scripts/run_bench.sh [host:port] [时长]
set -uo pipefail

TARGET=${1:-127.0.0.1:8080}
DURATION=${2:-60s}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/logs/bench"
mkdir -p "$OUT"

if ! command -v wrk >/dev/null 2>&1; then
  echo "wrk 未安装：sudo snap install wrk 或源码编译" >&2
  exit 1
fi

for c in 16 64 128; do
  for round in 1 2 3; do
    echo "== 并发 $c / 第 $round 轮 =="
    wrk -t2 -c"$c" -d"$DURATION" --latency "http://$TARGET/api/latest" \
      | tee "$OUT/c${c}_r${round}.txt"
  done
done

echo "原始日志: $OUT"
echo "取三轮中位数填入 docs/benchmark.md；同机压测必须在报告中注明"
