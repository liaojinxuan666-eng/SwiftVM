#!/bin/zsh
# Builds SwiftVM for iOS and writes build/SwiftVM.ipa (or build/SwiftVM.tipa with --trollstore).
set -e
IOS="$(cd "$(dirname "$0")/.." && pwd)"
TROLLSTORE=false
[ "$1" = "--trollstore" ] && TROLLSTORE=true

OUT_DIR="$IOS/../build"
mkdir -p "$OUT_DIR"
OUT="${SWIFTVM_IPA_OUT:-$OUT_DIR/SwiftVM.ipa}"
[ "$TROLLSTORE" = true ] && OUT="${SWIFTVM_TIPA_OUT:-$OUT_DIR/SwiftVM.tipa}"

cd "$IOS"
xcodegen generate >/dev/null

DD="$IOS/build/DerivedData"
mkdir -p "$IOS/build"
xcodebuild -project SwiftVM.xcodeproj -scheme SwiftVM -configuration Release \
    -sdk iphoneos -destination 'generic/platform=iOS' \
    -derivedDataPath "$DD" -skipPackagePluginValidation \
    CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY="" \
    build > "$DD.buildlog" 2>&1 || {
    tail -n 60 "$DD.buildlog"
    echo "==> the build failed; nothing packaged" >&2
    exit 1
}
grep -E "BUILD" "$DD.buildlog" || true

APP="$DD/Build/Products/Release-iphoneos/SwiftVM.app"
[ -f "$APP/SwiftVM" ] || { echo "==> MISSING SwiftVM binary" >&2; exit 1; }

STAGE="$(mktemp -d "$DD/stage.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/Payload"
cp -R "$APP" "$STAGE/Payload/"

ENT="$STAGE/entitlements.plist"
cp "$IOS/${SWIFTVM_ENTITLEMENTS:-SwiftVM/SwiftVM.entitlements}" "$ENT"
BANNED_KEYS=("com.apple.private.cs.debugger" "dynamic-codesigning" "com.apple.private.skip-library-validation")
if [ "$TROLLSTORE" = true ]; then
    for k in "${BANNED_KEYS[@]}"; do
        plutil -remove "$k" "$ENT" 2>/dev/null || true
    done
fi

SAPP="$STAGE/Payload/SwiftVM.app"
codesign --force --sign - --timestamp=none --entitlements "$ENT" "$SAPP"

( cd "$STAGE" && zip -qry "$STAGE/package.tmp" Payload )
mv -f "$STAGE/package.tmp" "$OUT"
echo "==> $OUT ($(du -h "$OUT" | cut -f1))"
