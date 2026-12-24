#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-can-ringbuffer-test.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT
gcc -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -Isrc \
    tests/test_ringbuffer_concurrency.c src/ringbuffer_channels.c \
    -pthread ${LDFLAGS:-} -o "$test_dir/test"
"$test_dir/test"
