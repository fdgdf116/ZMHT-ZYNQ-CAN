#!/bin/sh
# Read-only board snapshot for comparing Flash and SD startup.
# 只读采集 Flash/SD 启动环境，不改调度、寄存器、驱动或网络配置。
set -u

app_root=${APP_ROOT:-/mnt/app}
label=${1:-board}

show_file() {
    [ -r "$1" ] || return 0
    printf '\n[%s]\n' "$1"
    cat "$1" 2>/dev/null || true
}

printf 'ZMHT runtime snapshot: %s\n' "$label"
date 2>/dev/null || true
uname -a
show_file /proc/cmdline
show_file /proc/mounts
show_file /proc/modules
show_file /proc/meminfo

if command -v sha256sum >/dev/null 2>&1; then
    printf '\n[Application and module files on disk]\n'
    for file in "$app_root/tcp_server_can" "$app_root/pxie_dma_sample" "$app_root"/drivers/*.ko; do
        [ -f "$file" ] && sha256sum "$file"
    done
fi

printf '\n[Application processes and threads]\n'
for process in /proc/[0-9]*; do
    [ -r "$process/comm" ] || continue
    name=$(cat "$process/comm" 2>/dev/null) || continue
    case "$name" in tcp_server_can|pxie_dma_sample) ;; *) continue ;; esac
    printf '\nPID %s (%s)\n' "${process##*/}" "$name"
    if [ -r "$process/cmdline" ]; then tr '\000' ' ' < "$process/cmdline"; printf '\n'; fi
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$process/exe" 2>/dev/null || true
    fi
    for task in "$process"/task/[0-9]*; do
        [ -r "$task/status" ] || continue
        printf '\nTID %s\n' "${task##*/}"
        sed -n '/^Name:/p;/^State:/p;/^Cpus_allowed_list:/p;/^voluntary_ctxt_switches:/p;/^nonvoluntary_ctxt_switches:/p' "$task/status"
        if command -v chrt >/dev/null 2>&1; then chrt -p "${task##*/}" 2>/dev/null || true; fi
        if [ -r "$task/sched" ]; then
            sed -n '/^policy[[:space:]]/p;/^prio[[:space:]]/p;/^se.sum_exec_runtime/p;/^nr_switches/p' "$task/sched"
        fi
    done
done

for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    for item in scaling_governor scaling_cur_freq cpuinfo_cur_freq; do
        show_file "$cpu/cpufreq/$item"
    done
done
show_file /proc/interrupts
show_file /proc/softirqs
show_file /proc/net/sockstat
show_file /proc/net/snmp

for nic in /sys/class/net/*; do
    [ -d "$nic" ] || continue
    for item in operstate speed duplex statistics/rx_dropped statistics/rx_errors statistics/rx_fifo_errors statistics/tx_dropped statistics/tx_errors; do
        show_file "$nic/$item"
    done
done
if command -v ss >/dev/null 2>&1; then ss -tinp 2>/dev/null || true
elif command -v netstat >/dev/null 2>&1; then netstat -tn 2>/dev/null || true
fi
printf '\n[Recent kernel messages]\n'
dmesg 2>/dev/null | tail -n 120
