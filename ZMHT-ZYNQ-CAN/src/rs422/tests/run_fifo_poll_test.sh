#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-fifo-poll-test.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT
gcc -Iinclude/common -Isrc/hardware -c src/hardware/ringbuffer.c -o "$test_dir/ringbuffer.o"
g++ -DMOCK_RUN -std=c++11 -ffunction-sections -fdata-sections \
 -Iinclude -Iinclude/common -Isrc/hardware -Isrc/network -Isrc/system \
 tests/fifo_poll_test.cpp "$test_dir/ringbuffer.o" -Wl,--gc-sections -pthread -o "$test_dir/test"
"$test_dir/test"
printf 'FIFO poll test passed\n'
