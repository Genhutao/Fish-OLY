#!/usr/bin/env bash
# Build only a thin display client. The server delivers the React app.
set -euo pipefail
cd "$(dirname "$0")"
root="$PWD"
target="${1:-linux}"
arch="${OLY_ARCH:-amd64}"
server="${OLY_SERVER:-}"
variant="${2:-debug}"
mkdir -p "$root/bin"

case "$variant" in debug|release) ;; *) echo "Expected debug or release" >&2; exit 2;; esac
case "$arch" in amd64|arm64) ;; *) echo "Expected amd64 or arm64" >&2; exit 2;; esac
allowed='^(https://[][a-zA-Z0-9.:-]+|http://(localhost|127\.0\.0\.1|\[::1\])(:[0-9]+)?)/?$'
if [[ -n "$server" && ! "$server" =~ $allowed ]]; then
    echo 'OLY_SERVER must be a bare HTTPS origin or loopback HTTP origin.' >&2
    exit 2
fi
if [[ "$variant" == release && "$server" != https://* ]]; then
    echo 'Release builds require OLY_SERVER=https://...' >&2
    exit 2
fi

case "$target" in
    linux|windows)
        flags='-s -w'
        out="$root/bin/oly-persona"
        if [[ "$target" == windows ]]; then
            flags+=' -H windowsgui'
            out+='.exe'
        fi
        if [[ -n "$server" ]]; then flags+=" -X main.defaultServer=$server"; fi
        (
            cd platform/desktop
            GOOS="$target" GOARCH="$arch" CGO_ENABLED=0 \
                go build -mod=readonly -trimpath -ldflags "$flags" -o "$out" .
        )
        if [[ "$target" == linux && "${OLY_SKIP_DEB:-0}" != 1 ]]; then
            python3 platform/linux/package.py "$arch"
        fi
        ;;
    android)
        cd platform/android
        task=Debug
        if [[ "$variant" == release ]]; then task=Release; fi
        bash gradlew --no-daemon "assemble$task" "test${task}UnitTest"
        shopt -s nullglob
        apks=(build/outputs/apk/"$variant"/*.apk)
        if [[ "${#apks[@]}" != 1 ]]; then echo 'Expected exactly one APK.' >&2; exit 1; fi
        suffix=''
        if [[ "${apks[0]}" == *-unsigned.apk ]]; then suffix=-unsigned; fi
        out="$root/bin/oly-persona-$variant$suffix.apk"
        cp -- "${apks[0]}" "$out"
        ;;
    *)
        echo "Usage: bash build.sh [linux|windows|android] [debug|release]" >&2
        exit 2
        ;;
esac
sha256sum "$out"
