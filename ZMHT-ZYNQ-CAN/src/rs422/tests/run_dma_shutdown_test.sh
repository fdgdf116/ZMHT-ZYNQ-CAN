#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-dma-stop.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT
common='-g -fsanitize=address,undefined -fno-omit-frame-pointer -ffunction-sections -fdata-sections -Iinclude/common -Isrc/hardware -Isrc/system'
gcc $common -c src/hardware/ringbuffer.c -o "$test_dir/ringbuffer.o"
g++ $common -std=c++11 -Iinclude -Isrc/network tests/test_dma_shutdown.cpp "$test_dir/ringbuffer.o" \
    -pthread -Wl,--gc-sections -o "$test_dir/shutdown"
gcc $common -std=gnu11 tests/test_dma_wait.c src/hardware/dma_utils.c \
    -pthread -Wl,--gc-sections -o "$test_dir/wait"
export ASAN_OPTIONS=detect_leaks=1
export UBSAN_OPTIONS=halt_on_error=1
timeout 15 "$test_dir/shutdown"
timeout 5 "$test_dir/wait"
gcc $common -std=gnu11 tests/test_wrmem_pool.c src/hardware/dma_buffer_mem.c \
    -pthread -Wl,--wrap=open,--wrap=ioctl,--wrap=mmap64 -o "$test_dir/pool"
timeout 5 "$test_dir/pool"
