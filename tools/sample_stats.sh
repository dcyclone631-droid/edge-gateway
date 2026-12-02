#!/usr/bin/env bash
# 旧版手工采样器：仅记录进程资源，供现场排查使用；正式长稳由 tools/soak.py 采样。
# 请求与错误计数有意不在此采集，避免与 soak.py 的 /api/stats 起止对账形成第二套口径。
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
  # 请求与错误计数不在此采集：正式口径见 tools/soak.py 的 /api/stats 起止对账
  echo "$ts pid=$PID rss_kb=${rss:-0} fd=${fds:-0} threads=${thr:-0} cpu_ticks=${cpu:-0}"
  sleep "$INTERVAL"
done
