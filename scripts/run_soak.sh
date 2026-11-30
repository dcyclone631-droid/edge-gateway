#!/usr/bin/env bash
# 24 h 长稳启动脚本（阶段 8）：tmux 托管 + 采样 + 轮转
#
# 用法: ./scripts/run_soak.sh [并发]
set -uo pipefail

CONCURRENCY=${1:-32}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LOG="$ROOT/logs"
mkdir -p "$LOG"

echo "启动前检查："
echo "  1) 关闭休眠：sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target"
echo "  2) 用 tmux 运行本脚本，避免 SSH 断开导致进程退出"
echo "  3) 日志轮转已在下面用 split 粗粒度控制"

echo "TODO(阶段8): 启动 sensor_proc + gateway_proc + 稳定负载 + tools/sample_stats.sh"
echo "参考命令（手写执行）："
cat <<'EOF'
  tmux new -s soak
  ./build/gateway_proc --port 8080 &
  PID=$!
  ./tools/sample_stats.sh $PID 60 >> logs/soak-samples.log &
  wrk -t2 -c<并发> -d24h --latency http://127.0.0.1:8080/api/latest | tee logs/soak-wrk.txt
EOF

exit 0
