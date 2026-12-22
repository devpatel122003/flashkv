#!/bin/sh
# Line and branch coverage of the server and library code from the whole test
# suite (C++ tests, Python server tests and the fuzz corpora), using gcc
# --coverage and gcovr (pip install gcovr).
#   sh coverage.sh            # summary; HTML in build-cov/coverage/index.html
set -eu
dir=build-cov
cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug -DFLASHKV_COVERAGE=ON >/dev/null
cmake --build "$dir" -j"$(nproc)" >/dev/null
find "$dir" -name '*.gcda' -delete
ctest --test-dir "$dir" --output-on-failure >/dev/null
mkdir -p "$dir/coverage"
gcovr -r . "$dir" --filter 'store\.cpp' --filter 'persist\.cpp' \
  --filter 'protocol\.cpp' --filter 'server\.cpp' \
  --html-details "$dir/coverage/index.html" --json-summary "$dir/coverage/summary.json" \
  --print-summary --txt "$dir/coverage/summary.txt"
cat "$dir/coverage/summary.txt"
