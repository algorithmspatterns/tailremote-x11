#!/bin/bash
# Run this on the Mac. It installs the app that is next to this file.
set -euo pipefail
cd "$(dirname "$0")"
app="TailRemote Viewer.app"
bundle_id="local.tailremote-x11.viewer"
target="$HOME/Applications/$app"

[ -d "$app" ] || { echo "\"$app\" is not next to this script."; exit 1; }
if pgrep -x TailRemoteViewer >/dev/null; then
  echo "Quit TailRemote Viewer first, then run this again."
  exit 1
fi
mkdir -p "$HOME/Applications"
rm -rf "$target"
cp -R "$app" "$target"
xattr -dr com.apple.quarantine "$target" 2>/dev/null || true
codesign --force --sign - "$target"
# Accessibility is given to one exact build. Remove the old entry, or the switch looks on but does nothing.
tccutil reset Accessibility "$bundle_id" >/dev/null 2>&1 || true
open "$target"
echo "Installed: $target"
echo "Turn it on in System Settings > Privacy & Security > Accessibility."
