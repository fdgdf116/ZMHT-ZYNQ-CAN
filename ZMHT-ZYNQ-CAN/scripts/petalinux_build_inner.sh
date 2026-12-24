#!/usr/bin/env bash
# Container entry point / 容器内构建入口。
set -eo pipefail
source /opt/petalinux/2019.1/settings.sh
cd /workspace/sdk/zynq_flash
petalinux-build
