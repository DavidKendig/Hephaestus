#!/bin/sh
# Builds build/bin/hephaestus on Linux and macOS.
# Needs a C compiler, CMake and the libcurl headers (Debian and Ubuntu: sudo apt install build-essential cmake libcurl4-openssl-dev).
set -eu
cd "$(dirname "$0")/.."
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build build --parallel
echo "Built build/bin/hephaestus"
