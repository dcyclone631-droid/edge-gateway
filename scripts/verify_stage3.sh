#!/usr/bin/env bash
# 阶段 3 一键验证：单 Reactor + epoll ET
#
#   bash scripts/verify_stage3.sh
#
# 覆盖：构建 + 4 个单测 → 启动网关 → 单次/分段/并发/空闲回收/FD 稳定 → SIGTERM 优雅退出
# 退出码 = 失败项数
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage3-$(date +%Y%m%d-%H%M%S)"
PORT=${PORT:-18080}
IDLE_MS=${IDLE_MS:-2000}
mkdir -p "$LOG_DIR"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

FAIL=0
ROWS=()
row() { ROWS+=("$1|$2|$3|$4"); }
ok()  { printf '  \033[32m[ OK ]\033[0m %-22s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko()  { FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-22s 期望 %-26s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr() { printf '\n\033[1m%s\033[0m\n' "$*"; }
need(){ command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1" >&2; exit 1; }; }

need cmake; need g++; need python3

GW_PID=""
cleanup() { [ -n "$GW_PID" ] && kill -KILL "$GW_PID" 2>/dev/null; }
trap cleanup EXIT INT TERM

# ---------------- 1. 构建与单测 ----------------
hdr "1. 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败（见 cmake.log）"; exit 1
fi

for t in crc16 frame_parser shm_ring event_loop; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"
    tail -15 "$LOG_DIR/ctest-${t}.log"
  fi
done

# ---------------- 2. 启动网关 ----------------
hdr "2. 启动网关（port=$PORT idle=${IDLE_MS}ms）"
"$BUILD/gateway_proc" --port "$PORT" --idle-ms "$IDLE_MS" --stats-ms 1000 \
    >"$LOG_DIR/gateway.out" 2>"$LOG_DIR/gateway.err" &
GW_PID=$!
up=0
for i in $(seq 1 100); do
  grep -q '监听' "$LOG_DIR/gateway.err" 2>/dev/null && { up=1; break; }
  kill -0 "$GW_PID" 2>/dev/null || break
  sleep 0.05
done
if [ "$up" -eq 1 ]; then
  ok "监听启动" "监听 $PORT" "已监听"
else
  ko "监听启动" "监听 $PORT" "启动失败"
  tail -5 "$LOG_DIR/gateway.err"
  sed -e 's/^/| /' /dev/null
  exit "$FAIL"
fi

# ---------------- 3. 功能检查 ----------------
hdr "3. 功能检查"
python3 "$ROOT/tools/check_stage3.py" --port "$PORT" --pid "$GW_PID" --idle-ms "$IDLE_MS" \
    >"$LOG_DIR/check.log" 2>&1
CHK_RC=$?
sed -e 's/^/  /' "$LOG_DIR/check.log" | grep -E '^\s+\[(PASS|FAIL)\]|^\s{4}|失败项'
# 把脚本内部的用例结论汇总成一行
if [ "$CHK_RC" -eq 0 ]; then
  ok "check_stage3.py" "全部 PASS" "全部 PASS"
else
  ko "check_stage3.py" "全部 PASS" "失败 ${CHK_RC} 项"
fi

# ---------------- 4. 优雅退出 ----------------
hdr "4. SIGTERM 优雅退出"
T0=$(date +%s%N)
kill -TERM "$GW_PID" 2>/dev/null
WAITED=0
while kill -0 "$GW_PID" 2>/dev/null; do
  sleep 0.05
  WAITED=$((WAITED + 1))
  [ "$WAITED" -gt 100 ] && break
done
T1=$(date +%s%N)
COST_MS=$(( (T1 - T0) / 1000000 ))

if ! kill -0 "$GW_PID" 2>/dev/null; then
  wait "$GW_PID" 2>/dev/null
  RC=$?
  if [ "$RC" -eq 0 ]; then
    ok "退出码" "0（≤2s）" "0（${COST_MS}ms）"
  else
    ko "退出码" "0" "$RC（${COST_MS}ms）"
  fi
  if grep -q '收到信号 15' "$LOG_DIR/gateway.err"; then
    ok "signalfd 处理" "记录 SIGTERM" "已记录"
  else
    ko "signalfd 处理" "记录 SIGTERM" "未记录"
  fi
  if grep -q '\[gateway\](final)' "$LOG_DIR/gateway.out"; then
    ok "退出前打最终统计" "有 final 行" "有"
  else
    ko "退出前打最终统计" "有 final 行" "无"
  fi
else
  ko "退出" "≤2s 退出" "仍存活"
  kill -KILL "$GW_PID" 2>/dev/null
fi
GW_PID=""

# ---------------- 5. FD 与统计 ----------------
hdr "5. 运行期统计"
FINAL_LINE=$(grep -a '\[gateway\](final)' "$LOG_DIR/gateway.out" | tail -1)
echo "  $FINAL_LINE"
REQS=$(printf '%s\n' "$FINAL_LINE" | tr ' ' '\n' | awk -F= '$1=="requests"{print $2}')
if [ "${REQS:-0}" -gt 0 ]; then
  ok "请求计数" "> 0" "requests=$REQS"
else
  ko "请求计数" "> 0" "requests=${REQS:-0}"
fi
if grep -q 'fd 耗尽' "$LOG_DIR/gateway.err"; then
  ko "无 fd 耗尽" "未出现" "出现"
else
  ok "无 fd 耗尽" "未出现" "未出现"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 3 验证报告"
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
  echo
  echo "## 明细（check_stage3.py）"
  echo '```'
  sed -e 's/\x1b\[[0-9;]*m//g' "$LOG_DIR/check.log"
  echo '```'
} >"$LOG_DIR/report.md"
cat "$LOG_DIR/report.md"
printf '\n失败项：%d\n' "$FAIL"
[ "$FAIL" -eq 0 ] && printf '\033[32m阶段 3 验收通过\033[0m\n' || printf '\033[31m有失败项，见 %s\033[0m\n' "$LOG_DIR"
exit "$FAIL"
