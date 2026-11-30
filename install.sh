#!/bin/sh
# tinycode installer:
#   curl -fsSL https://raw.githubusercontent.com/ljezny/tinycode/main/install.sh | sh
#
# Downloads the source of the main branch, builds it (needs cc and make) and installs
#   tinycode    -> $TINYCODE_BIN_DIR (default /usr/local/bin if writable, else ~/.local/bin)
#   cacert.pem  -> <bin dir>/../share/tinycode/
# Options (environment): TINYCODE_BIN_DIR, TINYCODE_REF (branch, tag or commit; default main),
#   TINYCODE_TLS (bearssl | openssl | none; default bearssl).
set -e

REPO=ljezny/tinycode
REF=${TINYCODE_REF:-main}
TLS=${TINYCODE_TLS:-bearssl}

say() { printf '%s\n' "$*"; }
die() { printf 'tinycode install: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

fetch() { # url [extra header] -> stdout
    if have curl; then
        if [ -n "$2" ]; then curl -fsSL -H "$2" "$1"; else curl -fsSL "$1"; fi
    elif have wget; then
        if [ -n "$2" ]; then wget -qO- --header="$2" "$1"; else wget -qO- "$1"; fi
    else
        die "needs curl or wget"
    fi
}

have make || die "needs make (macOS: xcode-select --install; Debian/Ubuntu: apt install build-essential)"
have cc || have gcc || have clang || die "needs a C compiler (cc)"
have tar || die "needs tar"

# where to install
if [ -n "$TINYCODE_BIN_DIR" ]; then
    BIN_DIR=$TINYCODE_BIN_DIR
elif [ -d /usr/local/bin ] && [ -w /usr/local/bin ]; then
    BIN_DIR=/usr/local/bin
else
    BIN_DIR=$HOME/.local/bin
fi
SHARE_DIR=$(dirname "$BIN_DIR")/share/tinycode

# exact commit, so the binary knows its version for the update check
SHA=$(fetch "https://api.github.com/repos/$REPO/commits/$REF" \
            "Accept: application/vnd.github.sha" 2>/dev/null || true)
case "$SHA" in
    [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]*) ;;
    *) SHA= ;;
esac

TMP=$(mktemp -d 2>/dev/null || mktemp -d -t tinycode)
trap 'rm -rf "$TMP"' EXIT INT TERM

say "downloading tinycode ${SHA:-$REF}..."
fetch "https://codeload.github.com/$REPO/tar.gz/${SHA:-$REF}" > "$TMP/src.tar.gz" \
    || die "download failed"
mkdir "$TMP/src"
tar -xzf "$TMP/src.tar.gz" -C "$TMP/src" --strip-components=1 2>/dev/null || {
    # old tar without --strip-components
    (cd "$TMP/src" && tar -xzf ../src.tar.gz) || die "cannot unpack"
    inner=$(ls "$TMP/src")
    mv "$TMP/src/$inner" "$TMP/build" && rmdir "$TMP/src" && mv "$TMP/build" "$TMP/src"
}

JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)
say "building (TLS=$TLS, $JOBS jobs)..."
(cd "$TMP/src" && make -j"$JOBS" TLS="$TLS" GIT_COMMIT="$SHA" >"$TMP/build.log" 2>&1) || {
    tail -20 "$TMP/build.log" >&2
    die "build failed (full log above)"
}

mkdir -p "$BIN_DIR" "$SHARE_DIR"
# copy next to the target and rename: replaces a running binary (or a symlink) safely
cp "$TMP/src/tinycode" "$BIN_DIR/.tinycode.new"
chmod 755 "$BIN_DIR/.tinycode.new"
mv -f "$BIN_DIR/.tinycode.new" "$BIN_DIR/tinycode"
cp "$TMP/src/certs/cacert.pem" "$SHARE_DIR/cacert.pem"

say "installed $("$BIN_DIR/tinycode" --version) to $BIN_DIR/tinycode"
case ":$PATH:" in
    *":$BIN_DIR:"*) ;;
    *) say "note: $BIN_DIR is not in your PATH; add this to your shell profile:"
       say "  export PATH=\"$BIN_DIR:\$PATH\"" ;;
esac
if [ ! -f "$HOME/.tinycode/config" ]; then
    # first install: find Ollama models and ask for a Claude API key
    # (stdin is the curl pipe, so talk to the terminal directly)
    if [ -t 1 ] && (exec </dev/tty) 2>/dev/null; then
        say ""
        "$BIN_DIR/tinycode" --setup </dev/tty || true
    else
        say "next: run \`tinycode --setup\` to pick a model and set an API key"
    fi
else
    say "config: ~/.tinycode/config (kept; \`tinycode --setup\` writes a new one)"
fi
