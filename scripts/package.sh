#!/bin/sh
# Build a release archive: source + prebuilt linux/amd64 static binaries.
# Usage: scripts/package.sh [version]
set -eu
cd "$(dirname "$0")/.."

VERSION="${1:-v0.1.0}"
COMMIT="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
BUILD_TIME="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
ARCH="$(uname -m)"
case "$ARCH" in
    x86_64|amd64) ARCH="amd64" ;;
    aarch64|arm64) ARCH="arm64" ;;
esac
NAME="ngwnflag-${VERSION}-linux-${ARCH}"

echo "[*] building binaries"
make >/dev/null

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT INT TERM
ROOT="$STAGE/$NAME"
mkdir -p "$ROOT/dist"

# Source and docs (exclude upstream pcx checkout; it is fetched by prepare-pcx.sh)
cp -a README.md LICENSE Makefile go.mod go.sum "$ROOT/"
cp -a src cmd internal scripts patches tests docs examples third_party "$ROOT/"
rm -rf "$ROOT/third_party/pcx" "$ROOT/scripts/__pycache__" "$ROOT/tests/__pycache__"

# Prebuilt static binaries
cp dist/ngwnflag dist/ngwnflag-gui "$ROOT/dist/"
chmod 755 "$ROOT/dist/ngwnflag" "$ROOT/dist/ngwnflag-gui"

# Build metadata
GO_VERSION="$(go version 2>/dev/null || echo 'go not available')"
CC_VERSION="$(cc --version 2>/dev/null | head -n1 || echo 'cc not available')"
{
    echo "name: $NAME"
    echo "version: $VERSION"
    echo "git commit: $COMMIT"
    echo "build time (UTC): $BUILD_TIME"
    echo "target: linux/$ARCH"
    echo
    echo "built with:"
    echo "  $CC_VERSION"
    echo "  $GO_VERSION"
    echo
    echo "contents:"
    echo "  dist/ngwnflag       C static payload (target-side)"
    echo "  dist/ngwnflag-gui   Go+Gin attacker console"
    echo "  src/ cmd/ internal/ source code"
    echo "  third_party/        upstream PCX is fetched by scripts/prepare-pcx.sh"
    echo
    echo "run:"
    echo "  ./dist/ngwnflag-gui --addr 127.0.0.1:8080 --lhost <attacker-ip> --lport 4444"
} > "$ROOT/MANIFEST.txt"

mkdir -p release
TARBALL="release/${NAME}.tar.gz"
tar -czf "$TARBALL" -C "$STAGE" "$NAME"

ZIPBALL="release/${NAME}.zip"
python3 - "$STAGE" "$NAME" "$ZIPBALL" <<'PY'
import os, sys, zipfile
stage, name, out = sys.argv[1], sys.argv[2], sys.argv[3]
root = os.path.join(stage, name)
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for base, dirs, files in os.walk(root):
        dirs.sort()
        for f in sorted(files):
            path = os.path.join(base, f)
            z.write(path, os.path.join(name, os.path.relpath(path, root)))
PY

( cd release && sha256sum "$(basename "$TARBALL")" "$(basename "$ZIPBALL")" > SHA256SUMS )

echo "[+] $TARBALL"
echo "[+] $ZIPBALL"
echo "[+] release/SHA256SUMS"
ls -lh "$TARBALL" "$ZIPBALL"
