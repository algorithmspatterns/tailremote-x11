#!/usr/bin/env bash
# Builds dist/TailRemoteViewer-macos-<arch>.zip. Works on Linux and macOS, needs only Go and python3.
# Usage: ./build.sh [amd64|arm64]   (amd64 = Intel, the default)
set -euo pipefail
cd "$(dirname "$0")"
arch="${1:-amd64}"
case "$arch" in amd64|arm64) ;; *) echo "Unknown architecture: $arch" >&2; exit 1 ;; esac

go test ./...
python3 -c 'import plistlib; plistlib.load(open("packaging/Info.plist", "rb"))'
root="dist/TailRemoteViewer-macos-$arch"
app="$root/TailRemote Viewer.app/Contents"
rm -rf "$root" "$root.zip"
mkdir -p "$app/MacOS" "$app/Resources"
CGO_ENABLED=0 GOOS=darwin GOARCH="$arch" go build -trimpath -ldflags='-s -w' -o "$app/MacOS/TailRemoteViewer" .
cp packaging/Info.plist "$app/"
cp ../macos/Packaging/TailRemote.icns "$app/Resources/"
cp packaging/install.command "$root/"
chmod +x "$root/install.command"
# shutil keeps the executable bits.
python3 -c 'import shutil,sys; shutil.make_archive(sys.argv[1], "zip", "dist", sys.argv[1].split("/")[1])' "$root"
echo "$PWD/$root.zip"
