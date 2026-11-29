#!/bin/sh
set -eu

macos_directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
source_directory="$macos_directory/vendor/hd60s-arm64"
output_directory="$macos_directory/../build/macos/hd60s"

mkdir -p "$output_directory/data"

xcrun clang++ -arch arm64 -std=c++17 -O2 -Wall \
    "$source_directory/src/start.cpp" -framework IOKit -framework CoreFoundation \
    -o "$output_directory/start"
xcrun clang -arch arm64 -std=c11 -O2 -Wall \
    "$source_directory/src/demux.c" -o "$output_directory/demux"

cp "$source_directory/data/cold-init-replay.txt" "$output_directory/data/"
cp "$source_directory/LICENSE" "$output_directory/"
printf '%s\n' "$output_directory"
