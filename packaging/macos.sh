#!/usr/bin/env bash
set -euo pipefail

app=$1
binary="$app/Contents/MacOS/CableScreen"
frameworks="$app/Contents/Frameworks"
resources="$app/Contents/Resources"

mkdir -p "$frameworks" "$resources/share/glib-2.0/schemas"
dylibbundler -b -od -x "$binary" -d "$frameworks" -p '@executable_path/../Frameworks/'
schemas="$resources/share/glib-2.0/schemas"
cp "$(brew --prefix gtk4)/share/glib-2.0/schemas/"*.xml "$schemas/"
glib-compile-schemas "$schemas"

while IFS= read -r -d '' library; do
    codesign --force --sign - "$library"
done < <(find "$frameworks" -type f -name '*.dylib' -print0)
codesign --force --sign - "$app"
codesign --verify --deep --strict "$app"
