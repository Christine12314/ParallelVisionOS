#!/usr/bin/env bash
set -euo pipefail
if [[ $# -ne 1 ]]; then
    printf 'Usage: bash scripts/test_ab_integration.sh /path/to/extracted/A/root\n' >&2
    exit 2
fi
cd "$(dirname "${BASH_SOURCE[0]}")/.."
upstream=$(realpath "$1")
cmake -S . -B build-ab -DCMAKE_BUILD_TYPE=Release \
    -DPV_AB_SOURCE_DIR="$upstream" -DPV_BUILD_HTTP_AUTH=ON \
    -DPV_HTTPLIB_COMPAT_ROOT="${PV_HTTPLIB_COMPAT_ROOT:-}"
cmake --build build-ab --parallel 2
ctest --test-dir build-ab --output-on-failure
