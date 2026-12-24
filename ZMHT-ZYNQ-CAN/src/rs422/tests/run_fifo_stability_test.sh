#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-fifo-stability-test.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT
gcc -O2 ${CFLAGS:-} -Iinclude/common -Isrc/hardware \
    -c src/hardware/ringbuffer.c -o "$test_dir/ringbuffer.o"
g++ -DMOCK_RUN -std=c++11 -O2 -ffunction-sections -fdata-sections ${CFLAGS:-} \
    -Iinclude -Iinclude/common -Isrc/hardware -Isrc/network -Isrc/system \
    tests/fifo_stability_test.cpp "$test_dir/ringbuffer.o" -Wl,--gc-sections \
    -Wl,--wrap=malloc -pthread ${LDFLAGS:-} -o "$test_dir/test"
"$test_dir/test"
