#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-ringbuffer-test.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT
gcc -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} \
    -Iinclude/common -Isrc/hardware tests/ringbuffer_stress_test.c \
    src/hardware/ringbuffer.c -pthread ${LDFLAGS:-} -o "$test_dir/test"
"$test_dir/test"
