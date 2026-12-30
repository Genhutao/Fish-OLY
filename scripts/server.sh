#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
target="${1:-$(go env GOOS)}"
arch="${2:-$(go env GOARCH)}"
case "$target" in linux) suffix="";; windows) suffix=".exe";; *) echo 'Expected linux or windows' >&2; exit 2;; esac
case "$arch" in amd64|arm64) ;; *) echo 'Expected amd64 or arm64' >&2; exit 2;; esac
if [[ "${OLY_REUSE_WEB:-0}" != 1 ]]; then
  (cd frontend && pnpm install --frozen-lockfile && pnpm run typecheck && pnpm run build)
fi
test -f frontend/dist/index.html
out="bin/server/$target-$arch/olyd$suffix"
mkdir -p "$(dirname "$out")"
GOOS="$target" GOARCH="$arch" CGO_ENABLED=0 go build -mod=readonly -tags bundle -trimpath -buildvcs=false -ldflags '-s -w' -o "$out" .
sha256sum "$out"
