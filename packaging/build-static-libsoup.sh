#!/usr/bin/env bash
set -euo pipefail

prefix=$(cygpath -am "${1:?Pass the libsoup install directory}")
version=3.8.1
checksum=5013dcef9136f6f861e6529fca578af50c1f52a39219027fb5aff652d1371a04
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

archive="$work/libsoup.tar.xz"
curl --fail --location --retry 3 --output "$archive" \
    "https://download.gnome.org/sources/libsoup/${version%.*}/libsoup-$version.tar.xz"
printf '%s  %s\n' "$checksum" "$archive" | sha256sum --check
tar -xf "$archive" -C "$work"

# Build the archive with direct references to dependency symbols, without DLL imports.
work_native=$(cygpath -am "$work")
CC=clang meson setup "$work_native/build" "$work_native/libsoup-$version" \
    --prefix="$prefix" --libdir=lib --buildtype=release --wrap-mode=nodownload \
    --default-library=static -Dprefer_static=true \
    '-Dc_args=-DNGHTTP2_STATICLIB -DPSL_STATIC -DGLIB_STATIC_COMPILATION -DGOBJECT_STATIC_COMPILATION -DGIO_STATIC_COMPILATION -DGMODULE_STATIC_COMPILATION' \
    -Dtests=false -Dtls_check=false -Dintrospection=disabled -Dvapi=disabled \
    -Ddocs=disabled -Dautobahn=disabled -Dsysprof=disabled -Dgssapi=disabled \
    -Dntlm=disabled -Dbrotli=disabled -Dzstd=disabled -Dpkcs11_tests=disabled
meson compile -C "$work_native/build"
meson install -C "$work_native/build"
