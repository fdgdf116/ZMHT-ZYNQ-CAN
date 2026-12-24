#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d /tmp/zmht-event-service.XXXXXX)
trap 'rm -rf "$test_dir"' EXIT HUP INT TERM
g++ -O2 -std=c++11 -Iinclude/common -Isrc/network \
    tests/event_service_test.cpp src/network/n_event.cpp \
    src/network/tcp_socket.cpp src/network/thread.cpp \
    -Wl,--wrap=sendmsg -pthread -o "$test_dir/test"
timeout 20 "$test_dir/test"
