#!/bin/sh
# q8b/deploy.sh - put the built image on the boot stick while the board runs Windows.
#
#   BUILDHOST=<linux box> BOARD=<ssh name of the board's Windows> sh q8b/deploy.sh
#
# Copies only to a removable volume labelled UNODOS, checks every file's hash on
# the stick, and writes URC.CFG from the PIN file ($UNODOS_PIN_FILE, default
# ~/.unodos-q8b.pin, made on first use and never printed).
#
# GPUFW=<folder> adds the GPU's firmware: a660_gmu.bin, a660_sqe.fw (from linux-firmware,
# or /lib/firmware/qcom on the board's Linux) and this board's own qcdxkmsuc8280.mbn.
# They are Qualcomm's and are not in this repository. Once on the stick they stay there.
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
if [ -n "${GPUFW:-}" ]; then
    mkdir -p "$T/fw/GPU"
    cp "$GPUFW/a660_gmu.bin" "$T/fw/GPU/A660GMU.BIN"; cp "$GPUFW/a660_sqe.fw" "$T/fw/GPU/A660SQE.FW"
    cp "$GPUFW/qcdxkmsuc8280.mbn" "$T/fw/GPU/GPUZAP.MBN"
    (cd "$T/fw" && tar rf ../unodos-esp.tar GPU && sha256sum GPU/* | sed 's|  *\**|  ./|') >> "$T/unodos-esp.sha256"
fi
cp "$(dirname "$0")/stick-copy.ps1" "$T/unodos-stick-copy.ps1"
scp -q "$T"/unodos-* "$BOARD:"
ssh "$BOARD" "powershell -NoProfile -ExecutionPolicy Bypass -File unodos-stick-copy.ps1"
