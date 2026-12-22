#!/usr/bin/env bash
# Builds the installer core and the UI for the host (with sanitizers) and
# runs the end-to-end tests. Runs in a throwaway container; from the project
# root:
#   ./tests/run.sh
# Screens rendered by the UI test end up as PNG files in tests/work/shots.
set -euo pipefail
cd "$(dirname "$0")/.."

if [ -z "${IN_CONTAINER:-}" ]; then
    docker build -q -t nxshelf-hosttest -f docker/hosttest.Dockerfile docker >/dev/null
    # seccomp=unconfined lets setarch switch off address randomisation, which
    # the GCC 12 sanitizer runtime needs on recent kernels.
    exec docker run --rm -u "$(id -u):$(id -g)" -e IN_CONTAINER=1 --security-opt seccomp=unconfined \
        -v "$PWD":/src -w /src nxshelf-hosttest ./tests/run.sh
fi

FLAGS="-std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer $(pkg-config --cflags freetype2)"
LIBS="-lcurl -lzstd -lcrypto $(pkg-config --libs freetype2) -ljpeg"
# shellcheck disable=SC2086
gcc $FLAGS -o tests/nxshelf-host tests/host_main.c tests/host_backend.c source/*.c source/platform/host/*.c $LIBS
# shellcheck disable=SC2086
gcc $FLAGS -o tests/nxshelf-ui tests/ui_main.c tests/host_backend.c source/*.c source/platform/host/*.c $LIBS
ASAN_OPTIONS=detect_leaks=1 setarch "$(uname -m)" -R python3 tests/run.py
