#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
compose_file="${root}/examples/tutorials/compose.yaml"
cleanup() {
  docker compose -f "${compose_file}" down --volumes --remove-orphans || true
}
trap cleanup EXIT INT TERM
build_args=(--build)
if [[ "${1:-}" == "--use-built-images" ]]; then
  build_args=()
fi
docker compose -f "${compose_file}" run "${build_args[@]}" --rm tutorials-smoke
