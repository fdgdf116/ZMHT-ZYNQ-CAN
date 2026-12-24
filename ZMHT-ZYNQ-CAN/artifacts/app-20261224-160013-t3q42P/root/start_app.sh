#!/bin/sh
# Start the integrated CAN/422 executable after board drivers are loaded.
# 板端驱动加载完成后启动融合程序；本脚本不并行启动旧 422 程序。
set -eu
APP=${APP_ROOT:-/mnt/app}
cd "$APP"
for module in zmuav_axican zmuav_pl2ps_irq zmuav_wrmem; do
    if ! grep -q "^${module} " /proc/modules; then
        insmod "$APP/drivers/$module.ko"
    fi
done
sleep 1
ifconfig eth0 192.168.8.24 netmask 255.255.255.0 up
export LD_LIBRARY_PATH="$APP${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if pidof tcp_server_can >/dev/null 2>&1 || pidof pxie_dma_sample >/dev/null 2>&1; then
    echo 'Application already running; refusing a duplicate start.' >&2
    exit 1
fi
[ -x "$APP/tcp_server_can" ] || { echo 'Missing tcp_server_can' >&2; exit 1; }
sh -e "$APP/devmem.sh"
sleep 1
"$APP/tcp_server_can" > /dev/console 2>&1 &
echo 'Integrated CAN/422 supervisor launched; output goes to the serial console.'
