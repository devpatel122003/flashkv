#!/bin/sh
# Builds and runs every C++ test suite under AddressSanitizer +
# UndefinedBehaviorSanitizer, then separately under ThreadSanitizer.
#   sh sanitize.sh            # both modes
#   sh sanitize.sh thread     # one mode
set -eu
modes=${1:-"address,undefined thread"}
for mode in $modes; do
  dir="build-san-$(echo "$mode" | tr , -)"
  cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug -DFLASHKV_SANITIZE="$mode" >/dev/null
  cmake --build "$dir" -j"$(nproc)" --target tests test_store test_persist test_protocol test_powerloss >/dev/null
  for t in tests test_store test_persist test_protocol test_powerloss; do
    (cd "$dir" && UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
      TSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=1 "./$t")
  done
  echo "$mode passed"
done
