#!/bin/sh
# Run the production sender without MOCK_RUN or real-time scheduling privileges.
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-upload-continuous.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT HUP INT TERM
gcc -O2 -Iinclude/common -Isrc/hardware -c src/hardware/ringbuffer.c \
    -o "$test_dir/ringbuffer.o"
g++ -O2 -std=c++11 -ffunction-sections -fdata-sections \
    -Iinclude -Iinclude/common -Isrc/hardware -Isrc/network -Isrc/system \
    tests/upload_continuous_test.cpp src/network/tcp_socket.cpp \
    src/network/thread.cpp "$test_dir/ringbuffer.o" \
    -Wl,--gc-sections -pthread -o "$test_dir/test"
timeout 25 "$test_dir/test" "${1:-3}"
