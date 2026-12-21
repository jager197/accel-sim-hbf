#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-g++}"
OUT_DIR="$ROOT/build"
OUT_BIN="$OUT_DIR/hbf-fast-sim"

mkdir -p "$OUT_DIR"
"$CXX" -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
  -I"$ROOT/hbf" \
  "$ROOT/hbf/fast_sim_main.cc" \
  -o "$OUT_BIN"

echo "build-fast: $OUT_BIN"
