#!/usr/bin/env bash
# Builds build_results/nxshelf.nro inside the official devkitPro container, so no local
# toolchain is needed. Usage: ./build.sh [make target]
set -euo pipefail
cd "$(dirname "$0")"
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD":/src -w /src devkitpro/devkita64:latest make "$@"
