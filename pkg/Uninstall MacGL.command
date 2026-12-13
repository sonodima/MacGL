#!/bin/sh
set -e
if [ "$(id -u)" != 0 ]; then
    exec sudo "$0"
fi

RESOURCES=/System/Library/Frameworks/OpenGL.framework/Resources
ENGINE=$RESOURCES/GLEngine.bundle
APPLE=$RESOURCES/GLEngine.bundle.apple
rm -f "$ENGINE/dispatch-entries"
# A system update may have put back an Apple engine newer than the saved copy.
if codesign -v "$ENGINE/GLEngine" 2>/dev/null; then
    rm -rf "$APPLE"
elif [ -d "$APPLE" ]; then
    rm -rf "$ENGINE"
    mv "$APPLE" "$ENGINE"
fi
if [ -f "/Library/Application Support/MacGL/library-validation" ]; then
    defaults delete /Library/Preferences/com.apple.security.libraryvalidation DisableLibraryValidation || true
fi
rm -rf /System/Library/Extensions/MacVirtIOGPU.kext /Library/LaunchAgents/org.macgl.display.plist \
    "/Library/Application Support/MacGL"
for id in $(pkgutil --pkgs | grep '^org\.macgl\.pkg\.'); do
    pkgutil --forget "$id" >/dev/null
done
kextcache -update-volume /
echo "MacGL is removed: restart to finish."
