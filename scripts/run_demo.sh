#!/usr/bin/env bash
# 一键演示：socat 造 PTY -> 模拟器写帧 -> sensor_proc 解析 -> 共享内存 -> gateway_proc -> curl 三个接口
#
# 用法：bash scripts/run_demo.sh [帧数] [端口]
#   帧数默认 300，端口默认 8080。
# 退出码：0 = 三个接口都返回 200；非 0 = 失败项数。
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
LOG="$ROOT/logs"
FRAMES=${1:-300}
PORT=${2:-8080}
SHM="edge-demo-$$"
mkdir -p "$LOG"

FAIL=0
ok()  { printf '  \033[32m[ OK ]\033[0m %s\n' "$1"; }
bad() { printf '  \033[31m[FAIL]\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
  for p in ${SIM_PID:-} ${SENSOR_PID:-} ${GW_PID:-} ${SOCAT_PID:-}; do
    kill "$p" 2>/dev/null
  done
  wait 2>/dev/null
  rm -f "/dev/shm/$SHM" "/dev/shm/sem.$SHM" 2>/dev/null
}
trap cleanup EXIT

echo "== 1. 构建 =="
cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null || exit 1
cmake --build "$BUILD" >/dev/null || exit 1
ok "构建完成"

echo "== 2. 创建 PTY =="
SOCAT_LOG="$LOG/socat.log"
socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$SOCAT_LOG" &
SOCAT_PID=$!
for _ in $(seq 1 30); do
  [ "$(grep -c '/dev/pts/' "$SOCAT_LOG" 2>/dev/null || echo 0)" -ge 2 ] && break
  sleep 0.1
done
SIM_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 1p)
SENSOR_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 2p)
if [ -n "${SIM_PTY:-}" ] && [ -n "${SENSOR_PTY:-}" ]; then
  ok "PTY 就绪（模拟器 $SIM_PTY <-> 采集 $SENSOR_PTY）"
else
  bad "PTY 创建失败"; exit "$FAIL"
fi

echo "== 3. 启动采集进程与网关（生产者先建队列，消费者后挂载）=="
# 顺序不能反：sensor_proc 用 create()（会先 cleanup_stale 再新建），如果网关先挂上，
# 它映射的是即将被 unlink 的旧队列 -> 生产者写新队列、消费者读旧队列，frames_ok 恒为 0。
"$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$SHM" \
    >"$LOG/demo-sensor.log" 2>&1 &
SENSOR_PID=$!
for _ in $(seq 1 30); do
  [ -e "/dev/shm/$SHM" ] && break
  sleep 0.1
done
if [ -e "/dev/shm/$SHM" ]; then ok "采集进程已创建队列 $SHM"; else bad "队列未创建"; exit "$FAIL"; fi

"$BUILD/gateway_proc" --port "$PORT" --shm "$SHM" --stats-ms 3600000 \
    >"$LOG/demo-gateway.log" 2>&1 &
GW_PID=$!

ready=0
for _ in $(seq 1 50); do
  if grep -q "监听" "$LOG/demo-gateway.log" 2>/dev/null; then ready=1; break; fi
  sleep 0.1
done
if [ "$ready" = 1 ]; then ok "网关监听 :$PORT"; else bad "网关未监听"; exit "$FAIL"; fi
if kill -0 "$SENSOR_PID" 2>/dev/null; then ok "采集进程存活"; else bad "采集进程已退出"; fi

echo "== 4. 喂 $FRAMES 帧 =="
if python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --rate 100 --count "$FRAMES" \
    >"$LOG/demo-sim.log" 2>&1; then
  ok "模拟器写完 $FRAMES 帧"
else
  bad "模拟器失败"
fi
sleep 1.0   # 等最后一批被解析并入队（实测 0.3 s 即稳定，留余量）

echo "== 5. curl 三个接口（README 联调命令的实测） =="
code_health=$(curl -s -o "$LOG/demo-health.json" -w '%{http_code}' "http://127.0.0.1:$PORT/health")
code_latest=$(curl -s -o "$LOG/demo-latest.json" -w '%{http_code}' "http://127.0.0.1:$PORT/api/latest")
code_stats=$(curl -s -o "$LOG/demo-stats.json"  -w '%{http_code}' "http://127.0.0.1:$PORT/api/stats")
printf '  /health      HTTP %s  %s\n' "$code_health" "$(head -c 90 "$LOG/demo-health.json")"
printf '  /api/latest  HTTP %s  %s\n' "$code_latest" "$(head -c 120 "$LOG/demo-latest.json")"
printf '  /api/stats   HTTP %s  %s\n' "$code_stats"  "$(head -c 120 "$LOG/demo-stats.json")"
[ "$code_health" = 200 ] && ok "/health 200" || bad "/health 返回 $code_health"
[ "$code_latest" = 200 ] && ok "/api/latest 200" || bad "/api/latest 返回 $code_latest"
[ "$code_stats" = 200 ]  && ok "/api/stats 200"  || bad "/api/stats 返回 $code_stats"

# 心跳帧不入队列：sensor_sim 默认每 100 帧的最后一个 seq 是心跳（LEN=0），
# 所以 DATA 帧 = 总帧数 − 心跳数，frames_ok 与快照 seq 都按这个口径，不是丢帧。
# 心跳数 = 每 100 帧 1 个（与 tools/sensor_sim.py 的 heartbeat_every 默认值 100 一致）
HB=$(( FRAMES / 100 ))
EXPECT_DATA=$(( FRAMES - HB ))
echo "  口径：$FRAMES 帧中有 $HB 个心跳（seq % 100 == 99，LEN=0 不进队列）→ 预期 DATA $EXPECT_DATA 帧"

frames_ok=0
for _ in 1 2 3 4; do
  frames_ok=$(grep -o '"frames_ok":[0-9]*' "$LOG/demo-stats.json" 2>/dev/null | cut -d: -f2)
  [ "${frames_ok:-0}" = "$EXPECT_DATA" ] && break
  sleep 0.5
  curl -s -o "$LOG/demo-stats.json" "http://127.0.0.1:$PORT/api/stats"
done
if [ "${frames_ok:-0}" = "$EXPECT_DATA" ]; then
  ok "frames_ok=$frames_ok = $FRAMES − $HB 心跳"
else
  bad "frames_ok=$frames_ok，预期 $EXPECT_DATA（= $FRAMES − $HB 心跳）；差 $((EXPECT_DATA - ${frames_ok:-0}))"
fi

latest_seq=$(grep -o '"seq":[0-9]*' "$LOG/demo-latest.json" 2>/dev/null | head -1 | cut -d: -f2)
if [ -n "${latest_seq:-}" ] && [ "$latest_seq" -lt "$FRAMES" ]; then
  ok "快照 seq=$latest_seq（< $FRAMES，最后一个 DATA 帧）"
else
  bad "快照 seq=${latest_seq:-无}（期望 < $FRAMES）"
fi

echo
if [ "$FAIL" -eq 0 ]; then
  printf '\033[32m演示通过：PTY -> sensor_proc -> 共享内存 -> HTTP 全链路可用\033[0m\n'
  echo "日志：$LOG/demo-*.log / demo-*.json"
else
  printf '\033[31m失败 %d 项，日志见 %s/demo-*\033[0m\n' "$FAIL" "$LOG"
fi
exit "$FAIL"
