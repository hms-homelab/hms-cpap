#!/usr/bin/env bash
#
# Make the folder that becomes hms-cpap-macos-arm64.zip runnable on a Mac
# without Homebrew: copy every non-system library hms_cpap loads into lib/
# beside it and point the load commands there, as package-macos.sh does for
# HmsCpap.app.
#
# Until 7.4.0 the zip held the bare build of hms_cpap, which loads jsoncpp,
# drogon's dependencies, OpenSSL, libpq, libpqxx, mysql-client, libharu,
# spdlog, fmt, brotli and more from /opt/homebrew, so on a Mac without those
# it stopped at launch with "Library not loaded".
#
# Usage:  scripts/package-macos-zip.sh <release-dir>
#   release-dir  holds hms_cpap (and static/, models/, ...); lib/ is made in it
set -euo pipefail

REL="${1:?usage: package-macos-zip.sh <release-dir>}"
BIN="$REL/hms_cpap"
LIB="$REL/lib"
[ -f "$BIN" ] || { echo "missing: $BIN" >&2; exit 1; }
mkdir -p "$LIB"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
: > "$WORK/seen"

# Where an @rpath reference resolves to (paho MQTT, built from source, has one).
resolve_rpath() {
    local ref="${1#@rpath/}" dir
    for dir in $(otool -l "$2" 2>/dev/null | awk '/LC_RPATH/{f=1} f&&/path /{print $2; f=0}') \
               /opt/homebrew/lib /usr/local/lib; do
        case "$dir" in @*) continue;; esac
        [ -f "$dir/$ref" ] && { echo "$dir/$ref"; return; }
    done
}

# The libraries a file loads that macOS does not ship.
outside_deps() {
    local raw
    raw=$(otool -L "$1" 2>/dev/null | tail -n +2 | awk '{print $1}' || true)
    { echo "$raw" | grep -E '^(/opt/homebrew|/usr/local)/' | grep '\.dylib'; } || true
    { echo "$raw" | grep '^@rpath/' || true; } | while IFS= read -r ref; do
        [ -n "$ref" ] && resolve_rpath "$ref" "$1"
    done || true
}

# Breadth-first over the dependency graph; `seen` stops the cycles.
outside_deps "$BIN" > "$WORK/queue"
while [ -s "$WORK/queue" ]; do
    lib=$(head -1 "$WORK/queue")
    sed -i '' '1d' "$WORK/queue" 2>/dev/null || sed -i '1d' "$WORK/queue"
    [ -n "$lib" ] || continue
    grep -Fxq "$lib" "$WORK/seen" && continue
    echo "$lib" >> "$WORK/seen"
    outside_deps "$lib" | while IFS= read -r d; do
        grep -Fxq "$d" "$WORK/seen" || echo "$d" >> "$WORK/queue"
    done
done
echo "==> $(wc -l < "$WORK/seen" | tr -d ' ') libraries into $LIB"

while IFS= read -r dep; do
    cp -f "$dep" "$LIB/$(basename "$dep")"
    chmod u+w "$LIB/$(basename "$dep")"
done < "$WORK/seen"

# Every reference to a copied library, by the exact string the load command
# carries (an absolute path, or @rpath/...), to `prefix`/<name>.
retarget() {
    local file="$1" prefix="$2" ref
    for ref in $(otool -L "$file" 2>/dev/null | tail -n +2 | awk '{print $1}'); do
        case "$ref" in /opt/homebrew/*|/usr/local/*|@rpath/*) ;; *) continue;; esac
        [ -f "$LIB/$(basename "$ref")" ] || continue
        install_name_tool -change "$ref" "$prefix/$(basename "$ref")" "$file" 2>/dev/null
    done
}

retarget "$BIN" "@executable_path/lib"
for f in "$LIB"/*.dylib; do
    install_name_tool -id "@loader_path/$(basename "$f")" "$f" 2>/dev/null
    retarget "$f" "@loader_path"
done

# install_name_tool breaks the signature; Apple silicon will not run an
# unsigned arm64 binary, so each one gets an ad-hoc signature again.
for f in "$LIB"/*.dylib "$BIN"; do codesign --force --sign - "$f" >/dev/null 2>&1; done

echo "==> checking nothing loads from outside the folder"
LEAKS=0
for f in "$BIN" "$LIB"/*.dylib; do
    refs=$(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local|@rpath)/' || true)
    if [ -n "$refs" ]; then echo "   $f"; echo "$refs" | sed 's/^/      /'; LEAKS=1; fi
done
[ "$LEAKS" -eq 0 ] || { echo "!! the zip still needs Homebrew" >&2; exit 1; }
echo "   ok self-contained"
