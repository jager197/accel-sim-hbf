#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SANITIZE="${SANITIZE:-none}"
BUILD_DIR="${TMPDIR:-/tmp}/hbf-core-tests-${SANITIZE}"
CXX="${CXX:-g++}"
CUDA_ROOT="${CUDA_INSTALL_PATH:-/usr/local/cuda}"
GPGPU_ROOT="$ROOT/gpu-simulator/gpgpu-sim"

case "$SANITIZE" in
  none) SANITIZER_FLAGS=() ;;
  address|undefined)
    SANITIZER_FLAGS=(-fsanitize="$SANITIZE" -fno-omit-frame-pointer)
    ;;
  *)
    echo "run_tests: SANITIZE must be none, address, or undefined" >&2
    exit 2
    ;;
esac

mkdir -p "$BUILD_DIR"

COMMON_FLAGS=(
  -std=c++17
  -O0
  -g
  -Wall
  -Wextra
  -Wno-unused-parameter
  -I"$CUDA_ROOT/include"
  -I"$ROOT/hbf"
  -I"$GPGPU_ROOT/src/gpgpu-sim"
  -I"$GPGPU_ROOT/src"
  -I"$GPGPU_ROOT/libcuda"
  "${SANITIZER_FLAGS[@]}"
)

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_p0_core.cc" \
  "$ROOT/hbf/hbf_ftl.cc" \
  "$ROOT/hbf/hbf_subarray.cc" \
  -o "$BUILD_DIR/test_p0_core"

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_write_coverage.cc" \
  -o "$BUILD_DIR/test_write_coverage"

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_multistack_mapping.cc" \
  -o "$BUILD_DIR/test_multistack_mapping"

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_v05_ocp.cc" \
  "$ROOT/hbf/hbf_subarray.cc" \
  -o "$BUILD_DIR/test_v05_ocp"

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_v06_ecc_thermal.cc" \
  -o "$BUILD_DIR/test_v06_ecc_thermal"

"$CXX" "${COMMON_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_raw_ordering.cc" \
  "$ROOT/hbf/hbf_controller.cc" \
  "$ROOT/hbf/hbf_subarray.cc" \
  "$ROOT/hbf/hbf_ftl.cc" \
  "$ROOT/hbf/hbf_page_cache.cc" \
  "$ROOT/hbf/hbf_trace.cc" \
  -o "$BUILD_DIR/test_raw_ordering"

"$CXX" -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$ROOT/hbf" "${SANITIZER_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_v07_libhbf.cc" \
  -o "$BUILD_DIR/test_v07_libhbf"

"$CXX" -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$ROOT/hbf" "${SANITIZER_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_v07_hetero.cc" \
  -o "$BUILD_DIR/test_v07_hetero"

"$CXX" -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$ROOT/hbf" "${SANITIZER_FLAGS[@]}" \
  "$ROOT/hbf/tests/test_v08_fast_sim.cc" \
  -o "$BUILD_DIR/test_v08_fast_sim"

"$BUILD_DIR/test_p0_core"
"$BUILD_DIR/test_write_coverage"
"$BUILD_DIR/test_multistack_mapping"
"$BUILD_DIR/test_v05_ocp"
"$BUILD_DIR/test_v06_ecc_thermal"
"$BUILD_DIR/test_raw_ordering"
"$BUILD_DIR/test_v07_libhbf"
"$BUILD_DIR/test_v07_hetero"
"$BUILD_DIR/test_v08_fast_sim"
echo "hbf core tests: passed (sanitize=$SANITIZE)"
