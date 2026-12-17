#!/bin/sh
# Fetch the upstream pcx reference implementation and apply the local
# "pcx write" extension patch.  Upstream is pinned to a known commit.
set -eu
cd "$(dirname "$0")/.."
mkdir -p vendor
PCX_REPO="https://github.com/B1a0k/pcx.git"
PCX_COMMIT="e5f20afe179243d07a6b5d278528eb06e9b7ddb6"

if [ ! -d vendor/pcx/.git ]; then
    git clone "$PCX_REPO" vendor/pcx
    (cd vendor/pcx && git checkout -q "$PCX_COMMIT")
fi

if ! grep -q 'static int cmd_write' vendor/pcx/pcx.c 2>/dev/null; then
    patch -p1 -d vendor/pcx < patches/0001-add-write-subcommand.patch
fi

sh vendor/pcx/build.sh
