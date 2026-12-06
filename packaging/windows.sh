#!/usr/bin/env bash
set -euo pipefail

directory=$1
mkdir -p "$directory/gio/modules"
module="$MINGW_PREFIX/lib/gio/modules/libgiognutls.dll"
if [[ ! -f "$module" ]]; then
    printf 'Missing the GIO TLS backend: %s\n' "$module" >&2
    exit 1
fi
cp "$module" "$directory/gio/modules/"

declare -A copied_licenses
copy_runtime_licenses() {
    local binary=$1 package license_file relative
    package=$(pacman -Qqo "$binary") || {
        printf 'Cannot find the package owning runtime file: %s\n' "$binary" >&2
        exit 1
    }
    if [[ -n "${copied_licenses[$package]:-}" ]]; then
        return
    fi
    copied_licenses[$package]=1
    while IFS= read -r license_file; do
        [[ -f "$license_file" ]] || continue
        relative=${license_file#"$MINGW_PREFIX/share/licenses/"}
        mkdir -p "$directory/licenses/$(dirname "$relative")"
        cp -n "$license_file" "$directory/licenses/$relative"
    done < <(pacman -Ql "$package" | awk -v root="$MINGW_PREFIX/share/licenses/" '$2 ~ "^" root {print $2}')
}

copy_runtime_dependencies() {
    local binary=$1 imports library dependency
    imports=$(llvm-readobj --coff-imports "$binary")
    while IFS= read -r dependency; do
        library=${dependency##*/}
        dependency="$MINGW_PREFIX/bin/$library"
        if [[ -f "$dependency" && ! -f "$directory/$library" ]]; then
            cp "$dependency" "$directory/$library"
            copy_runtime_licenses "$dependency"
            copy_runtime_dependencies "$directory/$library"
        fi
    done < <(awk '/^[[:space:]]+Name: .*\.[dD][lL][lL]$/ {print $2}' <<< "$imports")
}

copy_runtime_licenses "$module"
copy_runtime_dependencies "$directory/CableScreen.exe"
copy_runtime_dependencies "$directory/gio/modules/libgiognutls.dll"
gio-querymodules "$directory/gio/modules"

imports=$(llvm-readobj --coff-imports "$directory/CableScreen.exe")
while IFS= read -r library; do
    if [[ -f "$MINGW_PREFIX/bin/$library" && ! -f "$directory/$library" ]]; then
        printf 'CableScreen.exe is missing a required runtime DLL: %s\n' "$library" >&2
        exit 1
    fi
done < <(awk '/^[[:space:]]+Name: .*\.[dD][lL][lL]$/ {print $2}' <<< "$imports")

if [[ ! -f "$directory/CableScreen.exe" ]]; then
    printf 'Expected the Windows host package to contain CableScreen.exe.\n' >&2
    exit 1
fi
