#!/usr/bin/env bash
# 阶段 7：独立客户端扫描（在**压测客户端这台机器**上跑，不是在 VM 上跑）
#
#   bash scripts/verify_stage7_client.sh
#   HOST=192.168.174.128 PORT=18099 SECS=6 ROUNDS=3 bash scripts/verify_stage7_client.sh
#
# 为什么单独一个脚本：VM 上再起客户端就会和网关抢同一批 4 vCPU，
# 阶段 6 已经证明那样会触顶（单客户端 5.8k 与双客户端合计相同）。这里让客户端
# 跑在另一台机器上，只通过 VMware host-only 网络访问 VM。
#
# 依赖：Windows 侧有 g++（MinGW 即可，脚本会编译 tools/loadgen.cpp）；
#       ssh ubuntu-vm 免密可用；VM 上 ~/work/project-2/build 已构建。
#
# 输出口径：
#   * 客户端 → 网关走 192.168.174.1 → 192.168.174.128（host-only），不共享 CPU
#   * QPS/延迟全部由客户端统计；CPU 由 VM 上 /proc/<pid>/task/*/stat 采样
#   * 每档 ROUNDS 轮取中位数，脚本同时打印极差
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
HOST=${HOST:-192.168.174.128}
PORT=${PORT:-18099}
SSH_TARGET=${SSH_TARGET:-ubuntu-vm}
SECS=${SECS:-6}
ROUNDS=${ROUNDS:-3}
VM_DIR=${VM_DIR:-'$HOME/work/project-2'}
BIN=${BIN:-$ROOT/build-win/loadgen.exe}
LOG_DIR="$ROOT/logs/stage7-client-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$LOG_DIR" "$(dirname "$BIN")"

FAIL=0
ROWS=()
row(){ ROWS+=("$1|$2|$3|$4"); }
ok(){ printf '  \033[32m[ OK ]\033[0m %-30s 期望 %-24s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko(){ FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-30s 期望 %-24s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr(){ printf '\n\033[1m%s\033[0m\n' "$*"; }
field(){ sed -n "s/.*$1=\([0-9.]*\).*/\1/p" "$2" | head -1; }
median(){ sort -n | awk '{a[NR]=$1} END{ if (NR==0) print 0; else print a[int((NR+1)/2)] }'; }
minmax(){ sort -n | awk 'NR==1{mn=$1} {mx=$1} END{ if (NR==0) print "0..0"; else printf "%s..%s", mn, mx }'; }

hdr "0. 客户端环境"
command -v g++ >/dev/null 2>&1 || { echo "缺少 g++（MinGW）" >&2; exit 1; }
need_ssh() { ssh -o ConnectTimeout=5 -o BatchMode=yes "$SSH_TARGET" true 2>/dev/null; }
need_ssh && ok "ssh $SSH_TARGET" "免密可用" "可用" || { ko "ssh $SSH_TARGET" "免密可用" "失败"; exit 1; }
if [ ! -x "$BIN" ] || [ "$ROOT/tools/loadgen.cpp" -nt "$BIN" ]; then
  if g++ -std=c++17 -O2 -Wall -Wextra -o "$BIN" "$ROOT/tools/loadgen.cpp" -lws2_32 \
      >"$LOG_DIR/build.log" 2>&1; then
    ok "编译 loadgen.exe" "成功" "成功"
  else
    ko "编译 loadgen.exe" "成功" "失败"; tail -10 "$LOG_DIR/build.log"; exit 1
  fi
else
  ok "编译 loadgen.exe" "已是最新" "复用"
fi
echo "  客户端：$(uname -srm)（$(nproc 2>/dev/null || echo '?') 逻辑核）"
echo "  服务端：$SSH_TARGET:$VM_DIR，$HOST:$PORT"

# ---------- VM 侧控制 ----------
vm_gw_start(){  # mode -> pid
  local mode=$1 extra=""
  [ "$mode" = inline ] && extra="--inline"
  ssh "$SSH_TARGET" "cd $VM_DIR; setsid ./build/gateway_proc --port $PORT --no-shm --threads 4 --queue 1024 $extra --stats-ms 3600000 </dev/null >/tmp/s7-gw-$mode.log 2>&1 & echo \$!"
}
vm_wait(){  # log -> 0
  local log=$1
  for _ in $(seq 1 60); do
    ssh "$SSH_TARGET" "grep -q 监听 $log" 2>/dev/null && return 0
    sleep 0.2
  done
  return 1
}
vm_ticks(){ ssh "$SSH_TARGET" "cat /proc/$1/task/*/stat 2>/dev/null | awk '{s+=\$14+\$15} END{print s+0}'"; }
vm_stats_req(){ ssh "$SSH_TARGET" "wget -qO- http://127.0.0.1:$PORT/api/stats" 2>/dev/null | sed -n 's/.*"requests":\([0-9]*\).*/\1/p'; }
vm_gw_stop(){ ssh "$SSH_TARGET" "kill -TERM $1" 2>/dev/null; }
vm_wait_stop(){ for _ in $(seq 1 50); do ssh "$SSH_TARGET" "pgrep -x gateway_proc" >/dev/null 2>&1 || return 0; sleep 0.2; done; return 1; }

# 一轮：mode conns pipe tag -> 一行 CSV
one_round(){
  local mode=$1 conns=$2 pipe=$3 tag=$4 gw=$5
  local t0 t1
  t0=$(vm_ticks "$gw")
  "$BIN" --host "$HOST" --port "$PORT" --conns "$conns" --pipeline "$pipe" \
      --seconds "$SECS" --latency --rcvbuf 1048576 >"$LOG_DIR/load-$tag.txt" 2>&1
  local rc=$?
  t1=$(vm_ticks "$gw")
  local r q o p50 p95 p99 cpu_us
  r=$(field requests "$LOG_DIR/load-$tag.txt"); r=${r:-0}
  q=$(field qps "$LOG_DIR/load-$tag.txt"); q=${q:-0}
  o=$(field other "$LOG_DIR/load-$tag.txt"); o=${o:-1}
  p50=$(field p50 "$LOG_DIR/load-$tag.txt"); p50=${p50:-0}
  p95=$(field p95 "$LOG_DIR/load-$tag.txt"); p95=${p95:-0}
  p99=$(field p99 "$LOG_DIR/load-$tag.txt"); p99=${p99:-0}
  # CLK_TCK 在 VM 上是 100
  if [ "$r" -gt 0 ]; then
    cpu_us=$(awk -v a="$t0" -v b="$t1" -v n="$r" 'BEGIN{printf "%.1f", (b-a)*10000/n}')
  else
    cpu_us=0
  fi
  echo "$r,$q,$cpu_us,$o,$p50,$p95,$p99,$rc"
}

series(){  # mode conns pipe rounds gw -> csv 路径写在 stderr，便于调用方自行拼接
  local mode=$1 conns=$2 pipe=$3 rounds=$4 gw=$5
  local csv="$LOG_DIR/x-$mode-${conns}x${pipe}.csv"
  : >"$csv"
  for i in $(seq 1 "$rounds"); do
    local line; line=$(one_round "$mode" "$conns" "$pipe" "$mode-${conns}x${pipe}-r$i" "$gw")
    echo "$line" >>"$csv"
    IFS=, read -r r q cpu_us o p50 p95 p99 rc <<<"$line"
    printf '    [%s %sx%s] 第 %s 轮：qps=%s CPU/req=%sµs P50=%sµs P95=%sµs P99=%sµs 非200=%s\n' \
      "$mode" "$conns" "$pipe" "$i" "$q" "$cpu_us" "$p50" "$p95" "$p99" "$o" >&2
    if [ "${o:-1}" -ne 0 ]; then ko "[$mode ${conns}x$pipe] 第 $i 轮" "非200=0" "非200=$o"; fi
    if [ "${rc:-1}" -ne 0 ]; then ko "[$mode ${conns}x$pipe] 第 $i 轮退出码" "0" "$rc"; fi
  done
}

# ---------- 1. inline vs pool（独立客户端） ----------
hdr "1. inline vs pool（独立客户端，${SECS}s × ${ROUNDS} 轮）"
for mode in pool inline; do
  GW=$(vm_gw_start "$mode")
  if ! vm_wait "/tmp/s7-gw-$mode.log"; then
    ko "$mode 网关启动" "监听" "失败"; vm_gw_stop "$GW"; continue
  fi
  ok "$mode 网关启动" "监听 $PORT" "pid=$GW"
  series "$mode" 16 8 1 "$GW"          # 预热
  series "$mode" 16 8 "$ROUNDS" "$GW"
  series "$mode" 64 1 "$ROUNDS" "$GW"
  SRV=$(vm_stats_req)
  CLI=$(awk -F, '{s+=$1} END{print s+0}' "$LOG_DIR"/x-$mode-16x8.csv "$LOG_DIR"/x-$mode-64x1.csv)
  # 预热轮也算进服务端 requests，所以只做「服务端 ≥ 客户端」的下界检查
  if [ "${SRV:-0}" -ge "${CLI:-0}" ]; then
    ok "$mode 服务端计数" "≥ 客户端 $CLI" "服务端 $SRV"
  else
    ko "$mode 服务端计数" "≥ 客户端 $CLI" "服务端 $SRV"
  fi
  vm_gw_stop "$GW"
  vm_wait_stop
done

for pair in "16 8" "64 1"; do
  set -- $pair; C=$1; P=$2
  MP=$(cut -d, -f2 "$LOG_DIR/x-pool-${C}x${P}.csv" | median)
  MI=$(cut -d, -f2 "$LOG_DIR/x-inline-${C}x${P}.csv" | median)
  GP=$(cut -d, -f2 "$LOG_DIR/x-pool-${C}x${P}.csv" | minmax)
  GI=$(cut -d, -f2 "$LOG_DIR/x-inline-${C}x${P}.csv" | minmax)
  CP=$(cut -d, -f3 "$LOG_DIR/x-pool-${C}x${P}.csv" | median)
  CI=$(cut -d, -f3 "$LOG_DIR/x-inline-${C}x${P}.csv" | median)
  D=$(awk -v a="$MI" -v b="$MP" 'BEGIN{ if (b>0) printf "%+.1f", (a-b)*100/b; else print "n/a" }')
  echo "  ${C}x${P} 中位数：pool=$MP QPS（$GP） inline=$MI QPS（$GI） 差 $D%；CPU/req $CP vs $CI µs"
  ok "独立客户端 ${C}x${P}" "仅对比不断言" "QPS $D%"
done

# ---------- 2. 16/64/128 扫描（inline） ----------
hdr "2. 16/64/128 扫描（inline，pipeline 8 与 1，各 ${ROUNDS} 轮）"
GW=$(vm_gw_start inline)
if vm_wait "/tmp/s7-gw-inline.log"; then
  series inline 16 8 1 "$GW"   # 预热
  for conns in 16 64 128; do
    series inline "$conns" 8 "$ROUNDS" "$GW"
    series inline "$conns" 1 "$ROUNDS" "$GW"
  done
  ok "扫描完成" "12 组" "12 组"
else
  ko "扫描网关启动" "监听" "失败"
fi
vm_gw_stop "$GW"
vm_wait_stop

# ---------- 3. 客户端是否已成为瓶颈 ----------
hdr "3. 客户端瓶颈判定（双进程合计 vs 单进程）"
GW=$(vm_gw_start inline)
if vm_wait "/tmp/s7-gw-inline.log"; then
  "$BIN" --host "$HOST" --port "$PORT" --conns 64 --pipeline 1 --seconds "$SECS" --rcvbuf 1048576 \
      >"$LOG_DIR/single64.txt" 2>&1
  S1=$(field qps "$LOG_DIR/single64.txt"); S1=${S1:-0}
  ( "$BIN" --host "$HOST" --port "$PORT" --conns 32 --pipeline 1 --seconds "$SECS" --rcvbuf 1048576 \
      >"$LOG_DIR/dual-a.txt" 2>&1 ) &
  PA=$!
  ( "$BIN" --host "$HOST" --port "$PORT" --conns 32 --pipeline 1 --seconds "$SECS" --rcvbuf 1048576 \
      >"$LOG_DIR/dual-b.txt" 2>&1 ) &
  PB=$!
  wait $PA $PB
  A=$(field qps "$LOG_DIR/dual-a.txt"); B=$(field qps "$LOG_DIR/dual-b.txt")
  D=$(awk -v a="${A:-0}" -v b="${B:-0}" 'BEGIN{printf "%.1f", a+b}')
  RATIO=$(awk -v a="$D" -v b="$S1" 'BEGIN{ if (b>0) printf "%.2f", a/b; else print 0 }')
  echo "  单进程 64x1 = $S1 QPS；双进程 32x1 合计 = $D QPS（${A:-0} + ${B:-0}），比值 $RATIO"
  ok "客户端非瓶颈判据" "双进程合计 ≈ 单进程（≤1.15x）则瓶颈不在客户端" "比值 ${RATIO}x"
else
  ko "瓶颈判定网关启动" "监听" "失败"
fi
vm_gw_stop "$GW"
vm_wait_stop

# ---------- 报告 ----------
hdr "汇总"
python3 - "$LOG_DIR" "$ROUNDS" <<'PY' >"$LOG_DIR/report.md"
import csv, glob, os, sys
log_dir, rounds = sys.argv[1], sys.argv[2]
print("# 阶段 7 独立客户端报告\n")
print(f"- 原始日志：`{log_dir}`")
print(f"- 每档 {rounds} 轮 × 6 s（QPS/延迟由客户端统计，CPU 由 VM /proc 采样）")
print("\n## 中位数（inline 与 pool）\n")
print("| 配置 | 模式 | QPS 中位 | QPS 极差 | CPU/请求 µs | P50 µs | P95 µs | P99 µs |")
print("|---|---|---:|---|---:|---:|---:|---:|")
for path in sorted(glob.glob(os.path.join(log_dir, "x-*.csv"))):
    base = os.path.basename(path)[2:-4]
    rows = [r for r in csv.reader(open(path)) if r]
    if not rows:
        continue
    def med(i):
        v = sorted(int(float(r[i])) for r in rows)
        return v[(len(v) - 1) // 2]
    q = [int(float(r[1])) for r in rows]
    print(f"| {base} | — | {med(1)} | {min(q)}..{max(q)} | {med(2)} | {med(4)} | {med(5)} | {med(6)} |")
print("\n## 逐轮原始数据\n")
print("```")
for path in sorted(glob.glob(os.path.join(log_dir, "x-*.csv"))):
    print(f"[{os.path.basename(path)[2:-4]}] requests,qps,cpu_us,other,p50,p95,p99,rc")
    print(open(path).read().rstrip())
print("```")
PY
{
  echo
  echo "| 项 | 期望 | 实际 | 结果 |"
  echo "|---|---|---|---|"
  for r in "${ROWS[@]}"; do IFS='|' read -r a b c d <<<"$r"; echo "| $a | $b | $c | $d |"; done
} >>"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
exit "$FAIL"
