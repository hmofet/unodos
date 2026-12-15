#!/bin/sh
# Build the firmware probe and try it under AAVMF. Run on the Linux build box.
set -e
cd "$(dirname "$0")"
LM="$(ls -d /opt/llvm-mingw-*/bin | tail -1)"
CC="$LM/aarch64-w64-mingw32-clang"
"$CC" -O2 -Wall -ffreestanding -fno-stack-protector -fno-stack-check -fno-builtin -mstrict-align \
    -fshort-wchar -nostdlib -Wl,--subsystem,efi_application -e efi_main -Wl,--dynamicbase -o BOOTAA64.EFI probe.c
file BOOTAA64.EFI
rm -rf esp; mkdir -p esp/EFI/BOOT; cp BOOTAA64.EFI esp/EFI/BOOT/
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
timeout "${T:-70}" qemu-system-aarch64 -M virt -cpu cortex-a76 -m 2G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd \
    -drive if=pflash,format=raw,file=vars.fd \
    -drive file=fat:rw:esp,format=raw,if=none,id=d -device virtio-blk-pci,drive=d \
    -netdev user,id=n -device virtio-net-pci,netdev=n -device qemu-xhci -device usb-kbd -device ramfb \
    -display none -no-reboot -serial file:ser.txt || true
cat esp/PROBE.TXT | head -100
