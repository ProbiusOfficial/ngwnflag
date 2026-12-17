#!/bin/sh
# Fetch the upstream pcx reference implementation and apply the local
# "pcx write" extension patch.  Upstream is pinned to a known commit.
set -eu
cd "$(dirname "$0")/.."
mkdir -p third_party
PCX_REPO="https://github.com/B1a0k/pcx.git"
PCX_COMMIT="e5f20afe179243d07a6b5d278528eb06e9b7ddb6"

if [ ! -d third_party/pcx/.git ]; then
    git clone "$PCX_REPO" third_party/pcx
    (cd third_party/pcx && git checkout -q "$PCX_COMMIT")
fi

if ! grep -q 'static int cmd_write' third_party/pcx/pcx.c 2>/dev/null; then
    patch -p1 -d third_party/pcx < patches/0001-add-write-subcommand.patch
fi

sh third_party/pcx/build.sh
