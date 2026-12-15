#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE="${BLOCKSDS_DOCKER_IMAGE:-skylyrac/blocksds:slim-v2.0.2}"

if [ -n "${BLOCKSDS:-}" ] && [ -d "${BLOCKSDS}" ]; then
    export PATH="${WONDERFUL_TOOLCHAIN:-/opt/wonderful}/toolchain/gcc-arm-none-eabi/bin:${BLOCKSDS}/tools/dsltool:${BLOCKSDS}/tools/ndstool:${PATH}"
    exec "$@"
fi

if ! command -v docker >/dev/null 2>&1; then
    echo "error: BLOCKSDS is not set and docker is not available" >&2
    exit 1
fi

exec docker run --rm \
    -v "${REPO_ROOT}:/work" \
    -w /work \
    -u "$(id -u):$(id -g)" \
    "${IMAGE}" \
    bash -lc 'export PATH="/opt/wonderful/toolchain/gcc-arm-none-eabi/bin:${BLOCKSDS}/tools/dsltool:${BLOCKSDS}/tools/ndstool:${PATH}"; "$@"' _ "$@"
