#!/usr/bin/env bash
set -euo pipefail

directory=$1
queue=("$directory/CableScreen.exe" "$directory/CableScreenHost.exe")
for ((i = 0; i < ${#queue[@]}; ++i)); do
    imports=$(llvm-readobj --coff-imports "${queue[i]}")
    while IFS= read -r library; do
        if [[ -f "$MINGW_PREFIX/bin/$library" && ! -f "$directory/$library" ]]; then
            cp "$MINGW_PREFIX/bin/$library" "$directory/"
            queue+=("$directory/$library")
        fi
    done < <(awk '/^[[:space:]]+Name: .*\.[dD][lL][lL]$/ {print $2}' <<< "$imports")
done

mkdir -p "$directory/share/glib-2.0/schemas"
cp "$MINGW_PREFIX/share/glib-2.0/schemas/gschemas.compiled" "$directory/share/glib-2.0/schemas/"
