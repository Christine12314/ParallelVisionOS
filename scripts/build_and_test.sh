#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

if command -v cmake >/dev/null 2>&1; then
    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
    cmake --build build --parallel
    ctest --test-dir build --output-on-failure
else
    # Dependency-free fallback for a Linux machine with GCC but no CMake.
    mkdir -p build
    sources=(src/fs/filesystem.cpp src/fs/disk.cpp src/fs/sha256.cpp)
    flags=(-std=c++17 -O2 -DNDEBUG -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Iinclude -Isrc/fs -pthread)
    g++ "${flags[@]}" "${sources[@]}" src/fs/mkfs.cpp -o build/mkfs
    g++ "${flags[@]}" "${sources[@]}" src/fs/fsctl.cpp -o build/fsctl
    g++ "${flags[@]}" -DOSLAB_FS_TESTING "${sources[@]}" tests/fs_tests.cpp -o build/fs_tests
    ./build/fs_tests
fi
