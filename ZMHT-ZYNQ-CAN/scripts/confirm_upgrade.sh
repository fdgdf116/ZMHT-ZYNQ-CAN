#!/bin/sh
# 健康检查必须验证真实板端状态，不能仅检查进程是否存在。
# The health executable must validate the real board, not just process liveness.
set -eu
exec "$(dirname "$0")/zynq-upgrade-confirm" "$@"
