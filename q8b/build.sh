#!/bin/sh
# q8b/push.sh [mk.sh args via env] - stage the sources onto the Linux build box and build.
#   BUILDHOST=<ssh alias>  QDIR=<dir on that box>  APPS=0 skips the modules
set -e
cd "$(dirname "$0")/.."
BUILDHOST="${BUILDHOST:-buildhost}"
QDIR="${QDIR:-/scratch/unodos-q8b}"
ssh "$BUILDHOST" "mkdir -p $QDIR"
tar czf - --exclude=pc64/build --exclude=pc64/shots --exclude=pc64/flash --exclude=pc64/guest \
    --exclude=q8b/build pc64 unoui uno3d unosound unomedia unoacpi unojs unoweb unodoc unosched \
    unorx csslib cosmo64 q8b tools/check_licenses.py THIRD-PARTY.md \
    | ssh "$BUILDHOST" "tar xzf - -C $QDIR"
ssh "$BUILDHOST" "cd $QDIR && APPS=${APPS:-1} UNO_EXTRA='${UNO_EXTRA:-}' bash q8b/mk.sh"
