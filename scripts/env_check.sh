#!/usr/bin/env bash
# 项目二 / 阶段 0 环境自检脚本（Ubuntu 22.04）
# 用法:  bash env_check.sh
# 退出码: 0 = 全部通过（可有 WARN）；>0 = FAIL 项数量
# 依赖: bash + python3（无第三方包）

set -u

FAIL=0
WARN=0
ok()   { printf '  \033[32m[ OK ]\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m[FAIL]\033[0m %s\n' "$*"; FAIL=$((FAIL+1)); }
warn() { printf '  \033[33m[WARN]\033[0m %s\n' "$*"; WARN=$((WARN+1)); }
hdr()  { printf '\n\033[1m%s\033[0m\n' "$*"; }
have() { command -v "$1" >/dev/null 2>&1; }

# ---------- 1. 系统 ----------
hdr "1. 系统与虚拟化"
if [ -r /etc/os-release ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  printf '  %s\n' "${PRETTY_NAME:-unknown}"
  case "${VERSION_ID:-}" in
    22.04) ok "发行版为 Ubuntu 22.04" ;;
    *)     warn "非 22.04，注意 bpftrace / valgrind 版本差异" ;;
  esac
else
  bad "无法读取 /etc/os-release，确认是否为 Ubuntu"
fi

if have systemd-detect-virt; then
  v=$(systemd-detect-virt 2>/dev/null || true)
  if [ "$v" = "none" ]; then warn "看起来是物理机（预期为 VM）"; else ok "虚拟化类型: $v"; fi
fi

# ---------- 2. 资源 ----------
hdr "2. 计算资源"
cpu=$(nproc)
mem_mb=$(awk '/^MemTotal:/{printf "%d", $2/1024}' /proc/meminfo)
[ "$cpu" -ge 2 ]   && ok "CPU ${cpu} 核"   || warn "CPU ${cpu} 核 < 2，压测数据会失真"
[ "$mem_mb" -ge 3500 ] && ok "内存 ${mem_mb} MB" || warn "内存 ${mem_mb} MB < 3500 MB"
df -h / | awk 'NR==2{print "  根目录: 总量 "$2" / 已用 "$3" / 可用 "$4}'

# ---------- 3. 工具链 ----------
hdr "3. 必需工具"
for t in g++ clang++ cmake ninja gdb git python3 socat curl tmux; do
  if have "$t"; then
    ok "$t  $( { "$t" --version 2>&1 || "$t" -V 2>&1; } | head -1 | cut -c1-72)"
  else
    bad "缺少 $t"
  fi
done

if have cmake; then
  cv=$(cmake --version | awk 'NR==1{gsub(/[^0-9.]/,"",$3); print $3}')
  awk -v v="${cv:-0}" 'BEGIN{exit !(v+0 >= 3.16)}' \
    && ok "cmake ${cv} ≥ 3.16" || warn "cmake ${cv} 偏低，建议 ≥ 3.16"
fi

hdr "4. 测试与观测工具（阶段 1/6/7/8 用到）"
for t in strace valgrind xxd pidstat wrk bpftrace; do
  if have "$t"; then ok "$t 已安装"; else warn "缺少 $t"; fi
done

# ---------- 5. Git ----------
hdr "5. Git"
if [ -n "$(git config --global user.name 2>/dev/null)" ] && [ -n "$(git config --global user.email 2>/dev/null)" ]; then
  ok "user.name = $(git config --global user.name) / $(git config --global user.email)"
else
  bad "git 未配置 user.name / user.email（提交会失败）"
fi

# ---------- 6. 内核与权限 ----------
hdr "6. 内核与权限"
if [ -d /dev/shm ] && [ -w /dev/shm ]; then
  ok "/dev/shm 可写（$(df -h /dev/shm | awk 'NR==2{print "总量 "$2"，可用 "$4}')），满足阶段 2"
else
  bad "/dev/shm 不可写，阶段 2 无法做"
fi

pe=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo NA)
case "$pe" in
  3|2) warn "perf_event_paranoid=$pe，bpftrace 需要 sudo；可临时 sudo sysctl -w kernel.perf_event_paranoid=1" ;;
  NA)  warn "读不到 perf_event_paranoid（非标准内核？）" ;;
  *)   ok "perf_event_paranoid=$pe，bpftrace 可直接运行" ;;
esac

if id -nG 2>/dev/null | tr ' ' '\n' | grep -qx dialout; then
  ok "当前用户在 dialout 组（可访问 /dev/ttyUSB*）"
else
  warn "不在 dialout 组；接真实串口需 sudo usermod -aG dialout \$USER 后重新登录"
fi

fdlim=$(ulimit -n)
case "$fdlim" in
  unlimited) ok "fd 上限 unlimited" ;;
  *) [ "$fdlim" -ge 1024 ] && ok "fd 上限 $fdlim" || warn "fd 上限仅 $fdlim，压测并发会受限" ;;
esac

ptys=$(ls /dev/pts 2>/dev/null | wc -l)
[ "$ptys" -gt 1 ] && ok "/dev/pts 可用（当前 $ptys 个节点）" || warn "/dev/pts 异常"

# ---------- 7. Sanitizer 冒烟 ----------
hdr "7. Sanitizer 可用性（编译 + 运行冒烟）"
tmpd=$(mktemp -d)
cat > "$tmpd/smoke.cpp" <<'CPP'
#include <cstdio>
int main() { int *p = new int[4]; p[0] = 42; std::printf("%d\n", p[0]); delete[] p; return 0; }
CPP
for san in address undefined thread; do
  if g++ -std=c++17 -g -fsanitize="$san" "$tmpd/smoke.cpp" -o "$tmpd/a_$san" 2>"$tmpd/e_$san"; then
    if "$tmpd/a_$san" >/dev/null 2>&1; then
      ok "-fsanitize=$san 可用"
    else
      warn "-fsanitize=$san 编译通过但运行失败"
    fi
  else
    bad "-fsanitize=$san 不可用（缺 libasan/libubsan/libtsan）"
  fi
done
rm -rf "$tmpd"

# ---------- 8. PTY 双向连通 ----------
hdr "8. PTY 双端连通性（阶段 1 的测试底座）"
if have socat; then
  logf=$(mktemp)
  socat -d -d pty,raw,echo=0 pty,raw,echo=0 >/dev/null 2>"$logf" &
  spid=$!
  i=0
  while [ "$i" -lt 30 ]; do
    n=$(grep -c '/dev/pts/' "$logf" 2>/dev/null); n=${n:-0}
    [ "$n" -ge 2 ] && break
    sleep 0.1; i=$((i+1))
  done
  pa=$(grep -o '/dev/pts/[0-9]*' "$logf" | sed -n 1p)
  pb=$(grep -o '/dev/pts/[0-9]*' "$logf" | sed -n 2p)
  if [ -n "${pa:-}" ] && [ -n "${pb:-}" ]; then
    printf '  socat 创建：%s <-> %s\n' "$pa" "$pb"
    if python3 - "$pa" "$pb" <<'PY'
import os, sys, time
a, b = sys.argv[1], sys.argv[2]
fdw = os.open(a, os.O_WRONLY | os.O_NOCTTY)
fdr = os.open(b, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
msg = b'\xAA\x55ping\x00\x01'
os.write(fdw, msg)
buf = b''
deadline = time.time() + 1.5
while time.time() < deadline:
    try:
        chunk = os.read(fdr, 64)
    except BlockingIOError:
        time.sleep(0.02); continue
    except OSError:
        break
    if not chunk:
        break
    buf += chunk
    if len(buf) >= len(msg):
        break
sys.exit(0 if buf == msg else 1)
PY
    then ok "PTY 写入/读回一致，可支撑 sensor_sim + 串口进程联调"
    else warn "PTY 读回数据不一致，可能需要手动排查 socat 参数"
    fi
  else
    bad "socat 未能创建两个 PTY（检查 /dev/pts 挂载）"
  fi
  kill "$spid" 2>/dev/null
  wait "$spid" 2>/dev/null
  rm -f "$logf"
else
  bad "缺少 socat，无法验证 PTY"
fi

# ---------- 汇总 ----------
hdr "汇总"
printf '  FAIL: %d    WARN: %d\n' "$FAIL" "$WARN"
if [ "$FAIL" -eq 0 ]; then
  printf '  \033[32m环境可用于阶段 1 开工\033[0m\n'
else
  printf '  \033[31m先修 FAIL 项，再开始编码\033[0m\n'
fi
exit "$FAIL"
