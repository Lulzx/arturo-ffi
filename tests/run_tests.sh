#!/usr/bin/env bash
# Run the full non-interactive arturo-ffi test suite.
set -euo pipefail
cd "$(dirname "$0")/.."

for t in tests/structs.art tests/libc.art tests/native.art tests/buffer.art; do
    echo "==== $t ===="
    arturo "$t"
    echo
done

echo "ALL TESTS PASSED"
