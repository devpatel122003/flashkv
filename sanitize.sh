#!/bin/sh
# Builds and runs every C++ test suite, then the Python server tests against
# the sanitized server binary, under AddressSanitizer +
# UndefinedBehaviorSanitizer and separately under ThreadSanitizer.
#   sh sanitize.sh            # both modes
#   sh sanitize.sh thread     # one mode
#
# Server reports go to log files, not stderr: a server stopped by a test
# could otherwise race and exit without failing any assertion. Any report
# file fails the run.
set -eu
modes=${1:-"address,undefined thread"}
for mode in $modes; do
  dir="build-san-$(echo "$mode" | tr , -)"
  cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug -DFLASHKV_SANITIZE="$mode" >/dev/null
  cmake --build "$dir" -j"$(nproc)" --target tests test_store test_persist test_protocol test_powerloss server >/dev/null
  for t in tests test_store test_persist test_protocol test_powerloss; do
    (cd "$dir" && UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
      TSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=1 "./$t")
  done
  logs="$dir/server-reports"
  rm -rf "$logs" && mkdir -p "$logs"
  UBSAN_OPTIONS="print_stacktrace=1:log_path=$PWD/$logs/ubsan" \
    TSAN_OPTIONS="log_path=$PWD/$logs/tsan" \
    ASAN_OPTIONS="detect_leaks=1:log_path=$PWD/$logs/asan" \
    FLASHKV_BUILD="$dir" python3 -m unittest -q tests.test_server
  if [ -n "$(ls "$logs")" ]; then
    cat "$logs"/*
    echo "$mode: the server wrote sanitizer reports (above)"
    exit 1
  fi
  echo "server tests: no sanitizer reports"
  echo "$mode passed"
done
