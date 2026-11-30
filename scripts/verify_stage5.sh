#!/usr/bin/env bash
# 阶段 5 一键验证：固定线程池 + eventfd 回投 + 每连接单在途 + 背压
#
#   bash scripts/verify_stage5.sh
# 退出码 = 失败项数
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage5-$(date +%Y%m%d-%H%M%S)"
PORT=${PORT:-18095}
BP_PORT=${BP_PORT:-18096}
BASE="stage5-e2e"
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row(){ ROWS+=("$1|$2|$3|$4"); }
ok(){ printf '  \033[32m[ OK ]\033[0m %-30s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko(){ FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-30s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$*"; }
need(){ command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }
need cmake; need g++; need python3

GW_PID=""; GW2_PID=""; SENSOR_PID=""; SOCAT_PID=""; LOAD_PID=""
cleanup(){
  [ -n "$LOAD_PID" ] && kill -KILL "$LOAD_PID" 2>/dev/null
  [ -n "$GW_PID" ] && kill -KILL "$GW_PID" 2>/dev/null
  [ -n "$GW2_PID" ] && kill -KILL "$GW2_PID" 2>/dev/null
  [ -n "$SENSOR_PID" ] && kill -KILL "$SENSOR_PID" 2>/dev/null
  [ -n "$SOCAT_PID" ] && kill -KILL "$SOCAT_PID" 2>/dev/null
}
trap cleanup EXIT INT TERM

rss_kb(){ awk '/VmRSS/{print $2}' "/proc/$1/status" 2>/dev/null || echo 0; }

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败"; tail -15 "$LOG_DIR/cmake.log"; exit 1
fi
for t in crc16 router frame_parser shm_ring event_loop http_parser partial_write thread_pool; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"; tail -12 "$LOG_DIR/ctest-${t}.log"
  fi
done
CASES=""
for t in crc16 router frame_parser shm_ring event_loop http_parser partial_write thread_pool; do
  c=$("$BUILD/test_$t" 2>/dev/null | sed -n 's/.*: \([0-9]*\) checks OK/\1/p')
  CASES="${CASES}${c:-?}/"
done
echo "  单测用例数：${CASES%/}"

# ---------------- 2. 造数据：sensor -> shm ----------------
hdr "2. 启动采集链路（socat + sensor_proc + 模拟器）"
SOCAT_LOG=$(mktemp)
socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$SOCAT_LOG" &
SOCAT_PID=$!
for i in $(seq 1 100); do
  n=$(grep -c '/dev/pts/' "$SOCAT_LOG" 2>/dev/null); [ "${n:-0}" -ge 2 ] && break; sleep 0.05
done
SIM_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 1p)
SENSOR_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 2p)
rm -f "$SOCAT_LOG"

if [ -n "${SIM_PTY:-}" ] && [ -n "${SENSOR_PTY:-}" ]; then
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$BASE" --stats-ms 3600000 \
      >"$LOG_DIR/sensor.log" 2>&1 &
  SENSOR_PID=$!
  for i in $(seq 1 100); do [ -e "/dev/shm/$BASE" ] && break; sleep 0.05; done
  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --mode normal --count 2000 \
      --rate 8000 >"$LOG_DIR/sim.log" 2>&1
  sleep 0.3
  ok "采集链路" "队列有数据" "已生成 2000 帧"
else
  ko "采集链路" "PTY 可用" "socat 失败"
fi

# ---------------- 3. 主网关：2 线程 + 有界队列 ----------------
hdr "3. 主网关（--threads 2 --queue 512，接共享内存）"
"$BUILD/gateway_proc" --port "$PORT" --shm "$BASE" --threads 2 --queue 512 --stats-ms 2000 \
    >"$LOG_DIR/gw.out" 2>"$LOG_DIR/gw.err" &
GW_PID=$!
for i in $(seq 1 100); do grep -q '监听' "$LOG_DIR/gw.err" 2>/dev/null && break; sleep 0.05; done
if grep -q '线程池 threads=2 queue=512' "$LOG_DIR/gw.err"; then
  ok "线程池启动参数" "threads=2 queue=512" "threads=2 queue=512"
else
  ko "线程池启动参数" "threads=2 queue=512" "$(head -3 "$LOG_DIR/gw.err" | tr '\n' ' ')"
fi
if grep -q '已挂载队列' "$LOG_DIR/gw.err"; then
  ok "挂载队列" "成功" "成功"
else
  ko "挂载队列" "成功" "$(head -2 "$LOG_DIR/gw.err" | tr '\n' ' ')"
fi

# ---------------- 4. 背压网关：小 sndbuf + 单线程 ----------------
hdr "4. 背压网关（--no-shm --sndbuf 8192 --threads 1 --queue 64）"
"$BUILD/gateway_proc" --port "$BP_PORT" --no-shm --sndbuf 8192 --threads 1 --queue 64 \
    --stats-ms 2000 >"$LOG_DIR/gw2.out" 2>"$LOG_DIR/gw2.err" &
GW2_PID=$!
for i in $(seq 1 100); do grep -q '监听' "$LOG_DIR/gw2.err" 2>/dev/null && break; sleep 0.05; done
if grep -q '已禁用共享内存' "$LOG_DIR/gw2.err"; then
  ok "背压网关就绪" "no-shm 已启用" "no-shm 已启用"
else
  ko "背压网关就绪" "no-shm 已启用" "$(head -2 "$LOG_DIR/gw2.err" | tr '\n' ' ')"
fi

# ---------------- 5. 功能与并发 ----------------
hdr "5. 阶段 5 检查（并发 / 流水线 / 背压）"
python3 "$ROOT/tools/check_stage5.py" --port "$PORT" --bp-port "$BP_PORT" \
    >"$LOG_DIR/check.log" 2>&1
RC=$?
grep -E '\[(PASS|FAIL)\]' "$LOG_DIR/check.log" | sed -e 's/^/  /'
if [ "$RC" -eq 0 ]; then ok "check_stage5.py" "全部 PASS" "全部 PASS"
else ko "check_stage5.py" "全部 PASS" "失败 ${RC} 项"; fi

# ---------------- 6. 停机：带负载 + 限时退出 ----------------
hdr "6. 带负载 SIGTERM（64 连接 × 20 个在途请求）"
python3 - "$PORT" >"$LOG_DIR/load.log" 2>&1 <<'PY' &
import socket, sys, time
port = int(sys.argv[1])
socks = []
for _ in range(64):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
        s.sendall(b"GET /api/stats HTTP/1.1\r\nHost: x\r\n\r\n" * 20)
        socks.append(s)
    except OSError:
        pass
time.sleep(8)
PY
LOAD_PID=$!
sleep 1.5

RSS_GW=$(rss_kb "$GW_PID")
T0=$(date +%s%N)
kill -TERM "$GW_PID" 2>/dev/null
for i in $(seq 1 200); do kill -0 "$GW_PID" 2>/dev/null || break; sleep 0.05; done
T1=$(date +%s%N)
EXIT_MS=$(( (T1 - T0) / 1000000 ))
if kill -0 "$GW_PID" 2>/dev/null; then
  ko "SIGTERM 退出" "≤2s" "仍存活"; kill -KILL "$GW_PID" 2>/dev/null
else
  wait "$GW_PID" 2>/dev/null; RC3=$?
  GW_PID=""
  if [ "$RC3" -eq 0 ]; then ok "SIGTERM 退出码" "0" "0"; else ko "SIGTERM 退出码" "0" "$RC3"; fi
  if [ "$EXIT_MS" -le 2000 ]; then ok "SIGTERM 退出耗时" "≤2000ms" "${EXIT_MS}ms"
  else ko "SIGTERM 退出耗时" "≤2000ms" "${EXIT_MS}ms"; fi
fi
kill -KILL "$LOAD_PID" 2>/dev/null; wait "$LOAD_PID" 2>/dev/null; LOAD_PID=""

POOL_LINE=$(grep -a '线程池停止' "$LOG_DIR/gw.err" | tail -1)
echo "  $POOL_LINE"
if printf '%s' "$POOL_LINE" | grep -q 'clean=1'; then
  ok "线程池限时退出" "clean=1" "clean=1"
else
  ko "线程池限时退出" "clean=1" "$(printf '%s' "$POOL_LINE" | tail -c 60)"
fi
if printf '%s' "$POOL_LINE" | grep -q 'abandoned=0'; then
  ok "队列无丢弃残留" "abandoned=0" "abandoned=0"
else
  ko "队列无丢弃残留" "abandoned=0" "$(printf '%s' "$POOL_LINE" | tail -c 40)"
fi

FINAL=$(grep -a '\[gateway\](final)' "$LOG_DIR/gw.out" | tail -1)
echo "  $FINAL"
REQ=$(printf '%s\n' "$FINAL" | tr ' ' '\n' | awk -F= '$1=="requests"{print $2}')
INFLIGHT=$(printf '%s\n' "$FINAL" | tr ' ' '\n' | awk -F= '$1=="inflight"{print $2}')
[ "${REQ:-0}" -gt 1000 ] && ok "请求计数" "> 1000" "requests=$REQ" || ko "请求计数" "> 1000" "requests=${REQ:-0}"
[ "${INFLIGHT:-1}" -eq 0 ] && ok "退出时无在途" "inflight=0" "inflight=0" || ko "退出时无在途" "inflight=0" "inflight=${INFLIGHT:-?}"

if [ "${RSS_GW:-0}" -lt 204800 ]; then ok "网关 RSS（带载）" "< 200 MB" "$((RSS_GW / 1024)) MB"
else ko "网关 RSS（带载）" "< 200 MB" "$((RSS_GW / 1024)) MB"; fi

kill -TERM "$GW2_PID" 2>/dev/null; wait "$GW2_PID" 2>/dev/null; GW2_PID=""
GW2_FINAL=$(grep -a '\[gateway\](final)' "$LOG_DIR/gw2.out" | tail -1)
echo "  $GW2_FINAL"
BP=$(printf '%s\n' "$GW2_FINAL" | tr ' ' '\n' | awk -F= '$1=="backpressure"{print $2}')
PAUSE_N=${BP%%/*}
if [ "${PAUSE_N:-0}" -gt 0 ]; then ok "背压暂停/恢复次数" "pause > 0" "pause/resume=$BP"
else ko "背压暂停/恢复次数" "pause > 0" "pause/resume=${BP:-?}"; fi

# ---------------- 7. 资源清理 ----------------
hdr "7. 资源回收"
kill -TERM "$SENSOR_PID" 2>/dev/null; wait "$SENSOR_PID" 2>/dev/null; SENSOR_PID=""
kill "$SOCAT_PID" 2>/dev/null; wait "$SOCAT_PID" 2>/dev/null; SOCAT_PID=""
if [ ! -e "/dev/shm/$BASE" ]; then
  ok "共享内存清理" "无残留" "无残留"
else
  ko "共享内存清理" "无残留" "仍残留"; rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 5 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)"
  echo "- 原始日志：$LOG_DIR"
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do IFS='|' read -r a b c d <<<"$r"; echo "| $a | $b | $c | $d |"; done
  echo
  echo "## check_stage5.py 明细"
  echo '```'
  sed -e 's/\x1b\[[0-9;]*m//g' "$LOG_DIR/check.log"
  echo '```'
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 5 验收通过\033[0m\n' || printf '\033[31m有失败项：%s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
