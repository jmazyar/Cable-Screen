#!/usr/bin/env bash
set -euo pipefail

binaries=$1
app=$2
macos="$app/Contents/MacOS"
resources="$app/Contents/Resources"
mkdir -p "$macos" "$resources"

cp "$binaries/CableScreen" "$binaries/CableScreenHost" "$macos/"
cp assets/cablescreen.icns "$resources/"
cp packaging/Info.plist "$app/Contents/Info.plist"
version=$("$macos/CableScreenHost" --version)
version=${version##* }
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $version" "$app/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $version" "$app/Contents/Info.plist"
codesign --force --sign - "$macos/CableScreenHost"
codesign --force --sign - "$app"
codesign --verify --deep --strict "$app"
