#!/usr/bin/env bash
set -euo pipefail

directory=$1
imports=$(llvm-readobj --coff-imports "$directory/CableScreen.exe")
while IFS= read -r library; do
    if [[ -f "$MINGW_PREFIX/bin/$library" ]]; then
        printf 'CableScreen.exe still imports a packaged runtime DLL: %s\n' "$library" >&2
        exit 1
    fi
done < <(awk '/^[[:space:]]+Name: .*\.[dD][lL][lL]$/ {print $2}' <<< "$imports")

if [[ $(find "$directory" -type f | wc -l) -ne 1 ]]; then
    printf 'Expected the Windows host package to contain only CableScreen.exe.\n' >&2
    exit 1
fi
