#!/usr/bin/env bash
# 阶段 1 一键验证（在 Ubuntu 22.04 VM 内运行）
#
#   bash scripts/verify_stage1.sh
#
# 覆盖：
#   1. Release 构建 + ctest（crc16 / frame_parser）
#   2. ASan+UBSan 构建下跑解析器单测 + 真机 PTY 2000 帧
#   3. PTY 端到端 5 种模式，校验 stats 计数与注入量一致
#   4. 10 万帧长跑 + RSS 采样（解析器不随运行时长增长）
#
# 产物：logs/stage1-<时间戳>/（每个用例的 sensor/sim 原始日志 + report.md）
# 退出码：0 全通过；>0 失败项数
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
LOG_DIR="$ROOT/logs/stage1-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$LOG_DIR"

FAIL=0
ROWS=()

row() { ROWS+=("$1|$2|$3|$4"); }
ok()   { printf '  \033[32m[ OK ]\033[0m %-26s 期望 %-28s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "PASS"; }
ko()   { FAIL=$((FAIL+1)); printf '  \033[31m[FAIL]\033[0m %-26s 期望 %-28s 实际 %s\n' "$1" "$2" "$3"; row "$1" "$2" "$3" "FAIL"; }
hdr()  { printf '\n\033[1m%s\033[0m\n' "$*"; }

need() {
  command -v "$1" >/dev/null 2>&1 || { echo "缺少依赖: $1（先跑 scripts/env_check.sh）" >&2; exit 1; }
}
need cmake; need g++; need python3

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

SOCAT_PID=""
SENSOR_PID=""
cleanup() {
  [ -n "$SENSOR_PID" ] && kill -KILL "$SENSOR_PID" 2>/dev/null
  [ -n "$SOCAT_PID" ]  && kill -KILL "$SOCAT_PID"  2>/dev/null
}
trap cleanup EXIT INT TERM

# ---------------- 工具函数 ----------------
start_ptys() {  # 设置 SIM_PTY / SENSOR_PTY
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
  GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)

SOCAT_PID=""
}

# 从 "[stats] in=..B ok=.. crc_err=.. ..." 里取字段
field() {  # $1=line $2=key
  printf '%s\n' "$1" | tr ' ' '\n' | awk -F= -v k="$2" '$1==k{print $2; exit}'
}

# 取纯数字（resync 字段带单位 B）
field_num() {
  local v
  v=$(field "$1" "$2" | tr -dc '0-9')
  printf '%s' "${v:-0}"
}

rss_kb() { awk '/^VmRSS:/{print $2}' "/proc/$1/status" 2>/dev/null || echo 0; }

# run_case <mode> <count> <rate> <sensor_bin> <tag>
# 结果写入全局 LAST_OK / LAST_CRC / LAST_LEN / LAST_VER / LAST_RESYNC / LAST_BUFOVF
run_case() {
  local mode=$1 count=$2 rate=$3 bin=$4 tag=$5
  LAST_OK=0; LAST_CRC=0; LAST_LEN=0; LAST_VER=0; LAST_RESYNC=0; LAST_BUFOVF=0; LAST_LINE=""

  if ! start_ptys; then
    LAST_LINE="socat 无法创建 PTY"
    return 1
  fi

  local out="$LOG_DIR/${tag}-sensor.log"
  "$bin" --device "$SENSOR_PTY" --stats-ms 3600000 >"$out" 2>&1 &
  SENSOR_PID=$!

  local i
  for i in $(seq 1 100); do
    grep -q '已打开' "$out" 2>/dev/null && break
    sleep 0.05
  done
  if ! kill -0 "$SENSOR_PID" 2>/dev/null; then
    LAST_LINE="sensor_proc 启动失败"
    cat "$out" >>"$LOG_DIR/errors.log" 2>/dev/null
    stop_ptys
    return 1
  fi

  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --mode "$mode" --count "$count" \
      --rate "$rate" >"$LOG_DIR/${tag}-sim.log" 2>&1

  sleep 0.4   # 让传感器把最后一批数据读完
  kill -TERM "$SENSOR_PID" 2>/dev/null
  wait "$SENSOR_PID" 2>/dev/null
  SENSOR_PID=""
  stop_ptys

  LAST_LINE=$(grep -a '^\[stats\]' "$out" | tail -1)
  if [ -z "$LAST_LINE" ]; then
    return 1
  fi
  LAST_OK=$(field_num "$LAST_LINE" ok)
  LAST_CRC=$(field_num "$LAST_LINE" crc_err)
  LAST_LEN=$(field_num "$LAST_LINE" len_err)
  LAST_VER=$(field_num "$LAST_LINE" ver_err)
  LAST_RESYNC=$(field_num "$LAST_LINE" resync)
  LAST_BUFOVF=$(field_num "$LAST_LINE" buf_ovf)
  return 0
}

# ---------------- 1. 构建 + 单测 ----------------
hdr "1. Release 构建与单测"
if cmake -S "$ROOT" -B "$BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG_DIR/cmake.log" 2>&1 \
   && cmake --build "$BUILD" >>"$LOG_DIR/cmake.log" 2>&1; then
  ok "构建" "成功" "成功"
else
  ko "构建" "成功" "失败（见 logs/.../cmake.log）"
  echo "构建失败，后续跳过"; exit 1
fi

for t in crc16 frame_parser; do
  if ( cd "$BUILD" && ctest -R "^${t}$" --output-on-failure >"$LOG_DIR/ctest-${t}.log" 2>&1 ); then
    ok "ctest ${t}" "PASS" "PASS"
  else
    ko "ctest ${t}" "PASS" "FAIL"
    tail -20 "$LOG_DIR/ctest-${t}.log"
  fi
done

# ---------------- 2. PTY 端到端 ----------------
hdr "2. PTY 端到端（真实虚拟串口）"
if ! command -v socat >/dev/null 2>&1; then
  echo "  未安装 socat：改用 Python pty + 真实 sensor_proc（tests/integration_pty.py）"
  python3 "$ROOT/tests/integration_pty.py" --bin "$BUILD/sensor_proc" \
      >"$LOG_DIR/pty-integration.log" 2>&1
  prc=$?
  sed -n '/^| 项/,$p' "$LOG_DIR/pty-integration.log"
  if [ "$prc" -eq 0 ]; then
    ok "PTY 端到端（python pty，7 项）" "全部 PASS" "全部 PASS"
  else
    ko "PTY 端到端（python pty，7 项）" "全部 PASS" "失败 ${prc} 项"
  fi
else

# normal：5000 帧，零错误
if run_case normal 5000 4000 "$BUILD/sensor_proc" normal; then
  if [ "$LAST_OK" -eq 5000 ] && [ "$LAST_CRC" -eq 0 ] && [ "$LAST_LEN" -eq 0 ] \
     && [ "$LAST_VER" -eq 0 ] && [ "$LAST_RESYNC" -eq 0 ]; then
    ok "normal 5000 帧" "ok=5000 全 0 错误" "ok=$LAST_OK crc=$LAST_CRC resync=$LAST_RESYNC"
  else
    ko "normal 5000 帧" "ok=5000 全 0 错误" "ok=$LAST_OK crc=$LAST_CRC len=$LAST_LEN ver=$LAST_VER resync=$LAST_RESYNC"
  fi
else
  ko "normal 5000 帧" "有 stats 输出" "无 stats：$LAST_LINE"
fi

# badcrc：1000 帧，每 10 帧坏 1 个 -> ok=900 crc_err=100
if run_case badcrc 1000 3000 "$BUILD/sensor_proc" badcrc; then
  if [ "$LAST_OK" -eq 900 ] && [ "$LAST_CRC" -eq 100 ]; then
    ok "badcrc 注入对齐" "ok=900 crc_err=100" "ok=$LAST_OK crc_err=$LAST_CRC"
  else
    ko "badcrc 注入对齐" "ok=900 crc_err=100" "ok=$LAST_OK crc_err=$LAST_CRC"
  fi
else
  ko "badcrc 注入对齐" "有 stats 输出" "无 stats：$LAST_LINE"
fi

# half：2000 帧全拆两段
if run_case half 2000 2000 "$BUILD/sensor_proc" half; then
  if [ "$LAST_OK" -eq 2000 ] && [ "$LAST_CRC" -eq 0 ] && [ "$LAST_LEN" -eq 0 ]; then
    ok "half 2000 帧" "ok=2000 无错" "ok=$LAST_OK crc=$LAST_CRC"
  else
    ko "half 2000 帧" "ok=2000 无错" "ok=$LAST_OK crc=$LAST_CRC len=$LAST_LEN"
  fi
else
  ko "half 2000 帧" "有 stats 输出" "无 stats：$LAST_LINE"
fi

# sticky：2000 帧粘包
if run_case sticky 2000 2000 "$BUILD/sensor_proc" sticky; then
  if [ "$LAST_OK" -eq 2000 ] && [ "$LAST_CRC" -eq 0 ]; then
    ok "sticky 2000 帧" "ok=2000 无错" "ok=$LAST_OK crc=$LAST_CRC"
  else
    ko "sticky 2000 帧" "ok=2000 无错" "ok=$LAST_OK crc=$LAST_CRC"
  fi
else
  ko "sticky 2000 帧" "有 stats 输出" "无 stats：$LAST_LINE"
fi

# noise：2000 帧，垃圾被吃掉
if run_case noise 2000 2000 "$BUILD/sensor_proc" noise; then
  if [ "$LAST_OK" -eq 2000 ] && [ "$LAST_CRC" -eq 0 ] && [ "$LAST_RESYNC" -gt 0 ]; then
    ok "noise 重同步" "ok=2000 resync>0" "ok=$LAST_OK resync=$LAST_RESYNC"
  else
    ko "noise 重同步" "ok=2000 resync>0" "ok=$LAST_OK crc=$LAST_CRC resync=$LAST_RESYNC"
  fi
else
  ko "noise 重同步" "有 stats 输出" "无 stats：$LAST_LINE"
fi

# ---------------- 3. 10 万帧长跑 + RSS ----------------
hdr "3. 10 万帧长跑与内存"
if start_ptys; then
  out="$LOG_DIR/stress-sensor.log"
  "$BUILD/sensor_proc" --device "$SENSOR_PTY" --stats-ms 3600000 >"$out" 2>&1 &
  SENSOR_PID=$!
  for i in $(seq 1 100); do grep -q '已打开' "$out" 2>/dev/null && break; sleep 0.05; done

  sleep 1
  rss_start=$(rss_kb "$SENSOR_PID")

  python3 "$ROOT/tools/sensor_sim.py" --device "$SIM_PTY" --mode normal --count 100000 \
      --rate 12000 >"$LOG_DIR/stress-sim.log" 2>&1

  rss_end=$(rss_kb "$SENSOR_PID")
  sleep 0.4
  kill -TERM "$SENSOR_PID" 2>/dev/null
  wait "$SENSOR_PID" 2>/dev/null
  SENSOR_PID=""
  stop_ptys

  line=$(grep -a '^\[stats\]' "$out" | tail -1)
  n_ok=$(field_num "$line" ok); n_crc=$(field_num "$line" crc_err); n_len=$(field_num "$line" len_err)
  growth=$(( rss_end - rss_start ))

  if [ "$n_ok" -eq 100000 ] && [ "$n_crc" -eq 0 ] && [ "$n_len" -eq 0 ]; then
    ok "10 万帧" "ok=100000 无错误" "ok=$n_ok crc=$n_crc len=$n_len"
  else
    ko "10 万帧" "ok=100000 无错误" "ok=$n_ok crc=$n_crc len=$n_len"
  fi

  if [ "$growth" -lt 2048 ]; then
    ok "RSS 增长" "< 2048 KB" "${growth} KB（${rss_start} -> ${rss_end}）"
  else
    ko "RSS 增长" "< 2048 KB" "${growth} KB（${rss_start} -> ${rss_end}）"
  fi
else
  ko "10 万帧" "PTY 可用" "socat 失败"
fi

fi

# ---------------- 4. ASan + UBSan ----------------
hdr "4. ASan + UBSan"
ASAN_BUILD="$ROOT/build-asan"
if cmake -S "$ROOT" -B "$ASAN_BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Debug -DEDGE_SANITIZE=ON \
        >"$LOG_DIR/cmake-asan.log" 2>&1 \
   && cmake --build "$ASAN_BUILD" >>"$LOG_DIR/cmake-asan.log" 2>&1; then
  ok "ASan 构建" "成功" "成功"

  if ( cd "$ASAN_BUILD" && ctest -R '^frame_parser$' --output-on-failure \
        >"$LOG_DIR/ctest-asan.log" 2>&1 ); then
    ok "ASan 单测" "PASS" "PASS"
  else
    ko "ASan 单测" "PASS" "FAIL（见 logs/.../ctest-asan.log）"
  fi

  if command -v socat >/dev/null 2>&1; then
    if run_case normal 2000 2000 "$ASAN_BUILD/sensor_proc" asan; then
      if grep -q 'ERROR: AddressSanitizer\|runtime error:' "$LOG_DIR/asan-sensor.log"; then
        ko "ASan 实跑" "无报告" "有 sanitizer 报告"
        grep -m3 'ERROR: AddressSanitizer\|runtime error:' "$LOG_DIR/asan-sensor.log" >&2
      elif [ "$LAST_OK" -eq 2000 ]; then
        ok "ASan 实跑 2000 帧" "无 sanitizer 报告" "ok=$LAST_OK 无报告"
      else
        ko "ASan 实跑 2000 帧" "ok=2000" "ok=$LAST_OK"
      fi
    else
      ko "ASan 实跑 2000 帧" "有 stats" "无 stats：$LAST_LINE"
    fi
  else
    python3 "$ROOT/tests/integration_pty.py" --bin "$ASAN_BUILD/sensor_proc" --skip-stress \
        >"$LOG_DIR/asan-integration.log" 2>&1
    arc=$?
    if grep -q 'ERROR: AddressSanitizer\|runtime error:' "$LOG_DIR/asan-integration.log"; then
      ko "ASan 实跑（python pty）" "无报告" "有 sanitizer 报告"
      grep -m3 'ERROR: AddressSanitizer\|runtime error:' "$LOG_DIR/asan-integration.log" >&2
    elif [ "$arc" -eq 0 ]; then
      ok "ASan 实跑（python pty）" "无 sanitizer 报告" "5 模式全 PASS 无报告"
    else
      ko "ASan 实跑（python pty）" "全部 PASS" "失败 ${arc} 项"
    fi
  fi
else
  ko "ASan 构建" "成功" "失败（缺 libasan/libubsan？）"
fi

# ---------------- 报告 ----------------
hdr "汇总"
{
  echo "# 阶段 1 验证报告"
  echo
  echo "- 时间：$(date '+%Y-%m-%d %H:%M:%S')"
  echo "- 主机：$(uname -srm)"
  echo "- 构建：$BUILD"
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
if [ "$FAIL" -eq 0 ]; then
  printf '\033[32m阶段 1 验收通过，可以把 logs/stage1-*/report.md 作为证据保留\033[0m\n'
else
  printf '\033[31m有失败项，先看 %s/ 下的原始日志\033[0m\n' "$LOG_DIR"
fi
exit "$FAIL"
