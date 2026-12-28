#!/bin/sh
# 主机回归入口：使用本地socket及模拟文件，不操作真实CAN或Flash。
# Host regression: use local sockets/mock files, never real CAN or flash devices.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d /tmp/zmht-host-tests.XXXXXX)
echo "Test artifacts: $out"
CC=${CC:-gcc}
flags='-D_GNU_SOURCE -fno-common -g -fsanitize=address,undefined -pthread -I src -I src/axican'
network='src/network/net_protocol.c src/network/net_tcp.c src/network/net_channel.c src/network/net_discovery.c src/network/can_buffer_report.c'
upgrade='src/upgrade/upgrade_manager.c src/upgrade/upgrade_store.c src/upgrade/upgrade_backend.c src/upgrade/upgrade_retry.c src/upgrade/upgrade_io.c'
application='src/upgrade/upgrade_network.c src/app/app_runtime.c src/app/app_state.c src/app/app_common.c src/app/app_commands.c src/app/app_download.c src/app/app_response.c src/app/can_upload.c src/app/app_network.c src/app/can_io.c src/app/can_simulator.c src/app/can_broadcast.c'
export ASAN_OPTIONS=detect_leaks=0
export UBSAN_OPTIONS=halt_on_error=1
$CC -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -pthread -I src \
    src/integration/supervisor.c tests/test_integration_supervisor.c -o "$out/integration_supervisor"
timeout 30 "$out/integration_supervisor" > "$out/integration_supervisor.log" 2>&1 || {
    cat "$out/integration_supervisor.log"; exit 1;
}
echo 'PASS integration_supervisor'
$CC $flags tests/test_can_poll.c src/axican/axican.c -o "$out/can_poll"
timeout 5 "$out/can_poll"
echo 'PASS can_poll'
$CC $flags tests/test_capacity_cadence.c $application src/ringbuffer_channels.c src/axican/axican.c $network $upgrade \
    -Wl,--wrap=usleep -o "$out/capacity_cadence"
timeout 10 "$out/capacity_cadence"
echo 'PASS capacity_cadence'
$CC $flags -DZMHT_COMBINED_RUNTIME=1 tests/test_upgrade_ports.c $application src/ringbuffer_channels.c src/axican/axican.c $network $upgrade \
    -Wl,--wrap=bind,--wrap=getsockname,--wrap=mkdir,--wrap=net_discovery_read_identity,--wrap=upgrade_manager_start,--wrap=upgrade_manager_reboot_after_reply -o "$out/upgrade_ports"
timeout 60 python3 tests/test_upgrade_ports.py "$out/upgrade_ports"
for test in app_layout command_stream download_stream broadcast_concurrency can_info_query report_concurrency; do
    $CC $flags "tests/test_$test.c" $application src/ringbuffer_channels.c src/axican/axican.c $network $upgrade -o "$out/$test" 2> "$out/$test.build.log"
    timeout 30 "$out/$test" > "$out/$test.log" 2>&1 || { cat "$out/$test.log"; exit 1; }
    echo "PASS $test"
done
$CC $flags tests/test_can_upload_mixed.c $application src/ringbuffer_channels.c src/axican/axican.c $network $upgrade \
    -Wl,--wrap=net_tcp_send_all -o "$out/can_upload_mixed"
timeout 45 "$out/can_upload_mixed" > "$out/can_upload_mixed.log" 2>&1 || {
    cat "$out/can_upload_mixed.log"; exit 1;
}
grep '^PASS' "$out/can_upload_mixed.log"
$CC $flags tests/test_can_modes.c $application src/ringbuffer_channels.c src/axican/axican.c $network $upgrade \
    -Wl,--wrap=axican_set_baud -Wl,--wrap=axican_set_mode -o "$out/can_modes" 2> "$out/can_modes.build.log"
timeout 30 "$out/can_modes" > "$out/can_modes.log" 2>&1 || { cat "$out/can_modes.log"; exit 1; }
echo 'PASS can_modes'
$CC $flags tests/test_ringbuffer_safety.c -o "$out/ringbuffer_safety"
timeout 30 "$out/ringbuffer_safety" > "$out/ringbuffer_safety.log" 2>&1
echo 'PASS ringbuffer_safety'
for test in network_channel network_reconnect upgrade_manager upgrade_restart; do
    $CC $flags -Wall -Wextra -Werror "tests/test_$test.c" $network $upgrade -o "$out/$test"
    timeout 30 "$out/$test" > "$out/$test.log" 2>&1 || { cat "$out/$test.log"; exit 1; }
    echo "PASS $test"
done
$CC $flags -Wall -Wextra -Werror src/upgrade/upgrade_confirm.c src/upgrade/upgrade_store.c \
    src/network/net_protocol.c src/network/net_discovery.c -o "$out/zynq-upgrade-confirm"
$CC $flags -Wall -Wextra -Werror tests/test_upgrade_confirm.c $network $upgrade -o "$out/upgrade_confirm"
timeout 30 "$out/upgrade_confirm" "$out/zynq-upgrade-confirm" > "$out/upgrade_confirm.log" 2>&1 || {
    cat "$out/upgrade_confirm.log"; exit 1;
}
echo 'PASS upgrade_confirm'
for test in upgrade_retry upgrade_backend; do
    $CC $flags -Wall -Wextra -Werror "tests/test_$test.c" $upgrade src/network/net_protocol.c -o "$out/$test"
    timeout 90 "$out/$test" > "$out/$test.log" 2>&1 || { cat "$out/$test.log"; exit 1; }
    echo "PASS $test"
done
for script in scripts/*.sh; do
    case $(head -n 1 "$script") in
        *bash*) bash -n "$script" ;;
        *) sh -n "$script" ;;
    esac
done
