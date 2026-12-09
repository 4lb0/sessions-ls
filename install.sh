#!/bin/sh
# Install a released sessions-ls: the native binaries plus the Python picker.
#
#   curl -fsSL https://raw.githubusercontent.com/4lb0/sessions-ls/main/install.sh | sh
#   PREFIX=/usr/local ./install.sh          # system-wide, needs write access
#   ./install.sh                            # from an extracted release tarball
#
# Installs into $PREFIX/share/sessions-ls and links into $PREFIX/bin.
# Override with SESSIONS_LS_DIR and SESSIONS_LS_BIN.
set -eu

REPO=${SESSIONS_LS_REPO:-4lb0/sessions-ls}
PREFIX=${PREFIX:-$HOME/.local}
APPDIR=${SESSIONS_LS_DIR:-$PREFIX/share/sessions-ls}
BINDIR=${SESSIONS_LS_BIN:-$PREFIX/bin}

say() { printf '%s\n' "$*"; }
die() { printf 'install: %s\n' "$*" >&2; exit 1; }

# Local mode: running from an extracted tarball (regardless of cwd).
self_dir=$(CDPATH='' cd -P "$(dirname "$0")" && pwd) || self_dir=
if [ -n "$self_dir" ] && [ -f "$self_dir/sessions-ls.py" ] \
        && [ -f "$self_dir/sessions-ls" ] && [ -f "$self_dir/VERSION" ] \
        && [ -x "$self_dir/sl-fast" ]; then
    src=$self_dir
    trap - EXIT INT TERM
else
    os=$(uname -s)
    arch=$(uname -m)
    case $os in
        Linux)
            case $arch in
                x86_64|amd64) target=linux-x86_64 ;;
                i386|i486|i586|i686) target=linux-i386 ;;
                *) die "no release for Linux $arch" ;;
            esac
            ;;
        Darwin)
            target=macos-universal
            ;;
        *)
            die "unsupported OS: $os"
            ;;
    esac

    tmp=$(mktemp -d "${TMPDIR:-/tmp}/sessions-ls.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT INT TERM
    base=${SESSIONS_LS_BASE_URL:-https://github.com/$REPO/releases/latest/download}
    asset="sessions-ls-$target.tar.gz"

    say "==> downloading $asset"
    curl -fsSL "$base/$asset" -o "$tmp/$asset" \
        || die "download failed: $base/$asset"

    if curl -fsSL "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" 2>/dev/null; then
        say "==> verifying checksum"
        if command -v sha256sum >/dev/null 2>&1; then
            (cd "$tmp" && grep " $asset\$" SHA256SUMS | sha256sum -c -) \
                || die "checksum verification failed"
        else
            (cd "$tmp" && grep " $asset\$" SHA256SUMS | shasum -a 256 -c -) \
                || die "checksum verification failed"
        fi
    else
        say "==> SHA256SUMS unavailable, skipping checksum"
    fi

    mkdir -p "$tmp/app"
    tar -xzf "$tmp/$asset" -C "$tmp/app" --strip-components=1
    src=$tmp/app
fi

mkdir -p "$APPDIR" "$BINDIR"
for f in sessions-ls sessions-ls.py sl-fast tlock tlock-monitor; do
    [ -f "$src/$f" ] || die "missing $f in $src"
    cp -f "$src/$f" "$APPDIR/$f"
done
chmod +x "$APPDIR/sessions-ls" "$APPDIR/sessions-ls.py" \
         "$APPDIR/sl-fast" "$APPDIR/tlock" "$APPDIR/tlock-monitor"

ln -sfn "$APPDIR/sessions-ls" "$BINDIR/sessions-ls"
ln -sfn "$APPDIR/sessions-ls" "$BINDIR/sl"
ln -sfn "$APPDIR/sl-fast" "$BINDIR/sl-fast"
ln -sfn "$APPDIR/tlock" "$BINDIR/tlock"
ln -sfn "$APPDIR/tlock-monitor" "$BINDIR/tlock-monitor"

if ! command -v python3 >/dev/null 2>&1; then
    say "warning: python3 not found; the interactive picker needs it"
fi

say "==> installed in $APPDIR"
say "    links: $BINDIR/{sessions-ls,sl,sl-fast,tlock,tlock-monitor}"
case :$PATH: in
    *":$BINDIR:"*) ;;
    *) say "    add $BINDIR to PATH to use them" ;;
esac
