#!/bin/sh
# Cross-builds the Move module into dist/vxtlite/. Needs aarch64-linux-gnu-gcc.
set -e
cd "$(dirname "$0")/.."
mkdir -p dist/vxtlite/instruments
${CROSS_PREFIX:-aarch64-linux-gnu-}gcc -O3 -mcpu=cortex-a72 -ffast-math -fno-finite-math-only -shared -fPIC \
  -fvisibility=hidden -Wall -Wextra -Werror -U_FORTIFY_SOURCE -fno-stack-protector \
  -Ithird_party/schwung src/vxtlite.c -o dist/vxtlite/dsp.so -lm -Wl,--no-as-needed -l:libpthread.so.0
cp module.json LICENSE dist/vxtlite/
