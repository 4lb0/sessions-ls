#!/bin/sh
# Build one release tarball: dist/sessions-ls-<target>.tar.gz
#
#   scripts/build-release.sh linux-x86_64
#   scripts/build-release.sh linux-i386      (x86 32-bit)
#   scripts/build-release.sh macos-universal (arm64 + x86_64)
#
# Linux uses zig cc + musl + the SQLite amalgamation so the result is a static,
# glibc-independent binary (also correct on i386, where time_t is 32-bit).
# macOS uses the SDK's universal sqlite3.
set -eu

cd "$(dirname "$0")/.."

target=${1:-}
case $target in
    linux-x86_64)  triple=x86_64-linux-musl ;;
    linux-i386)    triple=x86-linux-musl ;;
    macos-universal) ;;
    *)
        echo "usage: $0 linux-x86_64|linux-i386|macos-universal" >&2
        exit 2
        ;;
esac

VERSION=$(sed -n 's/^VERSION = "\(.*\)"/\1/p' sessions-ls.py)
[ -n "$VERSION" ] || { echo "cannot read VERSION from sessions-ls.py" >&2; exit 1; }

SQLITE_VER=3550000
SQLITE_YEAR=2026
SQLITE_DIR=third_party/sqlite

fetch_sqlite() {
    [ -f "$SQLITE_DIR/sqlite3.c" ] && [ -f "$SQLITE_DIR/sqlite3.h" ] && return
    echo "==> fetching SQLite $SQLITE_VER amalgamation"
    mkdir -p "$SQLITE_DIR"
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/sqlite.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    curl -fsSL "https://www.sqlite.org/$SQLITE_YEAR/sqlite-amalgamation-$SQLITE_VER.zip" \
        -o "$tmp/sqlite.zip"
    unzip -q "$tmp/sqlite.zip" -d "$tmp"
    cp "$tmp"/sqlite-amalgamation-*/sqlite3.c "$SQLITE_DIR/"
    cp "$tmp"/sqlite-amalgamation-*/sqlite3.h "$SQLITE_DIR/"
    rm -rf "$tmp"
    trap - EXIT
}

echo "==> building sessions-ls $VERSION for $target"
make clean >/dev/null

case $target in
    linux-*)
        fetch_sqlite
        make CC="zig cc -target $triple" \
             SQLITE_SRC="$SQLITE_DIR/sqlite3.c" \
             SQLITE_CFLAGS="-I$SQLITE_DIR" \
             SQLITE_LIBS= \
             LDFLAGS_EXTRA="-static -s"
        file build/sl-fast build/tlock
        ;;
    macos-universal)
        # Force the SDK's universal libsqlite3: a Homebrew sqlite3 in
        # PKG_CONFIG_PATH is not universal and would break the x86_64 slice.
        make CC="clang -arch arm64 -arch x86_64 -mmacosx-version-min=11.0" \
             SQLITE_CFLAGS= SQLITE_LIBS=-lsqlite3
        lipo -archs build/sl-fast
        lipo -archs build/tlock
        ;;
esac

stage=$(mktemp -d "${TMPDIR:-/tmp}/sessions-ls.XXXXXX")
trap 'rm -rf "$stage"' EXIT
app=$stage/sessions-ls
mkdir -p "$app"

cp sessions-ls sessions-ls.py tlock-monitor README.md LICENSE TLOCK.md install.sh "$app/"
cp build/sl-fast build/tlock "$app/"
chmod +x "$app/sessions-ls" "$app/sessions-ls.py" "$app/tlock-monitor" \
         "$app/sl-fast" "$app/tlock"
printf '%s\n' "$VERSION" > "$app/VERSION"

mkdir -p dist
out=dist/sessions-ls-$target.tar.gz
tar -C "$stage" -czf "$out" sessions-ls
echo "==> $out"
shasum -a 256 "$out" 2>/dev/null || sha256sum "$out"
