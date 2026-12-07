#!/usr/bin/env bash
# Verifies that CableScreen.exe is self-contained and stages licenses of the statically linked libraries.
set -euo pipefail

directory=$1
executable="$directory/CableScreen.exe"
if [[ ! -f "$executable" ]]; then
    printf 'Expected the Windows host package to contain CableScreen.exe.\n' >&2
    exit 1
fi

# Any import that MSYS2 provides would have to ship next to the executable: reject it.
imports=$(llvm-readobj --coff-imports "$executable" | awk '/^[[:space:]]+Name: .*\.[dD][lL][lL]$/ {print $2}')
status=0
while IFS= read -r library; do
    if [[ -f "$MINGW_PREFIX/bin/$library" ]]; then
        printf 'CableScreen.exe still depends on a non-system DLL: %s\n' "$library" >&2
        status=1
    fi
done <<< "$imports"
if (( status )); then
    exit 1
fi
printf 'CableScreen.exe imports only Windows system DLLs:\n%s\n' "$imports"

declare -A copied_licenses
copy_licenses() {
    local file=$1 package license_file relative
    package=$(pacman -Qqo "$file") || {
        printf 'Cannot find the package owning %s\n' "$file" >&2
        exit 1
    }
    [[ -z "${copied_licenses[$package]:-}" ]] || return 0
    copied_licenses[$package]=1
    while IFS= read -r license_file; do
        [[ -f "$license_file" ]] || continue
        relative=${license_file#"$MINGW_PREFIX/share/licenses/"}
        mkdir -p "$directory/licenses/$(dirname "$relative")"
        cp -n "$license_file" "$directory/licenses/$relative"
    done < <(pacman -Ql "$package" | awk -v root="$MINGW_PREFIX/share/licenses/" '$2 ~ "^" root {print $2}')
}

for archive in libssl.a libcrypto.a libjpeg.a libc++.a libunwind.a libwinpthread.a; do
    if [[ -f "$MINGW_PREFIX/lib/$archive" ]]; then
        copy_licenses "$MINGW_PREFIX/lib/$archive"
    fi
done
