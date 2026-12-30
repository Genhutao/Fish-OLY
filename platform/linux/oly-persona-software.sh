#!/bin/sh
# Fallback for virtual machines and older graphics drivers. These variables
# only affect this process and its WebKit subprocesses.
set -eu
export WEBKIT_DISABLE_COMPOSITING_MODE=1
export WEBKIT_DISABLE_DMABUF_RENDERER=1
export LIBGL_ALWAYS_SOFTWARE=1
export GALLIUM_DRIVER=softpipe
exec "$(dirname "$0")/oly-persona" "$@"
