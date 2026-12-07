#!/bin/bash
# Build T9Tether.app (universal: x86_64 + arm64). Needs Xcode command-line tools.
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${VERSION:-0.1.0}"
OUT=build
APP="$OUT/T9Tether.app"
SDK="$(xcrun --sdk macosx --show-sdk-path)"

rm -rf "$OUT"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

echo "==> daemon"
xcrun clang -O2 -Wall -Wextra -arch x86_64 -arch arm64 -mmacosx-version-min=13.0 -isysroot "$SDK" \
    daemon/*.c -framework IOKit -framework CoreFoundation -lpthread \
    -o "$APP/Contents/MacOS/t9tetherd"

echo "==> app"
for arch in x86_64 arm64; do
    xcrun swiftc -O -parse-as-library -sdk "$SDK" -target "$arch-apple-macos13.0" \
        app/*.swift -o "$OUT/T9Tether-$arch"
done
lipo -create "$OUT/T9Tether-x86_64" "$OUT/T9Tether-arm64" -output "$APP/Contents/MacOS/T9Tether"
rm "$OUT"/T9Tether-x86_64 "$OUT"/T9Tether-arm64

sed "s/VERSION/$VERSION/g" app/Info.plist > "$APP/Contents/Info.plist"
codesign --force --sign - "$APP/Contents/MacOS/t9tetherd"
codesign --force --sign - "$APP"

ditto -c -k --keepParent "$APP" "$OUT/T9Tether-$VERSION.zip"
echo "==> $OUT/T9Tether-$VERSION.zip"
