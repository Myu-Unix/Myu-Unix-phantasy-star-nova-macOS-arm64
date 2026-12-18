#!/bin/sh
# Fetch the third-party sources the vendored Vita3K shader translator builds against, at the exact
# commits Vita3K pins as submodules (Vita3K e59932a9, 2026-12-16). Idempotent; needs curl + tar.
#   glslang  fc9889c8  SPIRV/ (spv::Builder, disassembler) + glslang/Include headers it uses
#   fmt      1be298e1  include/ + src/format.cc
set -e
cd "$(dirname "$0")"
fetch() {   # name repo sha
    [ -f "$1/.sha" ] && [ "$(cat "$1/.sha")" = "$3" ] && return 0
    echo "fetching $1 @ $3"
    rm -rf "$1" "_dl/$1"; mkdir -p "_dl/$1"
    curl -sSL "https://codeload.github.com/$2/tar.gz/$3" | tar -xz -C "_dl/$1" --strip-components=1
    mkdir -p "$1"
    case "$1" in
        glslang) cp -R "_dl/$1/SPIRV" "_dl/$1/glslang" "_dl/$1/LICENSE.txt" "$1/" ;;
        fmt) cp -R "_dl/$1/include" "_dl/$1/src" "_dl/$1/LICENSE" "$1/" ;;
    esac
    echo "$3" > "$1/.sha"
    rm -rf "_dl/$1"
}
fetch glslang KhronosGroup/glslang fc9889c889561c5882e83819dcaffef5ed45529b
fetch fmt fmtlib/fmt 1be298e1bd68957e4cd352e1f676f00e07dcfb57
rmdir _dl 2>/dev/null || true
