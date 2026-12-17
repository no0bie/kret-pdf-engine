#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PROFILE="${1:-tight}"
shift || true
exec python3 "$ROOT/bench/lowspec_bench.py" --profile "$PROFILE" "$@"
