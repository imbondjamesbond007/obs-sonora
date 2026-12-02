#!/usr/bin/env bash
# Builds and runs every unit test, plain and under ASan/UBSan.
set -euo pipefail
cd "$(dirname "$0")/.."
for mode in "" asan; do
  ./build.sh native $mode >/dev/null
  for t in build/native/test_*; do "$t"; done
done
