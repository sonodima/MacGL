#!/bin/bash
set -euo pipefail

DMG=$1
WORK=$(cd "$(dirname "$0")/.." && pwd)/work
MNT=$(mktemp -d "${TMPDIR:-/tmp}/macgl-mnt.XXXX")
TMP=$(mktemp -d "${TMPDIR:-/tmp}/macgl-pkg.XXXX")
cleanup() {
  hdiutil detach -quiet "$MNT" 2>/dev/null || true
  rm -rf "$TMP"; rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

extract_pkg() {
  rm -rf "$TMP/x"; pkgutil --expand "$1" "$TMP/x"
  mkdir -p "$2"
  (cd "$2" && gunzip -c "$TMP/x/Payload" | cpio -idmu --quiet)
}

hdiutil attach -readonly -nobrowse -noverify -quiet -mountpoint "$MNT" "$DMG"
extract_pkg "$MNT/Packages/MacOSX10.6.pkg" "$WORK/sdk/10.6"
extract_pkg "$MNT/Packages/MacOSX10.6.Patch1.pkg" "$WORK/sdk/10.6"
echo "extracted the 10.6 SDK -> $WORK/sdk/10.6"
