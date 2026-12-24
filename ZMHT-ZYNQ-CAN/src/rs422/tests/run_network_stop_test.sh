#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-network-stop.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT HUP INT TERM
gcc -O2 -Iinclude/common -Isrc/hardware -c src/hardware/ringbuffer.c \
    -o "$test_dir/ringbuffer.o"
g++ -O2 -std=c++11 -ffunction-sections -fdata-sections \
    -Iinclude -Iinclude/common -Isrc/hardware -Isrc/network -Isrc/system \
    tests/network_stop_test.cpp src/network/tcp_socket.cpp \
    src/network/thread.cpp src/network/n_event.cpp "$test_dir/ringbuffer.o" \
    -Wl,--wrap=sendmsg,--gc-sections -pthread -o "$test_dir/test"
timeout 25 "$test_dir/test"
