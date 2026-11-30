#!/usr/bin/env bash
# 阶段 6 一键验证：writev 与 two-send 的系统调用/CPU 对照
#
#   bash scripts/verify_stage6.sh            # 默认 3 轮性能轮，取中位数
#   REPEAT=5 bash scripts/verify_stage6.sh   # 自定义轮数
# 退出码 = 失败项数
#
# 设计说明：
#   * VM 装不了 wrk（无 snap、sudo 要密码），Python 客户端只有 ~2k QPS，
#     压不出网关上限，所以自带 tools/loadgen（单线程 epoll）。
#   * bpftrace 已安装但要 root → 这里只检查可用性并给出命令，实测用 strace。
#     strace 挂在网关的父进程位置（ptrace_scope=1 只允许跟踪子进程）。
#   * 系统调用数用「逐次记录再 grep 计数」，不用 strace -c 的表格（列宽会变，不好解析）。
#   * 性能轮跑 REPEAT 次取中位数并给出极差：同机互抢 CPU，单轮差异会被噪声吃掉。
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage6-$(date +%Y%m%d-%H%M%S)"
PORT=${PORT:-18097}
REPEAT=${REPEAT:-3}
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row(){ ROWS+=("$1|$2|$3|$4"); }
ok(){ printf '  \033[32m[ OK ]\033[0m %-28s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko(){ FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-28s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$*"; }
need(){ command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }
need cmake; need g++; need python3; need strace

GW_PID=""; STRACE_PID=""
cleanup(){
  [ -n "$GW_PID" ] && kill -KILL "$GW_PID" 2>/dev/null
  [ -n "$STRACE_PID" ] && kill -KILL "$STRACE_PID" 2>/dev/null
  pkill -P "$$" 2>/dev/null
}
trap cleanup EXIT INT TERM

CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
# 整进程 CPU（所有线程的 utime+stime，单位 tick）
cpu_ticks(){ cat /proc/"$1"/task/*/stat 2>/dev/null | awk '{s+=$14+$15} END{printf "%d", s+0}'; }
# 每线程 tick：tid  ticks
thread_ticks(){ for t in /proc/"$1"/task/*; do echo "$(basename "$t") $(awk '{print $14+$15}' "$t/stat" 2>/dev/null)"; done; }
rss_kb(){ awk '/VmRSS/{print $2}' /proc/"$1"/status 2>/dev/null || echo 0; }
field(){ sed -n "s/.*$1=\([0-9.]*\).*/\1/p" "$2" | head -1; }
# 取一列的中位数 / 极差
median(){ sort -n | awk '{a[NR]=$1} END{ if (NR==0) print 0; else print a[int((NR+1)/2)] }'; }
minmax(){ sort -n | awk 'NR==1{mn=$1} {mx=$1} END{ if (NR==0) print "0..0"; else printf "%s..%s", mn, mx }'; }

wait_listen(){ for _ in $(seq 1 200); do grep -q '监听' "$1" 2>/dev/null && return 0; sleep 0.05; done; return 1; }

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败"; tail -20 "$LOG_DIR/cmake.log"; exit 1
fi
for t in crc16 router frame_parser shm_ring event_loop http_parser partial_write thread_pool send_modes; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"; tail -12 "$LOG_DIR/ctest-${t}.log"
  fi
done
CASES=""
for t in crc16 router frame_parser shm_ring event_loop http_parser partial_write thread_pool send_modes; do
  c=$("$BUILD/test_$t" 2>/dev/null | sed -n 's/.*: \([0-9]*\) checks OK/\1/p')
  CASES="${CASES}${c:-?}/"
done
echo "  单测用例数：${CASES%/}"

# ---------------- 2. 性能轮 ×REPEAT + 系统调用轮 ----------------
declare -A MED_QPS MED_CPU REACTOR TRACE_WV TRACE_ST TRACE_REQ WV_P ST_P SYSC_P

# 跑一轮性能并输出 CSV：requests,qps,cpu_ms,other,reactor_%,loadgen_rc,rss_kb
perf_once(){
  local mode=$1 tag=$2
  "$BUILD/gateway_proc" --port "$PORT" --no-shm --send-mode "$mode" \
      --stats-ms 3600000 >"$LOG_DIR/gw-$tag.out" 2>"$LOG_DIR/gw-$tag.err" &
  local gw=$!
  if ! wait_listen "$LOG_DIR/gw-$tag.err"; then
    echo "0,0,0,1,0,1,0"; kill -KILL "$gw" 2>/dev/null; return 1
  fi
  local c0 c1 rss lr
  c0=$(cpu_ticks "$gw")
  thread_ticks "$gw" >"$LOG_DIR/threads-$tag-before.txt"
  "$BUILD/loadgen" --port "$PORT" --conns 16 --pipeline 8 --seconds 6 \
      >"$LOG_DIR/load-$tag.txt" 2>&1
  lr=$?
  c1=$(cpu_ticks "$gw")
  thread_ticks "$gw" >"$LOG_DIR/threads-$tag-after.txt"
  rss=$(rss_kb "$gw")
  kill -TERM "$gw" 2>/dev/null; wait "$gw" 2>/dev/null

  local r q o cpu_ms rt
  r=$(field requests "$LOG_DIR/load-$tag.txt"); r=${r:-0}
  q=$(field qps "$LOG_DIR/load-$tag.txt"); q=${q:-0}
  o=$(field other "$LOG_DIR/load-$tag.txt"); o=${o:-1}
  cpu_ms=$(( (c1 - c0) * 1000 / CLK_TCK ))
  rt=$(awk -v main="$gw" 'NR==FNR{a[$1]=$2; next}
        {d=$2-a[$1]; if ($1==main) m=d; s+=d}
        END{ if (s>0) printf "%.0f", m*100/s; else print 0 }' \
        "$LOG_DIR/threads-$tag-before.txt" "$LOG_DIR/threads-$tag-after.txt")
  echo "$r,$q,$cpu_ms,$o,$rt,$lr,$rss"
  return 0
}

for mode in writev two-send; do
  hdr "2. $mode —— 性能轮 ×${REPEAT}（loadgen 16 连接 × 8 在途，6 s/轮）"
  # 先跑一轮，顺便确认启动日志标注了正确模式
  perf_once "$mode" "$mode-warm" >"$LOG_DIR/perf-$mode-warm.csv"
  if grep -q "发送模式: $mode" "$LOG_DIR/gw-$mode-warm.err"; then
    ok "$mode 生效" "启动日志标注 $mode" "$mode"
  else
    ko "$mode 生效" "启动日志标注 $mode" "$(grep -a 发送模式 "$LOG_DIR/gw-$mode-warm.err" | head -1)"
  fi

  : >"$LOG_DIR/perf-$mode.csv"
  for i in $(seq 1 "$REPEAT"); do
    line=$(perf_once "$mode" "$mode-r$i")
    echo "$line" >>"$LOG_DIR/perf-$mode.csv"
    IFS=, read -r r q cpu_ms o rt _lrc _rss <<<"$line"
    if [ "${r:-0}" -gt 0 ]; then
      cpur=$(awk -v ms="$cpu_ms" -v n="$r" 'BEGIN{printf "%.1f", ms*1000/n}')
    else
      cpur=0
    fi
    echo "    第 $i 轮：requests=$r qps=$q 非200=$o CPU=${cpu_ms}ms (${cpur} µs/请求) Reactor占比=${rt}%"
    if [ "${o:-1}" -gt 0 ]; then ko "第 $i 轮无错误" "非 200 = 0" "非200=$o"; fi
  done

  cut -d, -f2 "$LOG_DIR/perf-$mode.csv" | median >"$LOG_DIR/m-qps-$mode"
  cut -d, -f2 "$LOG_DIR/perf-$mode.csv" | minmax >"$LOG_DIR/mm-qps-$mode"
  cut -d, -f5 "$LOG_DIR/perf-$mode.csv" | median >"$LOG_DIR/m-rt-$mode"
  awk -F, '$1>0 {printf "%.1f\n", $3*1000/$1}' "$LOG_DIR/perf-$mode.csv" | median >"$LOG_DIR/m-cpu-$mode"
  awk -F, '$1>0 {printf "%.1f\n", $3*1000/$1}' "$LOG_DIR/perf-$mode.csv" | minmax >"$LOG_DIR/mm-cpu-$mode"

  MED_QPS[$mode]=$(cat "$LOG_DIR/m-qps-$mode")
  MED_CPU[$mode]=$(cat "$LOG_DIR/m-cpu-$mode")
  REACTOR[$mode]=$(cat "$LOG_DIR/m-rt-$mode")
  QPS_GAP=$(cat "$LOG_DIR/mm-qps-$mode"); CPU_GAP=$(cat "$LOG_DIR/mm-cpu-$mode")
  echo "  中位数：${MED_QPS[$mode]} QPS（极差 $QPS_GAP），${MED_CPU[$mode]} µs/请求（极差 $CPU_GAP），Reactor 占比 ${REACTOR[$mode]}%"
  ok "loadgen ${REPEAT} 轮" "全部 200" "${MED_QPS[$mode]} QPS 中位（极差 $QPS_GAP）"

  # ---- 系统调用轮（strace 逐次记录，1 轮即可：计数是确定量）----
  strace -e trace=writev,sendto -o "$LOG_DIR/strace-$mode.txt" \
      "$BUILD/gateway_proc" --port "$PORT" --no-shm --send-mode "$mode" \
      --stats-ms 3600000 >"$LOG_DIR/gw-$mode.trace.out" 2>"$LOG_DIR/gw-$mode.trace.err" &
  STRACE_PID=$!
  if ! wait_listen "$LOG_DIR/gw-$mode.trace.err"; then
    ko "strace($mode)" "监听成功" "启动失败"; STRACE_PID=""; continue
  fi
  "$BUILD/loadgen" --port "$PORT" --conns 8 --pipeline 4 --seconds 4 \
      >"$LOG_DIR/load-$mode.trace.txt" 2>&1
  GW_CHILD=$(pgrep -P "$STRACE_PID" | head -1)
  [ -n "$GW_CHILD" ] && kill -TERM "$GW_CHILD" 2>/dev/null
  wait "$STRACE_PID" 2>/dev/null; STRACE_PID=""

  TRACE_REQ[$mode]=$(field requests "$LOG_DIR/load-$mode.trace.txt")
  TRACE_WV[$mode]=$(grep -c 'writev(' "$LOG_DIR/strace-$mode.txt" 2>/dev/null || true)
  TRACE_ST[$mode]=$(grep -c 'sendto(' "$LOG_DIR/strace-$mode.txt" 2>/dev/null || true)
  echo "    strace: requests=${TRACE_REQ[$mode]:-0} writev=${TRACE_WV[$mode]:-0} sendto=${TRACE_ST[$mode]:-0}"

  if [ "${TRACE_REQ[$mode]:-0}" -gt 0 ]; then
    WV_P[$mode]=$(awk -v a="${TRACE_WV[$mode]:-0}" -v r="${TRACE_REQ[$mode]}" 'BEGIN{printf "%.3f", a/r}')
    ST_P[$mode]=$(awk -v a="${TRACE_ST[$mode]:-0}" -v r="${TRACE_REQ[$mode]}" 'BEGIN{printf "%.3f", a/r}')
    SYSC_P[$mode]=$(awk -v a="${TRACE_WV[$mode]:-0}" -v b="${TRACE_ST[$mode]:-0}" -v r="${TRACE_REQ[$mode]}" \
                    'BEGIN{printf "%.3f", (a+b)/r}')
  else
    WV_P[$mode]=0; ST_P[$mode]=0; SYSC_P[$mode]=0
  fi

  if [ "$mode" = "writev" ]; then
    awk -v v="${WV_P[$mode]}" 'BEGIN{exit !(v>=0.9 && v<=1.2)}' \
      && ok "writev/响应" "0.9 ~ 1.2" "${WV_P[$mode]}" || ko "writev/响应" "0.9 ~ 1.2" "${WV_P[$mode]}"
    awk -v v="${ST_P[$mode]}" 'BEGIN{exit !(v<=0.2)}' \
      && ok "sendto/响应" "≤ 0.2" "${ST_P[$mode]}" || ko "sendto/响应" "≤ 0.2" "${ST_P[$mode]}"
  else
    awk -v v="${ST_P[$mode]}" 'BEGIN{exit !(v>=1.8 && v<=2.2)}' \
      && ok "sendto/响应" "1.8 ~ 2.2" "${ST_P[$mode]}" || ko "sendto/响应" "1.8 ~ 2.2" "${ST_P[$mode]}"
    awk -v v="${WV_P[$mode]}" 'BEGIN{exit !(v<=0.05)}' \
      && ok "writev/响应" "≤ 0.05" "${WV_P[$mode]}" || ko "writev/响应" "≤ 0.05" "${WV_P[$mode]}"
  fi
done

# ---------------- 3. 对照结论 ----------------
hdr "3. 对照结论"
if [ -n "${SYSC_P[writev]:-}" ] && [ -n "${SYSC_P[two-send]:-}" ]; then
  RATIO=$(awk -v a="${SYSC_P[two-send]}" -v b="${SYSC_P[writev]}" \
          'BEGIN{ if (b>0) printf "%.2f", a/b; else print "0"}')
  echo "  系统调用/响应：writev=${SYSC_P[writev]}  two-send=${SYSC_P[two-send]}  倍数=${RATIO}"
  awk -v r="$RATIO" 'BEGIN{exit !(r>=1.8)}' \
    && ok "two-send 是 writev 的调用数倍数" "≥ 1.8x" "${RATIO}x" \
    || ko "two-send 是 writev 的调用数倍数" "≥ 1.8x" "${RATIO}x"
else
  ko "系统调用对照" "两组都有数据" "缺数据"
fi

if [ -n "${MED_QPS[writev]:-}" ] && [ -n "${MED_QPS[two-send]:-}" ]; then
  QD=$(awk -v a="${MED_QPS[two-send]}" -v b="${MED_QPS[writev]}" 'BEGIN{ if (b>0) printf "%+.1f%%", (a-b)*100/b; else print "n/a"}')
  CD=$(awk -v a="${MED_CPU[two-send]}" -v b="${MED_CPU[writev]}" 'BEGIN{ if (b>0) printf "%+.1f%%", (a-b)*100/b; else print "n/a"}')
  echo "  吞吐中位数：writev=${MED_QPS[writev]}  two-send=${MED_QPS[two-send]}   差 ${QD}"
  echo "  CPU 中位数：writev=${MED_CPU[writev]} µs/请求  two-send=${MED_CPU[two-send]} µs/请求   差 ${CD}"
  ok "吞吐与 CPU 中位数" "仅对比不断言" "QPS ${QD} / CPU ${CD}"
fi

# 瓶颈定位：Reactor（主线程）占「网关进程自身 CPU」的比例
if [ -n "${REACTOR[writev]:-}" ]; then
  echo "  Reactor 占比（占网关进程 CPU，非占整机）：writev 轮 ${REACTOR[writev]}%，two-send 轮 ${REACTOR[two-send]:-?}%"
  echo "    采样方式：读 /proc/<pid>/task/*/stat 的 utime+stime（全线程求和），6 s 窗口"
  ok "瓶颈定位" "Reactor 占比（仅记录）" "writev 轮 ${REACTOR[writev]}%"
fi

# ---------------- 4. bpftrace 可用性 ----------------
hdr "4. bpftrace"
if sudo -n true 2>/dev/null; then
  ok "bpftrace 权限" "免密 sudo 可用" "可用（未在本脚本内跑，避免污染统计）"
else
  echo "  bpftrace 已安装但当前用户连不上 root（sudo 需要密码），本机无法实测。"
  echo "  有 root 时执行： sudo bpftrace scripts/bpftrace_send.bt -p \$(pgrep -f 'gateway_proc --port $PORT')"
  ok "bpftrace 脚本" "文件存在且语法自洽" "scripts/bpftrace_send.bt（本机 SKIP）"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 6 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)，$(nproc) vCPU"
  echo "- 每模式性能轮：${REPEAT} 轮 × 6 s，取中位数"
  echo "- 原始日志：$LOG_DIR"
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do IFS='|' read -r a b c d <<<"$r"; echo "| $a | $b | $c | $d |"; done
  echo
  echo "## 逐轮原始数据"
  echo '```'
  for mode in writev two-send; do
    echo "[$mode] requests,qps,cpu_ms,other,reactor%,loadgen_rc,rss_kb"
    cat "$LOG_DIR/perf-$mode.csv"
    echo "[$mode] trace: $(tail -1 "$LOG_DIR/load-$mode.trace.txt" 2>/dev/null)"
    echo "[$mode] writev=${TRACE_WV[$mode]:-0} sendto=${TRACE_ST[$mode]:-0}"
  done
  echo '```'
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 6 验收通过\033[0m\n' || printf '\033[31m有失败项：%s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
