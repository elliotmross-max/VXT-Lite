#!/bin/sh
# Runs all tests that need no Roland files.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
WRAP=-Wl,--wrap=malloc,--wrap=calloc,--wrap=free,--wrap=fopen,--wrap=opendir
CF="-O2 -g -Wall -Wextra -Werror -Ithird_party/schwung"
${CC:-cc} $CF -o build/test_synth src/vxtlite.c tests/test_synth.c $WRAP -lm -lpthread
${RUN:-} ./build/test_synth
if [ -z "${CC:-}" ]; then
  for san in address,undefined thread; do
    echo "== sanitizer: $san"
    cc $CF -fsanitize=$san -fno-sanitize-recover=all -o build/test_san src/vxtlite.c tests/test_synth.c $WRAP -lm -lpthread
    ./build/test_san
  done
  python3 -m unittest discover -s tests
fi
