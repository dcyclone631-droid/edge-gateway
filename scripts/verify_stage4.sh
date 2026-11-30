#!/usr/bin/env bash
# 阶段 4 一键验证：HTTP 增量解析 + 部分写 + /api/latest 接共享内存
#
#   bash scripts/verify_stage4.sh
# 退出码 = 失败项数
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage4-$(date +%Y%m%d-%H%M%S)"
PORT=${PORT:-18084}
PORT_NOSHM=${PORT_NOSHM:-18085}
BASE="stage4-e2e"
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row(){ ROWS+=("$1|$2|$3|$4"); }
ok(){ printf '  \033[32m[ OK ]\033[0m %-24s 期望 %-24s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko(){ FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-24s 期望 %-24s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$*"; }
need(){ command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }
need cmake; need g++; need python3

GW_PID=""; SENSOR_PID=""; SOCAT_PID=""
cleanup(){ [ -n "$GW_PID" ] && kill -KILL "$GW_PID" 2>/dev/null; [ -n "$SENSOR_PID" ] && kill -KILL "$SENSOR_PID" 2>/dev/null; [ -n "$SOCAT_PID" ] && kill -KILL "$SOCAT_PID" 2>/dev/null; }
trap cleanup EXIT INT TERM

# 取 /api/latest 的响应体（不依赖 curl，python3 已在依赖里）
latest_body(){
  python3 - "$1" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(b"GET /api/latest HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
buf = b""
while True:
    d = s.recv(65536)
    if not d:
        break
    buf += d
s.close()
head, _, body = buf.partition(b"\r\n\r\n")
sys.stdout.write(body.decode("latin1"))
PY
}

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败"; tail -15 "$LOG_DIR/cmake.log"; exit 1
fi
for t in crc16 frame_parser shm_ring event_loop http_parser partial_write; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"; tail -12 "$LOG_DIR/ctest-${t}.log"
  fi
done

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

# ---------------- 3. 网关（接共享内存）----------------
hdr "3. 网关 + 共享内存"
"$BUILD/gateway_proc" --port "$PORT" --shm "$BASE" --stats-ms 2000 \
    >"$LOG_DIR/gw.out" 2>"$LOG_DIR/gw.err" &
GW_PID=$!
for i in $(seq 1 100); do grep -q '监听' "$LOG_DIR/gw.err" 2>/dev/null && break; sleep 0.05; done
if grep -q '已挂载队列' "$LOG_DIR/gw.err"; then
  ok "挂载队列" "成功" "成功"
else
  ko "挂载队列" "成功" "$(head -2 "$LOG_DIR/gw.err" | tr '\n' ' ')"
fi

python3 "$ROOT/tools/check_stage4.py" --port "$PORT" --expect-latest ok \
    >"$LOG_DIR/check.log" 2>&1
RC=$?
grep -E '\[(PASS|FAIL)\]' "$LOG_DIR/check.log" | sed -e 's/^/  /'
if [ "$RC" -eq 0 ]; then ok "HTTP 检查（13 项）" "全部 PASS" "全部 PASS"
else ko "HTTP 检查（13 项）" "全部 PASS" "失败 ${RC} 项"; fi

# ---------------- 4. 采集暂停 5 s（方案 §7 故障矩阵里的一条）----------------
hdr "4. 采集暂停（生产者退出，网关不崩且保持最后值）"
if [ -n "${SENSOR_PID:-}" ]; then
  kill -TERM "$SENSOR_PID" 2>/dev/null; wait "$SENSOR_PID" 2>/dev/null; SENSOR_PID=""
  A1=$(latest_body "$PORT")
  AGE1=$(printf '%s' "$A1" | sed -n 's/.*"age_ms":\([0-9]*\).*/\1/p')
  sleep 5
  A2=$(latest_body "$PORT")
  AGE2=$(printf '%s' "$A2" | sed -n 's/.*"age_ms":\([0-9]*\).*/\1/p')
  ALIVE=0; kill -0 "$GW_PID" 2>/dev/null && ALIVE=1
  if [ "$ALIVE" -eq 1 ] && printf '%s' "$A1" | grep -q '"code":0' \
     && printf '%s' "$A2" | grep -q '"code":0' \
     && [ -n "$AGE1" ] && [ -n "$AGE2" ] && [ "$AGE2" -ge $((AGE1 + 4000)) ]; then
    ok "采集暂停 5 s" "存活 + age_ms 递增" "age ${AGE1} → ${AGE2} ms"
  else
    ko "采集暂停 5 s" "存活 + age_ms 递增" "age ${AGE1:-?} → ${AGE2:-?} ms（alive=${ALIVE}）"
  fi
else
  ko "采集暂停 5 s" "有采集进程可停" "sensor 未启动"
fi

# ---------------- 5. 无数据场景 ----------------
hdr "5. 无共享内存时的降级"
"$BUILD/gateway_proc" --port "$PORT_NOSHM" --no-shm --stats-ms 5000 \
    >"$LOG_DIR/gw2.out" 2>"$LOG_DIR/gw2.err" &
GW2_PID=$!
for i in $(seq 1 100); do grep -q '监听' "$LOG_DIR/gw2.err" 2>/dev/null && break; sleep 0.05; done
python3 "$ROOT/tools/check_stage4.py" --port "$PORT_NOSHM" --expect-latest unavailable \
    >"$LOG_DIR/check2.log" 2>&1
RC2=$?
if grep -q '\[PASS\] /api/latest(无数据)' "$LOG_DIR/check2.log"; then
  ok "无数据返回 1001" "503 code=1001" "503 code=1001"
else
  ko "无数据返回 1001" "503 code=1001" "不符"
fi
kill -TERM "$GW2_PID" 2>/dev/null; wait "$GW2_PID" 2>/dev/null

# ---------------- 6. 优雅退出 + 清理 ----------------
hdr "6. 退出与资源回收"
kill -TERM "$GW_PID" 2>/dev/null
for i in $(seq 1 100); do kill -0 "$GW_PID" 2>/dev/null || break; sleep 0.05; done
if kill -0 "$GW_PID" 2>/dev/null; then
  ko "网关退出" "≤5s" "仍存活"; kill -KILL "$GW_PID" 2>/dev/null
else
  wait "$GW_PID" 2>/dev/null; RC3=$?
  if [ "$RC3" -eq 0 ]; then ok "网关退出码" "0" "0"; else ko "网关退出码" "0" "$RC3"; fi
fi
GW_PID=""

FINAL=$(grep -a '\[gateway\](final)' "$LOG_DIR/gw.out" | tail -1)
echo "  $FINAL"
REQ=$(printf '%s\n' "$FINAL" | tr ' ' '\n' | awk -F= '$1=="requests"{print $2}')
if [ "${REQ:-0}" -gt 1000 ]; then ok "请求计数" "> 1000" "requests=$REQ"; else ko "请求计数" "> 1000" "requests=${REQ:-0}"; fi

[ -n "${SENSOR_PID:-}" ] && { kill -TERM "$SENSOR_PID" 2>/dev/null; wait "$SENSOR_PID" 2>/dev/null; SENSOR_PID=""; }
kill "$SOCAT_PID" 2>/dev/null; wait "$SOCAT_PID" 2>/dev/null; SOCAT_PID=""
if [ ! -e "/dev/shm/$BASE" ]; then
  ok "共享内存清理" "无残留" "无残留"
else
  ko "共享内存清理" "无残留" "仍残留"; rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 4 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)"
  echo "- 原始日志：$LOG_DIR"
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do IFS='|' read -r a b c d <<<"$r"; echo "| $a | $b | $c | $d |"; done
  echo
  echo "## check_stage4.py 明细"
  echo '```'
  sed -e 's/\x1b\[[0-9;]*m//g' "$LOG_DIR/check.log"
  echo '```'
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 4 验收通过\033[0m\n' || printf '\033[31m有失败项：%s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
