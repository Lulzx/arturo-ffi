#!/usr/bin/env bash
# Run the full non-interactive arturo-ffi test suite.
set -euo pipefail
cd "$(dirname "$0")/.."

# GNU Make's -C can leave an inherited PWD in the environment. Resolve the
# probe here, after cd, so the adapter always receives an unambiguous path.
case "$(uname -s)" in
    Darwin) probe_ext=dylib ;;
    Linux) probe_ext=so ;;
    *) probe_ext=dll ;;
esac
export ARTURO_FFI_PROBE="$(pwd -P)/tests/libcprobe.$probe_ext"

for t in tests/structs.art tests/libc.art tests/native.art tests/buffer.art; do
    echo "==== $t ===="
    arturo "$t"
    echo
done

echo "ALL TESTS PASSED"
