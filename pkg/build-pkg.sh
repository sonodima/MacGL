#!/bin/bash
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/pkg
BUILD=$ROOT/build
OUT=$BUILD/pkg
PRODUCT=$BUILD/MacGL.pkg
VERSION=$(/usr/libexec/PlistBuddy -c 'Print CFBundleVersion' "$BUILD/kext-x86_64/MacVirtIOGPU.plist")
FRONTEND=src/gallium/frontends/macgl
KEXT=$OUT/kext/MacVirtIOGPU.kext/Contents
GA=$KEXT/PlugIns/MacVirtIOGPUGA.plugin/Contents
IOSURFACE=$KEXT/PlugIns/MacVirtIOGPUIOSurface.kext/Contents

# One component per destination folder: a single root at / would restamp the owner and mode of /, /Library and /System.
rm -rf "$OUT" "$PRODUCT"
mkdir -p "$KEXT/MacOS" "$GA/MacOS" "$IOSURFACE/MacOS" "$OUT"/{engine,support,agent,packages,engine-scripts}
chmod 755 "$OUT"/{kext,engine,support,agent}
cp "$BUILD/kext-x86_64/MacVirtIOGPU" "$KEXT/MacOS/"
cp "$BUILD/kext-x86_64/MacVirtIOGPU.plist" "$KEXT/Info.plist"
xcrun lipo -create "$BUILD"/kext-{x86_64,i386}/MacVirtIOGPUGA -output "$GA/MacOS/MacVirtIOGPUGA"
cp "$BUILD/kext-x86_64/MacVirtIOGPUGA.plist" "$GA/Info.plist"
cp "$BUILD/kext-x86_64/MacVirtIOGPUIOSurface" "$IOSURFACE/MacOS/"
cp "$BUILD/kext-x86_64/MacVirtIOGPUIOSurface.plist" "$IOSURFACE/Info.plist"
find "$OUT/kext" -type d -exec chmod 755 {} +
find "$OUT/kext" -type f -exec chmod 644 {} +
xcrun lipo -create "$BUILD"/mesa-{x86_64,i386}/$FRONTEND/GLEngine.bundle -output "$OUT/engine/GLEngine"
chmod 755 "$OUT/engine/GLEngine"
install -m 755 "$BUILD/kext-x86_64/macgl-display" "$SRC/Uninstall MacGL.command" "$OUT/support/"
install -m 644 "$ROOT/kext/agent/org.macgl.display.plist" "$OUT/agent/"
install -m 755 "$SRC"/engine-scripts/* "$BUILD/mesa-x86_64/$FRONTEND/macgl-dispatch-entries" "$OUT/engine-scripts/"

build_component() {
    pkgbuild --root "$OUT/$1" --install-location "$2" --identifier "org.macgl.pkg.$1" --version "$VERSION" \
        --compression legacy "${@:3}" "$OUT/packages/$1.pkg" >/dev/null
}
# The kext keeps its CFBundleVersion across builds, so the Installer's version check would skip it.
pkgbuild --analyze --root "$OUT/kext" "$OUT/kext.plist" >/dev/null
plutil -replace 0.BundleIsVersionChecked -bool NO "$OUT/kext.plist"
build_component kext /System/Library/Extensions --component-plist "$OUT/kext.plist" --scripts "$SRC/kext-scripts"
build_component engine /System/Library/Frameworks/OpenGL.framework/Resources/GLEngine.bundle --scripts "$OUT/engine-scripts"
build_component support "/Library/Application Support/MacGL"
build_component agent /Library/LaunchAgents

# macOS tags every built file with an extended attribute that pkgbuild stores as an AppleDouble "._" entry.
package=$OUT/expanded
for component in "$OUT"/packages/*.pkg; do
    rm -rf "$package"
    pkgutil --expand "$component" "$package"
    gunzip -c "$package/Payload" | bsdtar -cf - --format odc --exclude '._*' @- | gzip -9n >"$package/Payload.new"
    mv "$package/Payload.new" "$package/Payload"
    lsbom "$package/Bom" | grep -v '/\._' >"$package/Bom.txt"
    mkbom -i "$package/Bom.txt" "$package/Bom"
    rm "$package/Bom.txt"
    rm -f "$package"/Scripts/._*
    rm "$component"
    pkgutil --flatten "$package" "$component"
done
productbuild --distribution "$SRC/Distribution.xml" --resources "$SRC/resources" --package-path "$OUT/packages" \
    "$PRODUCT" >/dev/null
echo "built $PRODUCT"
