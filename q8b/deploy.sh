#!/bin/sh
# q8b/deploy.sh - put the built image on the boot stick while the board runs Windows.
#
#   BUILDHOST=<linux box> BOARD=<ssh name of the board's Windows> sh q8b/deploy.sh
#
# Copies only to a removable volume labelled UNODOS, checks every file's hash on
# the stick, and writes URC.CFG from the PIN file ($UNODOS_PIN_FILE, default
# ~/.unodos-q8b.pin, made on first use and never printed).
set -e
BUILDHOST="${BUILDHOST:-buildhost}"; BOARD="${BOARD:-q8b}"
QDIR="${QDIR:-/scratch/unodos-q8b}"
PINF="${UNODOS_PIN_FILE:-$HOME/.unodos-q8b.pin}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
[ -s "$PINF" ] || (umask 077; LC_ALL=C tr -dc 'a-km-zA-HJ-NP-Z2-9' < /dev/urandom | head -c 6 > "$PINF")
[ "$(tr -d '\r\n' < "$PINF" | wc -c)" = 6 ] || { echo "FAIL: the PIN in $PINF is not 6 characters"; exit 1; }
ssh "$BUILDHOST" "cd $QDIR/q8b/build/esp && tar cf - *" > "$T/unodos-esp.tar"
scp -q "$BUILDHOST:$QDIR/q8b/build/esp.sha256" "$T/unodos-esp.sha256"
printf 'urc-auth=%s\r\nurc-system\r\n' "$(tr -d '\r\n' < "$PINF")" > "$T/unodos-urc.cfg"
cp "$(dirname "$0")/stick-copy.ps1" "$T/unodos-stick-copy.ps1"
scp -q "$T"/unodos-* "$BOARD:"
ssh "$BOARD" "powershell -NoProfile -ExecutionPolicy Bypass -File unodos-stick-copy.ps1"
