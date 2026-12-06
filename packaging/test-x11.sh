#!/usr/bin/env bash
set -euo pipefail

tmp=$(mktemp -d)
pid=
cleanup() {
    if [[ -n "$pid" ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rm -rf "$tmp"
}
trap cleanup EXIT

bind=${CABLESCREEN_TEST_BIND:-127.0.0.1}
GDK_BACKEND=x11 "$1" --mirror --bind "$bind" --viewer-ip "$bind" --port 0 --width 320 --height 240 --fps 10 > "$tmp/host.log" 2>&1 &
pid=$!
url=
for ((attempt = 0; attempt < 50; ++attempt)); do
    url=$(awk '/^Open http:\/\// {print $2; exit}' "$tmp/host.log")
    if [[ -n "$url" ]] || ! kill -0 "$pid" 2>/dev/null; then
        break
    fi
    sleep 0.1
done
if [[ -z "$url" ]]; then
    cat "$tmp/host.log"
    exit 1
fi

curl -fsS --noproxy '*' --interface "$bind" --max-time 5 "${url}" -o "$tmp/viewer.html"
grep -q '<title>CableScreen</title>' "$tmp/viewer.html"
curl -fsS --noproxy '*' --interface "$bind" --max-time 5 -D "$tmp/headers" "${url}frame?after=0" -o "$tmp/frame.jpg"
grep -qi '^content-type: image/jpeg' "$tmp/headers"
test "$(od -An -N 3 -t x1 "$tmp/frame.jpg" | tr -d ' \n')" = ffd8ff
