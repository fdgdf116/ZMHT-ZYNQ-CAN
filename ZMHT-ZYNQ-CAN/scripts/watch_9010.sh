#!/bin/sh
# Read-only sampling of connected and closing IPv4 sockets on ARM port 9010.
# Send output to /tmp during the test. Stop with Ctrl-C.
set -eu
if [ ! -r /proc/net/tcp ]; then
    echo "Cannot read /proc/net/tcp" >&2
    exit 1
fi
if command -v usleep >/dev/null 2>&1 && usleep 1 2>/dev/null; then
    pause_sample() { usleep 200000; }
elif sleep 0.01 2>/dev/null; then
    pause_sample() { sleep 0.2; }
else
    pause_sample() { sleep 1; }
fi

while :; do
    read -r uptime rest < /proc/uptime
    found=0
    while read -r slot local_addr peer state queues timers rto uid probes inode rest; do
        # Keep FIN_WAIT1 so the final Send-Q and timer remain visible after shutdown.
        [ "${local_addr##*:}" = 2332 ] || continue
        case "$state" in
            01) phase=ESTABLISHED ;;
            04) phase=FIN_WAIT1 ;;
            05) phase=FIN_WAIT2 ;;
            08) phase=CLOSE_WAIT ;;
            09) phase=LAST_ACK ;;
            0B) phase=CLOSING ;;
            *) continue ;;
        esac
        found=1
        tx=$((0x${queues%%:*}))
        timer=${timers%%:*}
        case "$timer" in
            04) label=ZERO_WINDOW_PROBE ;;
            01) label=RETRANSMIT_TIMER ;;
            00) label=NONE ;;
            *)  label=OTHER ;;
        esac
        printf 't=%s peer_port=%u inode=%s state=%s tx_bytes=%u timer=%s(%s) rto=%u probes=%s\n' \
            "$uptime" "$((0x${peer##*:}))" "$inode" "$phase" "$tx" "$timer" "$label" "$((0x$rto))" "$probes"
    done < /proc/net/tcp
    if [ "$found" = 0 ]; then
        printf 't=%s NO_ACTIVE_9010\n' "$uptime"
    fi
    pause_sample
done
