#!/usr/bin/env bash
# 采样脚本骨架：24 h 长稳期间每 60 s 记录一次（阶段 8 补全字段与轮转）
#
# 用法: ./tools/sample_stats.sh <pid> [间隔秒] >> logs/soak-samples.log
set -u

PID=${1:?用法: sample_stats.sh <pid> [间隔秒]}
INTERVAL=${2:-60}

if [ ! -d "/proc/$PID" ]; then
  echo "进程 $PID 不存在" >&2
  exit 1
fi

while [ -d "/proc/$PID" ]; do
  ts=$(date +%s)
  rss=$(awk '/^VmRSS:/{print $2}' "/proc/$PID/status" 2>/dev/null)
  fds=$(ls "/proc/$PID/fd" 2>/dev/null | wc -l)
  thr=$(awk '/^Threads:/{print $2}' "/proc/$PID/status" 2>/dev/null)
  cpu=$(awk '{print $14+$15}' "/proc/$PID/stat" 2>/dev/null)
  # TODO(阶段8): 补 request_total / error_total（从 /api/stats 取）
  echo "$ts pid=$PID rss_kb=${rss:-0} fd=${fds:-0} threads=${thr:-0} cpu_ticks=${cpu:-0}"
  sleep "$INTERVAL"
done
