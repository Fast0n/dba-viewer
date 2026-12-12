#!/usr/bin/env bash
# Compila dba-viewer per tutti i sistemi e dba2mp4 per Windows/Linux (macOS: vedi workflow).
set -euo pipefail
cd "$(dirname "$0")"
VER="${1:-$(git describe --tags --always 2>/dev/null || echo dev)}"
mkdir -p dist
for t in windows/amd64 linux/amd64 linux/arm64 darwin/amd64 darwin/arm64; do
  os=${t%/*}; arch=${t#*/}; name=$os; [ "$os" = darwin ] && name=macos
  ext=""; [ "$os" = windows ] && ext=".exe"
  echo "dba-viewer $name/$arch"
  CGO_ENABLED=0 GOOS=$os GOARCH=$arch go build -trimpath -ldflags "-s -w -X main.version=$VER" \
    -o "dist/dba-viewer-$name-$arch$ext" .
done
if command -v x86_64-w64-mingw32-g++ >/dev/null; then
  echo "dba2mp4 windows/amd64"
  x86_64-w64-mingw32-g++ -O3 -std=c++17 -municode -static -s -o dist/dba2mp4-windows-amd64.exe tools/dba2mp4/dba2mp4.cpp
fi
if [ "$(uname -s)" = Linux ]; then
  case "$(uname -m)" in aarch64|arm64) arch=arm64 ;; *) arch=amd64 ;; esac
  echo "dba2mp4 linux/$arch"
  g++ -O3 -std=c++17 -static -s -o "dist/dba2mp4-linux-$arch" tools/dba2mp4/dba2mp4.cpp
fi
ls -l dist
