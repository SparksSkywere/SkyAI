#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
BIN_DIR="${ROOT_DIR}/bin"
CUDA_MODE="AUTO"

for arg in "$@"; do
  case "$arg" in
    --cuda)     CUDA_MODE="ON" ;;
    --cpu-only) CUDA_MODE="OFF" ;;
    --clean)    rm -rf "${BUILD_DIR}" ;;
  esac
done

mkdir -p "${BIN_DIR}"
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSKYAI_CUDA="${CUDA_MODE}"
cmake --build "${BUILD_DIR}" --parallel

cp -f "${BUILD_DIR}/SkyAI" "${BIN_DIR}/skyai"
echo "Built -> ${BIN_DIR}/skyai"
"${BIN_DIR}/skyai" --self-test
