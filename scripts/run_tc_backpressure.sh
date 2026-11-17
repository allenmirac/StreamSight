#!/usr/bin/env bash
# 在用户+网络命名空间中运行 RTSP 慢客户端背压端到端测试。
# 通过 unshare -rn 获得独立的 user+net namespace，无需 root 即可使用 tc。
#
# 用法：
#   scripts/run_tc_backpressure.sh
#   BINARY=./build-release/bin/streamsight INPUT=pic/perf_1080p30.mp4 \
#       scripts/run_tc_backpressure.sh
#
# 可用环境变量：BINARY、INPUT、PORT、HTTP_PORT、STARTUP_SEC、MAX_WAIT、
# SERVER_LOG。服务端以 --session-timeout 0 启动，确保被踢只来自水位背压。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

BINARY=${BINARY:-$ROOT/build/bin/streamsight}
INPUT=${INPUT:-$ROOT/pic/perf_1080p30.mp4}
PORT=${PORT:-8554}
HTTP_PORT=${HTTP_PORT:-8080}
STARTUP_SEC=${STARTUP_SEC:-3}
MAX_WAIT=${MAX_WAIT:-15}
SERVER_LOG=${SERVER_LOG:-/tmp/streamsight_tc_server.log}

if [[ ! -x "$BINARY" ]]; then
    echo "找不到可执行文件: $BINARY（先构建 streamsight，或设置 BINARY=...）" >&2
    exit 2
fi
if [[ ! -f "$INPUT" ]]; then
    echo "找不到输入视频: $INPUT（设置 INPUT=... 指向 1080p 测试视频）" >&2
    exit 2
fi
if ! command -v unshare >/dev/null || ! command -v ip >/dev/null ||
   ! command -v tc >/dev/null; then
    echo "需要 unshare/ip/tc（iproute2）" >&2
    exit 2
fi

exec unshare -rn bash -c '
    set -euo pipefail
    ip link set lo up

    "$1" --input "$2" --no-ai --port "$3" --http-port "$4" \
        --session-timeout 0 >"$5" 2>&1 &
    server_pid=$!
    cleanup() {
        kill -INT "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    }
    trap cleanup EXIT

    sleep "$6"
    python3 "$7" --port "$3" --http-port "$4" --max-wait "$8"
' _ "$BINARY" "$INPUT" "$PORT" "$HTTP_PORT" "$SERVER_LOG" "$STARTUP_SEC" \
    "$ROOT/scripts/tc_backpressure_test.py" "$MAX_WAIT"
