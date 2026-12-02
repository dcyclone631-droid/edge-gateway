#!/usr/bin/env bash
# 阶段 8 长稳编排（阶段 3 的 1800 s FD 门槛也用它）
#
# 用法：bash scripts/run_soak.sh [秒数] [并发] [pipeline] [端口]
#   bash scripts/run_soak.sh 1800                # 30 min：阶段 3 的 1800 s FD 档
#   bash scripts/run_soak.sh 86400 64 8 18120    # 24 h：阶段 8
#
# 环境变量：
#   MODE=pool|inline      执行模式（默认 pool；长稳测的是要上线的那条路径）
#   NO_SHM=1              不起 sensor_proc，网关用 --no-shm（只测 HTTP 路径）
#   PROGRESS=60           loadgen 窗口输出间隔（秒），0 = 只在结束时汇总
#   INTERVAL=10           采样间隔（秒）
#   RSS_MAX_GROWTH=32768  RSS 涨幅阈值（KB），24 h 尺度默认放宽到 32 MB
#   FRAME_HZ=200          全链路帧率
#
# 24 h 要这么起（脱离 ssh，断开不影响）：
#   setsid bash scripts/run_soak.sh 86400 64 8 </dev/null >/tmp/soak-launch.log 2>&1 &
#   然后 tail -f logs/soak-<时间戳>/load.txt 看窗口进度
#
# 退出码 = 失败项数（0 才算过）。
set -uo pipefail

SECS=${1:-1800}
CONNS=${2:-64}
PIPE=${3:-8}
PORT=${4:-18120}
MODE=${MODE:-pool}
NO_SHM=${NO_SHM:-0}
PROGRESS=${PROGRESS:-60}
INTERVAL=${INTERVAL:-10}
RSS_MAX_GROWTH=${RSS_MAX_GROWTH:-32768}
FRAME_HZ=${FRAME_HZ:-200}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
TS=$(date +%Y%m%d-%H%M%S)
LOG="$ROOT/logs/soak-$TS"
SHM="edge-soak-$$"          # 每次独立命名，避免与残留队列互相踩
GWMODE=""
[ "$MODE" = "inline" ] && GWMODE="--inline"
mkdir -p "$LOG"

FAIL=0
ok()  { printf '  \033[32m[ OK ]\033[0m %s\n' "$1" | tee -a "$LOG/summary.txt"; }
bad() { printf '  \033[31m[FAIL]\033[0m %s\n' "$1" | tee -a "$LOG/summary.txt"; FAIL=$((FAIL + 1)); }

cleanup() {
  for p in ${HEALTH_PID:-} ${SOAK_PID:-} ${LOAD_PID:-} ${SIM_PID:-} ${SENSOR_PID:-} ${SOCAT_PID:-}; do
    kill "$p" 2>/dev/null
  done
  [ -n "${GW_PID:-}" ] && kill -TERM "$GW_PID" 2>/dev/null
  wait 2>/dev/null
  rm -f "/dev/shm/$SHM" "/dev/shm/sem.$SHM" 2>/dev/null
}
trap cleanup EXIT INT TERM

{
  echo "长稳：${SECS}s（$(awk -v s="$SECS" 'BEGIN{printf "%.1f", s/3600}') h）"
  echo "  模式=$MODE  连接=${CONNS}x${PIPE}  端口=$PORT  全链路=$([ "$NO_SHM" = 1 ] && echo 否 || echo 是)"
  echo "  采样 ${INTERVAL}s 一次，loadgen 窗口 ${PROGRESS}s，RSS 阈值 ${RSS_MAX_GROWTH} KB"
  echo "  目录：$LOG"
} | tee "$LOG/summary.txt"

echo "== 1. 前置检查 ==" | tee -a "$LOG/summary.txt"
if pgrep -x gateway_proc >/dev/null; then
  echo "  已有 gateway_proc 在跑（pid $(pgrep -x gateway_proc)），先停掉再来" | tee -a "$LOG/summary.txt"
  exit 1
fi
for bin in gateway_proc loadgen; do
  [ -x "$BUILD/$bin" ] || { echo "  缺 $BUILD/$bin，先构建" | tee -a "$LOG/summary.txt"; exit 1; }
done
AVAIL_KB=$(df -Pk "$ROOT" | awk 'NR==2{print $4}')
if [ "${AVAIL_KB:-0}" -lt 2097152 ]; then
  bad "磁盘可用 ${AVAIL_KB:-?} KB < 2 GB，长稳日志可能写爆"
fi
if [ "$NO_SHM" != 1 ]; then
  command -v socat >/dev/null || { echo "  全链路需要 socat（或设 NO_SHM=1）" | tee -a "$LOG/summary.txt"; exit 1; }
fi
ok "前置检查（无残留网关、二进制就绪、磁盘 ${AVAIL_KB:-?} KB）"

echo "== 2. 启动采集链路 ==" | tee -a "$LOG/summary.txt"
if [ "$NO_SHM" != 1 ]; then
  socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$LOG/socat.log" &
  SOCAT_PID=$!
  for _ in $(seq 1 30); do
    pty_n=$(grep -c '/dev/pts/' "$LOG/socat.log" 2>/dev/null || true)
    [ "${pty_n:-0}" -ge 2 ] && break
    sleep 0.1
  done
  SIM_PTY=$(grep -o '/dev/pts/[0-9]*' "$LOG/socat.log" | sed -n 1p)
  SENSOR_PTY=$(grep -o '/dev/pts/[0-9]*' "$LOG/socat.log" | sed -n 2p)
  [ -n "${SIM_PTY:-}" ] && [ -n "${SENSOR_PTY:-}" ] || { bad "PTY 创建失败"; exit "$FAIL"; }

  # 生产者先建队列、消费者后挂载：反了会各读写一份不同的内存（frames_ok 恒 0）
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --shm "$SHM" >"$LOG/sensor.log" 2>&1 &
  SENSOR_PID=$!
  for _ in $(seq 1 50); do [ -e "/dev/shm/$SHM" ] && break; sleep 0.1; done
  [ -e "/dev/shm/$SHM" ] || { bad "队列未创建"; exit "$FAIL"; }

  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --rate "$FRAME_HZ" --count 0 \
      >"$LOG/sim.log" 2>&1 &
  SIM_PID=$!
  ok "采集链路（PTY $SIM_PTY → sensor_proc → $SHM，${FRAME_HZ} Hz）"
else
  ok "跳过采集链路（--no-shm）"
fi

echo "== 3. 启动网关 ==" | tee -a "$LOG/summary.txt"
if [ "$NO_SHM" = 1 ]; then
  "$BUILD/gateway_proc" --port "$PORT" --no-shm $GWMODE --stats-ms 3600000 \
      >"$LOG/gateway.log" 2>&1 &
else
  "$BUILD/gateway_proc" --port "$PORT" --shm "$SHM" $GWMODE --stats-ms 3600000 \
      >"$LOG/gateway.log" 2>&1 &
fi
GW_PID=$!
for _ in $(seq 1 50); do grep -q "监听" "$LOG/gateway.log" 2>/dev/null && break; sleep 0.1; done
if ! kill -0 "$GW_PID" 2>/dev/null || ! grep -q "监听" "$LOG/gateway.log"; then
  bad "网关启动失败"; exit "$FAIL"
fi
ok "网关 pid=$GW_PID 监听 :$PORT"

# 空载基线：后面所有判据都是相对它算的
sleep 1
FD_BASE=$(ls "/proc/$GW_PID/fd" 2>/dev/null | wc -l)
RSS_BASE=$(awk '/VmRSS/{print $2}' "/proc/$GW_PID/status" 2>/dev/null || echo 0)
echo "fd_base=$FD_BASE rss_base_kb=$RSS_BASE" >"$LOG/baseline.txt"
echo "  空载基线：fd=$FD_BASE rss=${RSS_BASE}KB" | tee -a "$LOG/summary.txt"

echo "== 4. 采样与健康检查 ==" | tee -a "$LOG/summary.txt"
python3 "$ROOT/tools/soak.py" --pid "$GW_PID" --host 127.0.0.1 --port "$PORT" \
    --load none --seconds "$((SECS + 60))" \
    --interval "$INTERVAL" --csv "$LOG/samples.csv" --quiet >"$LOG/soak.log" 2>&1 &
SOAK_PID=$!

( while :; do
    code=$(curl -s -m 5 -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PORT/health" 2>/dev/null)
    echo "$(date +%H:%M:%S) ${code:-000}" >>"$LOG/health.log"
    sleep 300
  done ) &
HEALTH_PID=$!
ok "soak.py 采样 pid=$SOAK_PID，健康检查每 300 s"

echo "== 5. 压测 ${SECS}s ==" | tee -a "$LOG/summary.txt"
START=$(date +%s)
"$BUILD/loadgen" --port "$PORT" --conns "$CONNS" --pipeline "$PIPE" --seconds "$SECS" \
    --latency --progress "$PROGRESS" --rtt-cap 1000000 --rcvbuf 1048576 \
    2>&1 | tee "$LOG/load.txt"
LOAD_RC=${PIPESTATUS[0]}

echo "== 6. 收尾 ==" | tee -a "$LOG/summary.txt"
kill "$HEALTH_PID" 2>/dev/null
kill "$SOAK_PID" 2>/dev/null; wait "$SOAK_PID" 2>/dev/null
SOAK_RC=$?
# soak.py 现在自己接 SIGTERM：收尾打完汇总（含网关请求数）后返回 0。
# 老版本被信号直接打断会返回 143，两种都算正常；真正的异常是采样中途网关消失
# （soak.py 自己返回 1）或采样条数明显不够。
[ "$SOAK_RC" -eq 143 ] && SOAK_RC=0
NSAMP=$(($(wc -l <"$LOG/samples.csv" 2>/dev/null || echo 1) - 1))
NEED=$((SECS / INTERVAL))
if [ "$NSAMP" -lt $((NEED * 9 / 10)) ]; then
  bad "采样条数不足（$NSAMP < 预期 $NEED 的 90%）"; SOAK_RC=1
fi
LAST_FD=$(awk -F, 'END{print $2}' "$LOG/samples.csv" 2>/dev/null)
if [ "${LAST_FD:--1}" -lt 0 ] 2>/dev/null; then
  bad "最后一次采样时网关已消失"; SOAK_RC=1
fi

# 停压后要静置再采：连接回收有延迟，立刻采会把 TIME_WAIT 当成泄漏
sleep 5
FD_END=$(ls "/proc/$GW_PID/fd" 2>/dev/null | wc -l)
RSS_END=$(awk '/VmRSS/{print $2}' "/proc/$GW_PID/status" 2>/dev/null || echo 0)
# 帧计数要在 SIGTERM 之前抓（网关一停就没有 /api/stats 了）。
# 这次 curl 会给 requests 加 1，对账时算得进去。
FRAMES_OK=$(curl -s -m 5 "http://127.0.0.1:$PORT/api/stats" 2>/dev/null \
            | grep -oE '"frames_ok":[0-9]+' | cut -d: -f2)

kill -TERM "$GW_PID" 2>/dev/null
GWRC=1
for _ in $(seq 1 50); do
  if ! kill -0 "$GW_PID" 2>/dev/null; then wait "$GW_PID" 2>/dev/null; GWRC=$?; break; fi
  sleep 0.1
done
if kill -0 "$GW_PID" 2>/dev/null; then
  kill -9 "$GW_PID" 2>/dev/null; GWRC=137
fi
kill "${SIM_PID:-}" "${SENSOR_PID:-}" "${SOCAT_PID:-}" 2>/dev/null

echo "== 7. 判定 ==" | tee -a "$LOG/summary.txt"
[ "$LOAD_RC" -eq 0 ] && ok "loadgen 退出码 0" || bad "loadgen 退出码 $LOAD_RC"
[ "$SOAK_RC" -eq 0 ] && ok "采样全程进程存活" || bad "采样异常退出（rc=$SOAK_RC）"

done_n=$(grep -oE 'requests=[0-9]+' "$LOG/load.txt" | tail -1 | cut -d= -f2)
other_n=$(grep -oE 'other=[0-9]+' "$LOG/load.txt" | tail -1 | cut -d= -f2)
eof_n=$(grep -oE 'eof=[0-9]+' "$LOG/load.txt" | tail -1 | cut -d= -f2)
[ "${other_n:-1}" = "0" ] && ok "非 200 响应 0 个（完成 ${done_n:-?} 个请求）" \
                           || bad "非 200 响应 ${other_n:-?} 个"
[ "${eof_n:-1}" = "0" ] && ok "无服务端提前断开（eof=0）" || bad "服务端提前断开 eof=${eof_n:-?}"

FD_DELTA=$((FD_END - FD_BASE))
[ "$FD_DELTA" -le 2 ] && ok "FD 回落（${FD_BASE} → ${FD_END}，差 ${FD_DELTA}，允许 ≤2）" \
                      || bad "FD 未回落（${FD_BASE} → ${FD_END}，差 ${FD_DELTA}）"

RSS_DELTA=$((RSS_END - RSS_BASE))
# 趋势：后 1/3 采样均值 − 前 1/3 采样均值。只看终点差会把 glibc arena 的正常增长判成泄漏，
# 只看趋势又会让「一次涨完就平」漏网，两条一起看。
TREND=$(awk -F, 'NR>1 && $3>0 {a[++n]=$3} END {
  if (n < 6) { print 0; exit }
  t = int(n/3)
  e = 0; for (i=1; i<=t; i++) e += a[i]
  l = 0; for (i=n-t+1; i<=n; i++) l += a[i]
  printf "%d", l/t - e/t
}' "$LOG/samples.csv" 2>/dev/null || echo 0)
[ -z "${TREND:-}" ] && TREND=0
RSS_OK=1
[ "$RSS_DELTA" -lt "$RSS_MAX_GROWTH" ] || RSS_OK=0
[ "$TREND" -lt "$RSS_MAX_GROWTH" ] || RSS_OK=0
[ "$RSS_OK" = 1 ] && ok "RSS（${RSS_BASE} → ${RSS_END}KB，涨 ${RSS_DELTA}；前1/3→后1/3 ${TREND}KB；阈值 ${RSS_MAX_GROWTH}）" \
                  || bad "RSS 疑似增长（${RSS_BASE} → ${RSS_END}KB，涨 ${RSS_DELTA}；趋势 ${TREND}KB）"

[ "$GWRC" -eq 0 ] && ok "网关 SIGTERM 优雅退出（rc=0）" || bad "网关退出码 $GWRC"
grep -q "final" "$LOG/gateway.log" 2>/dev/null && ok "网关打印 final 统计" || bad "网关无 final 统计"

# 帧链路零丢帧：用 seq 与 frames_ok 的心跳等式自证，不依赖「200 Hz × uptime」假设。
#   seq         = 网关见到的最后一个帧号（含心跳，心跳每 100 帧 1 个，LEN=0，不进队列）
#   frames_ok   = 真正入队处理的 DATA 帧数
#   恒等式      frames_ok == seq - floor(seq/100)
# 用 200×uptime 算会恒差 1%（心跳），长期贴临界线；改成等式后，差 1 帧就是丢 1 帧。
if [ "$NO_SHM" != 1 ]; then
  SEQ=$(grep -oE 'seq=[0-9]+' "$LOG/gateway.log" | tail -1 | cut -d= -f2)
  if [ -n "${FRAMES_OK:-}" ] && [ -n "${SEQ:-}" ]; then
    HB=$((SEQ / 100))
    EXPECT=$((SEQ - HB))
    DIFF=$((EXPECT - FRAMES_OK))
    ABS_DIFF=${DIFF#-}
    if [ "$ABS_DIFF" -le 2 ]; then
      ok "帧链路零丢帧（seq=$SEQ，心跳 $HB，应有 $EXPECT，实测 $FRAMES_OK，差 ${DIFF}）"
    else
      bad "帧链路疑似丢帧（seq=$SEQ，心跳 $HB，应有 $EXPECT，实测 $FRAMES_OK，差 ${DIFF}）"
    fi
  else
    bad "帧链路无法校验（frames_ok='${FRAMES_OK:-}' seq='${SEQ:-}'；网关没起来或没打 final）"
  fi
fi

hbad=$(awk '$2 != "200"' "$LOG/health.log" 2>/dev/null | wc -l)
htot=$(wc -l <"$LOG/health.log" 2>/dev/null || echo 0)
[ "${hbad:-0}" -eq 0 ] && ok "健康检查全部 200（${htot} 次）" || bad "健康检查异常 ${hbad}/${htot} 次"

ELAPSED=$(($(date +%s) - START))
echo "" | tee -a "$LOG/summary.txt"
echo "用时 ${ELAPSED}s，失败项 ${FAIL}，日志：$LOG" | tee -a "$LOG/summary.txt"
exit "$FAIL"
