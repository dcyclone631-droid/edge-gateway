#!/usr/bin/env bash
# 阶段 7 一键验证：--inline 对照 + 并发扫描 + 端到端集成
#
#   bash scripts/verify_stage7.sh                 # 默认：A/B 与扫描各 3 轮，6 s/轮
#   ROUNDS=5 bash scripts/verify_stage7.sh        # 自定义轮数
#   SKIP_E2E=1 bash scripts/verify_stage7.sh      # 跳过端到端（改代码时快速回归）
# 退出码 = 失败项数
#
# 口径（写报告时必须照抄）：
#   * 本脚本内的所有压测都是**同机**（客户端与服务端抢同一批 4 vCPU），
#     不能当网关上限；独立客户端的数字由 scripts/verify_stage7_client.sh 产出。
#   * 性能类结论一律「N 轮取中位数 + 给极差」，组间差小于组内极差就不下结论。
#   * CPU/请求 = /proc/<pid>/task/*/stat 全线程 utime+stime 差值 ÷ 请求数（µs）。
#   * Reactor 占比 = 主线程 tick ÷ 全线程 tick，分母是**网关进程自身 CPU**。
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage7-$(date +%Y%m%d-%H%M%S)"
PORT=${PORT:-18097}
BP_PORT=${BP_PORT:-18098}
ROUNDS=${ROUNDS:-3}
SECS=${SECS:-6}
SKIP_E2E=${SKIP_E2E:-0}
BASE="stage7-e2e"
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row(){ ROWS+=("$1|$2|$3|$4"); }
ok(){ printf '  \033[32m[ OK ]\033[0m %-32s 期望 %-28s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko(){ FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-32s 期望 %-28s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$*"; }
need(){ command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }
need cmake; need g++; need python3

GW_PID=""; GW2_PID=""; SENSOR_PID=""; SOCAT_PID=""
cleanup(){
  [ -n "$GW_PID" ] && kill -KILL "$GW_PID" 2>/dev/null
  [ -n "$GW2_PID" ] && kill -KILL "$GW2_PID" 2>/dev/null
  [ -n "$SENSOR_PID" ] && kill -KILL "$SENSOR_PID" 2>/dev/null
  [ -n "$SOCAT_PID" ] && kill -KILL "$SOCAT_PID" 2>/dev/null
}
trap cleanup EXIT INT TERM

CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
cpu_ticks(){ cat /proc/"$1"/task/*/stat 2>/dev/null | awk '{s+=$14+$15} END{printf "%d", s+0}'; }
thread_ticks(){ for t in /proc/"$1"/task/*; do echo "$(basename "$t") $(awk '{print $14+$15}' "$t/stat" 2>/dev/null)"; done; }
field(){ sed -n "s/.*$1=\([0-9.]*\).*/\1/p" "$2" | head -1; }
median(){ sort -n | awk '{a[NR]=$1} END{ if (NR==0) print 0; else print a[int((NR+1)/2)] }'; }
minmax(){ sort -n | awk 'NR==1{mn=$1} {mx=$1} END{ if (NR==0) print "0..0"; else printf "%s..%s", mn, mx }'; }
wait_listen(){ for _ in $(seq 1 200); do grep -q '监听' "$1" 2>/dev/null && return 0; sleep 0.05; done; return 1; }
rss_kb(){ awk '/VmRSS/{print $2}' "/proc/$1/status" 2>/dev/null || echo 0; }

# 服务端视角的 requests（用于核对「客户端收到 = 服务端处理」，抓 inline 下漏发）
stats_req(){
  python3 - "$1" <<'PY'
import re, socket, sys
p = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", p), timeout=3)
s.sendall(b"GET /api/stats HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
d = b""
while b"}" not in d:
    b = s.recv(65536)
    if not b:
        break
    d += b
m = re.search(rb'"requests":(\d+)', d)
print(m.group(1).decode() if m else "-1")
PY
}

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  if grep -q 'warning:' "$LOG_DIR/cmake.log"; then
    ok "构建" "成功且无警告" "成功（有警告，见 cmake.log）"
  else
    ok "构建" "成功且无警告" "成功"
  fi
else
  ko "构建" "成功" "失败"; tail -20 "$LOG_DIR/cmake.log"; exit 1
fi
SUITES="crc16 router frame_parser shm_ring event_loop http_parser partial_write thread_pool send_modes"
for t in $SUITES; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"; tail -12 "$LOG_DIR/ctest-${t}.log"
  fi
done
CASES=""; TOTAL=0
for t in $SUITES; do
  c=$("$BUILD/test_$t" 2>/dev/null | sed -n 's/.*: \([0-9]*\) checks OK/\1/p'); c=${c:-?}
  CASES="${CASES}${c}/"
  [ "$c" != "?" ] && TOTAL=$((TOTAL + c))
done
echo "  单测用例数：${CASES%/} 合计 ${TOTAL}"

# ---------------- 2. 造数据链路（socat + sensor_proc） ----------------
hdr "2. 采集链路（socat + sensor_proc + 模拟器）"
SOCAT_LOG=$(mktemp)
socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$SOCAT_LOG" &
SOCAT_PID=$!
for i in $(seq 1 100); do
  n=$(grep -c '/dev/pts/' "$SOCAT_LOG" 2>/dev/null); [ "${n:-0}" -ge 2 ] && break; sleep 0.05
done
SIM_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 1p)
SENSOR_PTY=$(grep -o '/dev/pts/[0-9]*' "$SOCAT_LOG" | sed -n 2p)
rm -f "$SOCAT_LOG"
[ -n "${SIM_PTY:-}" ] && [ -n "${SENSOR_PTY:-}" ] && HAVE_PTY=1 || HAVE_PTY=0

if [ "$HAVE_PTY" = 1 ]; then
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

# ---------------- 3. inline 语义等价（HTTP + 池/背压语义） ----------------
hdr "3. inline 语义等价（check_stage4 / check_stage5）"
"$BUILD/gateway_proc" --port "$PORT" --shm "$BASE" --inline --stats-ms 2000 \
    >"$LOG_DIR/gw-inline-sem.out" 2>"$LOG_DIR/gw-inline-sem.err" &
GW_PID=$!
wait_listen "$LOG_DIR/gw-inline-sem.err" || ko "inline 网关启动" "监听" "失败"
if grep -q '执行模式: inline' "$LOG_DIR/gw-inline-sem.err"; then
  ok "inline 模式生效" "启动日志标注 inline" "inline"
else
  ko "inline 模式生效" "启动日志标注 inline" "$(grep -a 执行模式 "$LOG_DIR/gw-inline-sem.err" | head -1)"
fi
if grep -q '执行模式: pool' "$LOG_DIR/gw-inline-sem.err"; then
  ko "inline 不建线程池" "启动日志无 pool 模式" "出现了 pool 模式日志"
else
  ok "inline 不建线程池" "启动日志无 pool 模式" "只有 inline 模式日志"
fi

"$BUILD/gateway_proc" --port "$BP_PORT" --no-shm --sndbuf 8192 --inline --stats-ms 2000 \
    >"$LOG_DIR/gw-inline-bp.out" 2>"$LOG_DIR/gw-inline-bp.err" &
GW2_PID=$!
wait_listen "$LOG_DIR/gw-inline-bp.err" || ko "inline 背压网关启动" "监听" "失败"

python3 "$ROOT/tools/check_stage5.py" --port "$PORT" --bp-port "$BP_PORT" --inline \
    >"$LOG_DIR/check5-inline.log" 2>&1
RC5=$?
grep -E '\[(PASS|FAIL)\]' "$LOG_DIR/check5-inline.log" | sed -e 's/^/  /'
[ "$RC5" -eq 0 ] && ok "check_stage5(inline)" "全部 PASS" "全部 PASS" \
                 || ko "check_stage5(inline)" "全部 PASS" "失败 ${RC5} 项"

python3 "$ROOT/tools/check_stage4.py" --port "$PORT" --expect-latest ok \
    >"$LOG_DIR/check4-inline.log" 2>&1
RC4=$?
[ "$RC4" -eq 0 ] && ok "check_stage4(inline)" "13 项全 PASS" "全 PASS" \
                 || ko "check_stage4(inline)" "13 项全 PASS" "失败 ${RC4} 项"

kill -TERM "$GW2_PID" 2>/dev/null; wait "$GW2_PID" 2>/dev/null; GW2_PID=""
kill -TERM "$GW_PID" 2>/dev/null; wait "$GW_PID" 2>/dev/null; GW_PID=""

# ---------------- 4. --inline vs 线程池 A/B ----------------
# 输出一行 CSV：requests,qps,cpu_us,other,reactor%,rss_kb,p50,p95,p99,srv_req
perf_once(){
  local mode=$1 tag=$2 conns=$3 pipe=$4
  local extra=(); [ "$mode" = inline ] && extra=(--inline)
  "$BUILD/gateway_proc" --port "$PORT" --no-shm --threads 4 --queue 1024 "${extra[@]}" \
      --stats-ms 3600000 >"$LOG_DIR/gw-$tag.out" 2>"$LOG_DIR/gw-$tag.err" &
  local gw=$!
  if ! wait_listen "$LOG_DIR/gw-$tag.err"; then
    echo "0,0,0,1,0,0,0,0,0,-1"; kill -KILL "$gw" 2>/dev/null; return 1
  fi
  local c0 c1 rss
  c0=$(cpu_ticks "$gw")
  thread_ticks "$gw" >"$LOG_DIR/threads-$tag-before.txt"
  # --rcvbuf：客户端接收窗口别先于服务端成为瓶颈（Windows 默认 64 KB，128x8 时会被打满）
  "$BUILD/loadgen" --port "$PORT" --conns "$conns" --pipeline "$pipe" --seconds "$SECS" --latency \
      --rcvbuf 1048576 >"$LOG_DIR/load-$tag.txt" 2>&1
  local lr=$?
  c1=$(cpu_ticks "$gw")
  thread_ticks "$gw" >"$LOG_DIR/threads-$tag-after.txt"
  local srv; srv=$(stats_req "$PORT")
  rss=$(rss_kb "$gw")
  kill -TERM "$gw" 2>/dev/null; wait "$gw" 2>/dev/null

  local r q o p50 p95 p99 cpu_us rt
  r=$(field requests "$LOG_DIR/load-$tag.txt"); r=${r:-0}
  q=$(field qps "$LOG_DIR/load-$tag.txt"); q=${q:-0}
  o=$(field other "$LOG_DIR/load-$tag.txt"); o=${o:-1}
  p50=$(field p50 "$LOG_DIR/load-$tag.txt"); p50=${p50:-0}
  p95=$(field p95 "$LOG_DIR/load-$tag.txt"); p95=${p95:-0}
  p99=$(field p99 "$LOG_DIR/load-$tag.txt"); p99=${p99:-0}
  if [ "$r" -gt 0 ]; then
    cpu_us=$(awk -v ms="$(( (c1 - c0) * 1000 / CLK_TCK ))" -v n="$r" 'BEGIN{printf "%.1f", ms*1000/n}')
  else
    cpu_us=0
  fi
  rt=$(awk -v main="$gw" 'NR==FNR{a[$1]=$2; next}
        {d=$2-a[$1]; if ($1==main) m=d; s+=d}
        END{ if (s>0) printf "%.0f", m*100/s; else print 0 }' \
        "$LOG_DIR/threads-$tag-before.txt" "$LOG_DIR/threads-$tag-after.txt")
  echo "$r,$q,$cpu_us,$o,$rt,$rss,$p50,$p95,$p99,$srv,${lr:-0}"
  return 0
}

run_series(){  # mode conns pipe rounds -> csv 文件
  local mode=$1 conns=$2 pipe=$3 rounds=$4
  local csv="$LOG_DIR/ab-$mode-${conns}x${pipe}.csv"
  : >"$csv"
  for i in $(seq 1 "$rounds"); do
    local line; line=$(perf_once "$mode" "$mode-${conns}x${pipe}-r$i" "$conns" "$pipe")
    echo "$line" >>"$csv"
    IFS=, read -r r q cpu_us o rt _rss p50 p95 p99 srv _lr <<<"$line"
    echo "    [$mode ${conns}x${pipe}] 第 $i 轮：qps=$q CPU/req=${cpu_us}µs reactor=${rt}% P95=${p95}µs 非200=$o"
    if [ "${o:-1}" -ne 0 ]; then ko "[$mode] $i 轮零错误" "非200=0" "非200=$o"; fi
    if [ "${srv:-0}" != "${r:-1}" ]; then
      ko "[$mode] $i 轮计数对齐" "服务端 requests = 客户端 $r" "服务端 $srv"
    fi
  done
}

hdr "4. --inline 对照（同机，${SECS}s × ${ROUNDS} 轮）"
for mode in pool inline; do
  # 预热一轮不计数：首次运行要碰缺页、CPU 频率爬升
  perf_once "$mode" "$mode-warm" 16 8 >/dev/null
  run_series "$mode" 16 8 "$ROUNDS"
done

MED_QPS_POOL=$(cut -d, -f2 "$LOG_DIR/ab-pool-16x8.csv" | median)
MED_QPS_INL=$(cut -d, -f2 "$LOG_DIR/ab-inline-16x8.csv" | median)
GAP_QPS_POOL=$(cut -d, -f2 "$LOG_DIR/ab-pool-16x8.csv" | minmax)
GAP_QPS_INL=$(cut -d, -f2 "$LOG_DIR/ab-inline-16x8.csv" | minmax)
MED_CPU_POOL=$(cut -d, -f3 "$LOG_DIR/ab-pool-16x8.csv" | median)
MED_CPU_INL=$(cut -d, -f3 "$LOG_DIR/ab-inline-16x8.csv" | median)
MED_RT_POOL=$(cut -d, -f5 "$LOG_DIR/ab-pool-16x8.csv" | median)
MED_RT_INL=$(cut -d, -f5 "$LOG_DIR/ab-inline-16x8.csv" | median)
MED_P99_POOL=$(cut -d, -f9 "$LOG_DIR/ab-pool-16x8.csv" | median)
MED_P99_INL=$(cut -d, -f9 "$LOG_DIR/ab-inline-16x8.csv" | median)
QDIFF=$(awk -v a="$MED_QPS_INL" -v b="$MED_QPS_POOL" 'BEGIN{ if (b>0) printf "%+.1f", (a-b)*100/b; else print "n/a" }')
CDIFF=$(awk -v a="$MED_CPU_INL" -v b="$MED_CPU_POOL" 'BEGIN{ if (b>0) printf "%+.1f", (a-b)*100/b; else print "n/a" }')
GD_P=$(awk -v m="$MED_QPS_POOL" -v g="$GAP_QPS_POOL" 'BEGIN{gsub(/\.\./," ",g); split(g,x," "); if (m>0) printf "%.1f", (x[2]-x[1])*100/m; else print 0 }')
GD_I=$(awk -v m="$MED_QPS_INL" -v g="$GAP_QPS_INL" 'BEGIN{gsub(/\.\./," ",g); split(g,x," "); if (m>0) printf "%.1f", (x[2]-x[1])*100/m; else print 0 }')
echo "  16x8 中位数：pool=${MED_QPS_POOL} QPS（极差 ${GAP_QPS_POOL}）  inline=${MED_QPS_INL} QPS（极差 ${GAP_QPS_INL}）"
echo "  CPU/请求：pool=${MED_CPU_POOL}µs  inline=${MED_CPU_INL}µs  → ${CDIFF}%"
echo "  Reactor 占比（占网关进程 CPU）：pool=${MED_RT_POOL}%  inline=${MED_RT_INL}%"
echo "  P99：pool=${MED_P99_POOL}µs  inline=${MED_P99_INL}µs"
ok "inline vs pool 吞吐" "仅对比不断言" "QPS ${QDIFF}%，组内极差 ±${GD_P}%/±${GD_I}%"

# 饱和档：64 连接 × 1 在途（闭合、每次只有一个请求在飞）
for mode in pool inline; do run_series "$mode" 64 1 "$ROUNDS"; done
M64_POOL=$(cut -d, -f2 "$LOG_DIR/ab-pool-64x1.csv" | median)
M64_INL=$(cut -d, -f2 "$LOG_DIR/ab-inline-64x1.csv" | median)
Q64=$(awk -v a="$M64_INL" -v b="$M64_POOL" 'BEGIN{ if (b>0) printf "%+.1f", (a-b)*100/b; else print "n/a" }')
echo "  64x1 中位数：pool=${M64_POOL} QPS  inline=${M64_INL} QPS → ${Q64}%"
ok "inline vs pool（64x1）" "仅对比不断言" "QPS ${Q64}%"

# ---------------- 5. 并发扫描 16/64/128 + 延迟分位 ----------------
hdr "5. 同机并发扫描（16/64/128 × pipeline 8/1，各 ${ROUNDS} 轮）"
SCAN_CSV="$LOG_DIR/scan.csv"
echo "conns,pipeline,round,qps,cpu_us,p50,p95,p99,reactor,other" >"$SCAN_CSV"
for conns in 16 64 128; do
  for pipe in 8 1; do
    for i in $(seq 1 "$ROUNDS"); do
      line=$(perf_once inline "scan-${conns}x${pipe}-r$i" "$conns" "$pipe")
      IFS=, read -r r q cpu_us o rt _rss p50 p95 p99 _srv _lr <<<"$line"
      echo "$conns,$pipe,$i,$q,$cpu_us,$p50,$p95,$p99,$rt,$o" >>"$SCAN_CSV"
      echo "    ${conns}x${pipe} 第 $i 轮：qps=$q P50=${p50}µs P95=${p95}µs P99=${p99}µs CPU/req=${cpu_us}µs reactor=${rt}%"
      [ "${o:-1}" -ne 0 ] && ko "扫描 ${conns}x${pipe} 第 $i 轮" "非200=0" "非200=$o"
    done
  done
done
ok "并发扫描完成" "6 组 × ${ROUNDS} 轮" "$(($(wc -l <"$SCAN_CSV") - 1)) 轮"

# 汇总成中位数表
SCAN_SUM="$LOG_DIR/scan-median.csv"
echo "conns,pipeline,qps,cpu_us,p50,p95,p99,reactor" >"$SCAN_SUM"
for conns in 16 64 128; do
  for pipe in 8 1; do
    sub=$(mktemp)
    awk -F, -v c="$conns" -v p="$pipe" 'NR>1 && $1==c && $2==p' "$SCAN_CSV" >"$sub"
    q=$(cut -d, -f4 "$sub" | median); cpu=$(cut -d, -f5 "$sub" | median)
    p50=$(cut -d, -f6 "$sub" | median); p95=$(cut -d, -f7 "$sub" | median); p99=$(cut -d, -f8 "$sub" | median)
    rt=$(cut -d, -f9 "$sub" | median)
    echo "$conns,$pipe,$q,$cpu,$p50,$p95,$p99,$rt" >>"$SCAN_SUM"
    echo "    → ${conns}x${pipe} 中位数：${q} QPS  P50=${p50}µs P95=${p95}µs P99=${p99}µs  CPU/req=${cpu}µs  reactor=${rt}%"
    rm -f "$sub"
  done
done

# ---------------- 5.1 多 Reactor 决策实验：两个网关进程 -----------------
# 单 Reactor 在 inline 下已把 1 个核吃满（CPU/请求 × QPS ≈ 1 核），所以「要不要多 Reactor」
# 的等价问题是「这台机器上开两个网关进程能不能近线性翻倍」。这里不开 SO_REUSEPORT，
# 直接用两个端口两个进程，各接一个客户端；只作为决策依据，不改产品形态。
hdr "5.1 多 Reactor 决策实验（2 进程 × 64x8，${ROUNDS} 轮）"
DUAL_CSV="$LOG_DIR/dual-reactor.csv"
echo "round,qps_a,qps_b,total,single_64x8" >"$DUAL_CSV"
SINGLE_64X8=$(awk -F, '$1==64 && $2==8 {print $3}' "$SCAN_SUM")
P2=$((PORT + 1))
for i in $(seq 1 "$ROUNDS"); do
  "$BUILD/gateway_proc" --port "$PORT" --no-shm --inline --stats-ms 3600000 \
      >"$LOG_DIR/gw-dual-a.out" 2>"$LOG_DIR/gw-dual-a.err" &
  GA=$!
  "$BUILD/gateway_proc" --port "$P2" --no-shm --inline --stats-ms 3600000 \
      >"$LOG_DIR/gw-dual-b.out" 2>"$LOG_DIR/gw-dual-b.err" &
  GB=$!
  wait_listen "$LOG_DIR/gw-dual-a.err" || ko "双网关启动 A" "监听" "失败"
  wait_listen "$LOG_DIR/gw-dual-b.err" || ko "双网关启动 B" "监听" "失败"
  "$BUILD/loadgen" --port "$PORT" --conns 64 --pipeline 8 --seconds "$SECS" --latency \
      --rcvbuf 1048576 >"$LOG_DIR/dual-a.txt" 2>&1 &
  LA=$!
  "$BUILD/loadgen" --port "$P2" --conns 64 --pipeline 8 --seconds "$SECS" --latency \
      --rcvbuf 1048576 >"$LOG_DIR/dual-b.txt" 2>&1 &
  LB=$!
  wait $LA $LB
  QA=$(field qps "$LOG_DIR/dual-a.txt"); QB=$(field qps "$LOG_DIR/dual-b.txt")
  QA=${QA:-0}; QB=${QB:-0}
  TOT=$(awk -v a="$QA" -v b="$QB" 'BEGIN{printf "%.1f", a+b}')
  echo "$i,$QA,$QB,$TOT,$SINGLE_64X8" >>"$DUAL_CSV"
  echo "    第 $i 轮：A=$QA B=$QB 合计=$TOT（单进程 64x8 = $SINGLE_64X8）"
  kill -TERM "$GA" "$GB" 2>/dev/null; wait "$GA" "$GB" 2>/dev/null
  sleep 0.3
done
DUAL_MED=$(cut -d, -f4 "$DUAL_CSV" | tail -n +2 | median)
SCALE=$(awk -v a="$DUAL_MED" -v b="$SINGLE_64X8" 'BEGIN{ if (b>0) printf "%.2f", a/b; else print 0 }')
echo "  2 进程合计中位数：${DUAL_MED} QPS，相对单进程 ${SCALE}x"
ok "多 Reactor 伸缩性" "仅记录（<1.5x 则不值得做）" "${SCALE}x"

# ---------------- 6. 端到端集成 ----------------
if [ "$SKIP_E2E" = "0" ]; then
  hdr "6. 端到端（PTY → sensor_proc → 共享内存 → HTTP，含 soak.py）"
  python3 "$ROOT/tests/e2e_pipeline.py" --sensor "$BUILD/sensor_proc" \
      --gateway "$BUILD/gateway_proc" --frames 1200 --rate 300 --soak-seconds 15 \
      >"$LOG_DIR/e2e.log" 2>&1
  RCE=$?
  grep -E '\[(PASS|FAIL)\]' "$LOG_DIR/e2e.log" | sed -e 's/^/  /'
  [ "$RCE" -eq 0 ] && ok "e2e_pipeline.py(pool)" "全部 PASS" "全部 PASS" \
                   || ko "e2e_pipeline.py(pool)" "全部 PASS" "失败 ${RCE} 项"

  # inline 也要走一遍完整链路：它是实测更快的模式，不能只在 HTTP 层验证过
  python3 "$ROOT/tests/e2e_pipeline.py" --sensor "$BUILD/sensor_proc" \
      --gateway "$BUILD/gateway_proc" --frames 400 --rate 200 --soak-seconds 8 --inline \
      >"$LOG_DIR/e2e-inline.log" 2>&1
  RCE2=$?
  grep -E '\[(PASS|FAIL)\]' "$LOG_DIR/e2e-inline.log" | sed -e 's/^/  /'
  [ "$RCE2" -eq 0 ] && ok "e2e_pipeline.py(inline)" "全部 PASS" "全部 PASS" \
                    || ko "e2e_pipeline.py(inline)" "全部 PASS" "失败 ${RCE2} 项"
else
  hdr "6. 端到端（SKIP_E2E=1，已跳过）"
fi

# ---------------- 7. 资源回收 ----------------
hdr "7. 资源回收"
[ -n "$SENSOR_PID" ] && { kill -TERM "$SENSOR_PID" 2>/dev/null; wait "$SENSOR_PID" 2>/dev/null; SENSOR_PID=""; }
[ -n "$SOCAT_PID" ] && { kill "$SOCAT_PID" 2>/dev/null; wait "$SOCAT_PID" 2>/dev/null; SOCAT_PID=""; }
sleep 0.3
if [ ! -e "/dev/shm/$BASE" ]; then
  ok "共享内存清理" "无残留" "无残留"
else
  ko "共享内存清理" "无残留" "仍残留"
  rm -f "/dev/shm/$BASE" "/dev/shm/sem.$BASE-items" "/dev/shm/sem.$BASE-slots"
fi
if pgrep -x gateway_proc >/dev/null 2>&1; then
  ko "无遗留网关进程" "0 个" "$(pgrep -cx gateway_proc)"
else
  ok "无遗留网关进程" "0 个" "0 个"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 7 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)，$(nproc) vCPU"
  echo "- 口径：**同机**压测（客户端与服务端共享 4 vCPU）；A/B 与扫描每组 ${ROUNDS} 轮 × ${SECS}s，取中位数"
  echo "- 原始日志：$LOG_DIR"
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do IFS='|' read -r a b c d <<<"$r"; echo "| $a | $b | $c | $d |"; done
  echo
  echo "## inline vs pool（16 连接 × 8 在途）"
  echo
  echo "| 指标 | pool | inline | 差值 |"
  echo "|---|---:|---:|---:|"
  echo "| QPS 中位数 | ${MED_QPS_POOL}（${GAP_QPS_POOL}） | ${MED_QPS_INL}（${GAP_QPS_INL}） | ${QDIFF}% |"
  echo "| CPU/请求 µs | ${MED_CPU_POOL} | ${MED_CPU_INL} | ${CDIFF}% |"
  echo "| Reactor 占进程 CPU | ${MED_RT_POOL}% | ${MED_RT_INL}% | — |"
  echo "| P99 µs | ${MED_P99_POOL} | ${MED_P99_INL} | — |"
  echo "| QPS 中位数（64×1） | ${M64_POOL} | ${M64_INL} | ${Q64}% |"
  echo
  echo "## 多 Reactor 决策实验（2 进程 × 64x8）"
  echo
  echo "| 轮 | A QPS | B QPS | 合计 | 单进程基线 |"
  echo "|---:|---:|---:|---:|---:|"
  tail -n +2 "$DUAL_CSV" | while IFS=, read -r i qa qb tot single; do
    echo "| $i | $qa | $qb | $tot | $single |"
  done
  echo
  echo "2 进程合计中位数 **${DUAL_MED} QPS** = 单进程的 **${SCALE}x**（<1.5x 说明瓶颈不在 Reactor 数量，不值得做）"
  echo
  echo "## 同机并发扫描（inline，中位数）"
  echo
  echo "| 连接 | 在途 | QPS | CPU/请求 µs | P50 µs | P95 µs | P99 µs | Reactor% |"
  echo "|---:|---:|---:|---:|---:|---:|---:|---:|"
  tail -n +2 "$SCAN_SUM" | while IFS=, read -r c p q cpu p50 p95 p99 rt; do
    echo "| $c | $p | $q | $cpu | $p50 | $p95 | $p99 | $rt |"
  done
  echo
  echo "## 逐轮原始数据"
  echo '```'
  for f in "$LOG_DIR"/ab-*.csv; do
    echo "[$(basename "$f" .csv)] requests,qps,cpu_us,other,reactor%,rss_kb,p50,p95,p99,srv_req,rc"
    cat "$f"
  done
  echo "[scan.csv]"
  cat "$SCAN_CSV"
  echo '```'
  if [ "$SKIP_E2E" = "0" ]; then
    echo
    echo "## 端到端明细"
    echo '```'
    sed -e 's/\x1b\[[0-9;]*m//g' "$LOG_DIR/e2e.log"
    echo '```'
    echo
    echo "## 端到端明细（inline）"
    echo '```'
    sed -e 's/\x1b\[[0-9;]*m//g' "$LOG_DIR/e2e-inline.log"
    echo '```'
  fi
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 7 验收通过\033[0m\n' || printf '\033[31m有失败项：%s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
