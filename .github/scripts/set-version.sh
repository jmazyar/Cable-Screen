#!/usr/bin/env bash
# Writes a release version, such as 0.1, 1.2.3 or 1.2.3-beta.1, into the build files.
# CMake and Android version codes take numbers only, so 1.2.3-beta.1 becomes 1.2.3 there.
set -euo pipefail
version="$1"
numeric="${version%%-*}"
IFS=. read -r major minor patch <<< "$numeric"
patch="${patch:-0}"
code=$((major * 10000 + minor * 100 + patch))

perl -pi -e "s/^(project\(CableScreen VERSION )[0-9.]+/\${1}$numeric/" CMakeLists.txt
perl -pi -e "s/^(\s*versionName = \")[^\"]*/\${1}$version/; s/^(\s*versionCode = )\d+/\${1}$code/" android/build.gradle.kts

grep -m1 '^project(CableScreen' CMakeLists.txt
grep -E 'version(Name|Code) =' android/build.gradle.kts
