#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ ! -x bin/oly-persona ]]; then
    echo 'Run bash build.sh linux first.' >&2
    exit 1
fi
exec ./bin/oly-persona "$@"
