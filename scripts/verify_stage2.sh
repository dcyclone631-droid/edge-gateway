#!/usr/bin/env bash
# 阶段 2 一键验证（VM 内运行）：共享内存 SPSC 队列
#
#   bash scripts/verify_stage2.sh
#
# 覆盖：
#   1. 构建 + ctest（crc16 / frame_parser / shm_ring）
#   2. 端到端：socat PTY -> sensor_proc 写队列 -> shm_dump 读队列，10 万帧零丢弃
#   3. 队列满：不起消费者，5 000 帧只进 1024，其余丢弃且采集不阻塞
#   4. 崩溃残留：kill -9 后同名重建能自愈，正常退出后 /dev/shm 无残留
#
# 退出码 = 失败项数
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage2-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row() { ROWS+=("$1|$2|$3|$4"); }
ok()  { printf '  \033[32m[ OK ]\033[0m %-24s 期望 %-30s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko()  { FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-24s 期望 %-30s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr() { printf '\n\033[1m%s\033[0m\n' "$*"; }

need() { command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }
need cmake; need g++; need socat; need python3

SOCAT_PID=""
SENSOR_PID=""
cleanup() {
  [ -n "$SENSOR_PID" ] && kill -KILL "$SENSOR_PID" 2>/dev/null
  [ -n "$SOCAT_PID" ] && kill -KILL "$SOCAT_PID" 2>/dev/null
}
trap cleanup EXIT INT TERM

field_num() { printf '%s\n' "$1" | tr ' ' '\n' | awk -F= -v k="$2" '$1==k{v=$2} END{printf "%d", v+0}'; }

start_ptys() {
  local log; log=$(mktemp)
  socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$log" &
  SOCAT_PID=$!
  local i n
  for i in $(seq 1 100); do
    n=$(grep -c '/dev/pts/' "$log" 2>/dev/null)
    [ "${n:-0}" -ge 2 ] && break
    sleep 0.05
  done
  SIM_PTY=$(grep -o '/dev/pts/[0-9]*' "$log" | sed -n 1p)
  SENSOR_PTY=$(grep -o '/dev/pts/[0-9]*' "$log" | sed -n 2p)
  rm -f "$log"
  [ -n "${SIM_PTY:-}" ] && [ -n "${SENSOR_PTY:-}" ]
}

stop_ptys() {
  [ -n "$SOCAT_PID" ] && kill "$SOCAT_PID" 2>/dev/null
  wait "$SOCAT_PID" 2>/dev/null
  SOCAT_PID=""
}

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败（见 cmake.log）"; exit 1
fi

for t in crc16 frame_parser shm_ring; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"
    tail -15 "$LOG_DIR/ctest-${t}.log"
  fi
done

# ---------------- 2. 端到端：10 万帧零丢弃 ----------------
hdr "2. 端到端：采集 -> 队列 -> 消费（10 万帧）"
BASE="stage2-e2e"
N=100000
if start_ptys; then
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$BASE" --stats-ms 3600000 \
      >"$LOG_DIR/e2e-sensor.log" 2>&1 &
  SENSOR_PID=$!
  for i in $(seq 1 100); do grep -q '已打开' "$LOG_DIR/e2e-sensor.log" 2>/dev/null && break; sleep 0.05; done
  for i in $(seq 1 100); do [ -e "/dev/shm/$BASE" ] && break; sleep 0.05; done

  if [ -e "/dev/shm/$BASE" ]; then
    ok "队列创建" "/dev/shm/$BASE 存在" "存在"
  else
    ko "队列创建" "/dev/shm/$BASE 存在" "未创建"
  fi

  "$BUILD/shm_dump" --shm "$BASE" --count "$N" --idle-ms 3000 >"$LOG_DIR/e2e-dump.log" 2>&1 &
  DUMP_PID=$!
  sleep 0.2

  # --heartbeat-every 0：这一轮只发 TYPE_DATA。心跳帧按协议不进队列（protocol.md 6.1），
  # 混进来会让 got/gaps 少 N/100，看起来像丢帧。
  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --mode normal --count "$N" \
      --rate 20000 --heartbeat-every 0 >"$LOG_DIR/e2e-sim.log" 2>&1

  for i in $(seq 1 100); do kill -0 "$DUMP_PID" 2>/dev/null || break; sleep 0.1; done
  wait "$DUMP_PID" 2>/dev/null

  dump_line=$(grep -a '^\[dump\] got=' "$LOG_DIR/e2e-dump.log" | tail -1)
  got=$(field_num "$dump_line" got)
  gaps=$(field_num "$dump_line" gaps)
  dropped=$(field_num "$dump_line" dropped)

  if [ "$got" -eq "$N" ] && [ "$gaps" -eq 0 ] && [ "$dropped" -eq 0 ]; then
    ok "消费 10 万帧" "got=100000 gaps=0 dropped=0" "got=$got gaps=$gaps dropped=$dropped"
  else
    ko "消费 10 万帧" "got=100000 gaps=0 dropped=0" "got=$got gaps=$gaps dropped=$dropped"
  fi

  kill -TERM "$SENSOR_PID" 2>/dev/null
  wait "$SENSOR_PID" 2>/dev/null
  SENSOR_PID=""
  stop_ptys

  if [ ! -e "/dev/shm/$BASE" ]; then
    ok "生产者退出清理" "/dev/shm/$BASE 已删除" "已删除"
  else
    ko "生产者退出清理" "/dev/shm/$BASE 已删除" "仍残留"
    rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
  fi
else
  ko "PTY 创建" "socat 可用" "失败"
fi

# ---------------- 3. 队列满：丢新帧、不阻塞采集 ----------------
hdr "3. 队列满（无消费者，5 000 帧）"
BASE="stage2-full"
N=5000
CAP=1024
if start_ptys; then
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$BASE" --stats-ms 3600000 \
      >"$LOG_DIR/full-sensor.log" 2>&1 &
  SENSOR_PID=$!
  for i in $(seq 1 100); do grep -q '已打开' "$LOG_DIR/full-sensor.log" 2>/dev/null && break; sleep 0.05; done
  sleep 0.1

  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --mode normal --count "$N" \
      --rate 20000 --heartbeat-every 0 >"$LOG_DIR/full-sim.log" 2>&1
  sleep 0.5
  kill -TERM "$SENSOR_PID" 2>/dev/null
  wait "$SENSOR_PID" 2>/dev/null
  SENSOR_PID=""
  stop_ptys

  line=$(grep -a '^\[stats\]' "$LOG_DIR/full-sensor.log" | tail -1)
  put=$(field_num "$line" shm_put)
  drop=$(field_num "$line" shm_drop)
  if [ "$put" -eq "$CAP" ] && [ "$drop" -eq $((N - CAP)) ]; then
    ok "满队列丢新帧" "put=1024 drop=3976" "put=$put drop=$drop"
  else
    ko "满队列丢新帧" "put=1024 drop=3976" "put=$put drop=$drop"
  fi
  rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
else
  ko "PTY 创建" "socat 可用" "失败"
fi

# ---------------- 4. 崩溃残留自愈 ----------------
hdr "4. 崩溃残留（kill -9）后同名重建"
BASE="stage2-crash"
SENTINEL="/tmp/stage2-crash.pid"
if start_ptys; then
  setsid "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$BASE" --stats-ms 3600000 \
      >"$LOG_DIR/crash-sensor.log" 2>&1 &
  CH=$!
  SENSOR_PID=$CH
  for i in $(seq 1 100); do [ -e "/dev/shm/$BASE" ] && break; sleep 0.05; done
  kill -KILL "$CH" 2>/dev/null
  wait "$CH" 2>/dev/null
  SENSOR_PID=""

  if [ -e "/dev/shm/$BASE" ]; then
    ok "崩溃后残留" "残留存在（预期）" "存在"
  else
    ko "崩溃后残留" "残留存在（预期）" "未残留，用例无意义"
  fi

  # 同名重建：create() 内部会先 cleanup_stale
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$BASE" --stats-ms 3600000 \
      >"$LOG_DIR/crash2-sensor.log" 2>&1 &
  SENSOR_PID=$!
  sleep 0.4
  if kill -0 "$SENSOR_PID" 2>/dev/null && grep -q '已打开' "$LOG_DIR/crash2-sensor.log"; then
    ok "同名重建" "启动成功" "启动成功"
  else
    ko "同名重建" "启动成功" "启动失败"
  fi
  kill -TERM "$SENSOR_PID" 2>/dev/null
  wait "$SENSOR_PID" 2>/dev/null
  SENSOR_PID=""
  stop_ptys
  rm -f "$SENTINEL"
  if [ ! -e "/dev/shm/$BASE" ]; then
    ok "重建后正常退出清理" "无残留" "无残留"
  else
    ko "重建后正常退出清理" "无残留" "仍残留"
    rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
  fi
else
  ko "PTY 创建" "socat 可用" "失败"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 2 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)"
  echo "- 原始日志：$LOG_DIR"
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do
    IFS='|' read -r a b c d <<<"$r"
    echo "| $a | $b | $c | $d |"
  done
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 2 验收通过\033[0m\n' || printf '\033[31m有失败项：%s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
