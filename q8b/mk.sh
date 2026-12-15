#!/bin/bash
# q8b/mk.sh - runs ON the Linux build box (build.sh stages the tree and calls it).
# Builds build/BOOTAA64.EFI, the .UNO modules and the ESP tree build/esp/.
#
# This is pc64/build.sh's unoui shell for AArch64. The kernel file list is READ
# from pc64/build.sh, so a file added there is in the next Q8B build too; the
# only list kept here is what this machine leaves out, and why.
set -e
cd "$(dirname "$0")/../pc64"
LMBIN="${LMBIN:-$(ls -d /opt/llvm-mingw-*/bin | tail -1)}"
CC="$LMBIN/aarch64-w64-mingw32-clang"
NM="$LMBIN/llvm-nm"
JOBS="${JOBS:-16}"
B=../q8b/build
mkdir -p $B/o $B/apps build
rm -f $B/o/*.o

# ---- generated headers (same generators as pc64/build.sh) --------------------
python3 mkfont_c.py >/dev/null
python3 tools/mkworldmap.py >/dev/null 2>&1 || [ -f build/world_map.h ]
[ -f build/font_data.h ] || { echo "FAIL: build/font_data.h was not generated"; exit 1; }

# ---- flags --------------------------------------------------------------------
BASE="-O2 -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -nostdinc \
 -fno-builtin -fsigned-char -mstrict-align"
# clang makes errors of two things mingw-gcc only warns about; see the note in
# cosmo64/build.sh for both
LAX="-Wno-error=implicit-function-declaration -Wno-error=incompatible-function-pointer-types"
# UNO_NO_DETACH ......... stay attached: the firmware's drivers are the drivers
# UNO_FW_BOOT_DISK_ONLY . never see the other systems' disks
# UNO_PRESENT_BLT ....... never store to the framebuffer directly
# UNO_PORT_PRESENT ...... but the GPU may (gpu.c); without it, Blt
# UNO_KEEP_FW_WATCHDOG .. a hang resets the board (seconds)
# UNO_URC_CFG ........... the remote PIN comes from \URC.CFG, production rules
PORT="-DUNO_NO_DETACH -DUNO_FW_BOOT_DISK_ONLY -DUNO_PRESENT_BLT -DUNO_PORT_POLL \
 -DUNO_KEEP_FW_WATCHDOG=240 -DUNO_URC_CFG -DUNO_ATTACHED_HEAP -DUNO_NET_BRINGUP_EXTERNAL -DUNO_DHCP_CLIENT_ID \
 -DTLS_ENT_PLATFORM -DUNO_MODLOAD_LOG -DUNO_U3D_BACKEND=u3d_backend_adreno \
 -DUNO_PORT_PRESENT=q8b_gpu_present -DUNO_PORT_HAS_3D=q8b_gpu_up \
 -DUNO_SND_BACKEND_PORT=\"HDMI\""
UCF="$BASE $LAX $PORT -Iinclude -I. -I../uno3d -Ibearssl/inc -DUNO_COLOR=1 -DUNO_PC64 \
 -Dmain=uno_main -DUNO_UUI -DUNO_BG_CACHE -DUNO_EXFAT -I../unoui -I../unosound -I../unomedia \
 -I../unoacpi -I../unoacpi/uacpi/include -I../unorx -Iunocode ${UNO_EXTRA:-}"

# ---- the job list: "<object> <flags-set> <source>" ------------------------------
: > $B/jobs
job() { echo "$1|$2|$3" >> $B/jobs; }

# Left out, all of it hardware this board does not have or must not touch:
#   AC97 sound (adsp.c instead), IDE, MTRRs, the 8042/CMOS/TSC file, port-I/O PCI (pci_fw.c instead)
#   the hypervisor (VMX/SVM), uACPI's host half, the legacy BIOS entry
#   installer: it would offer to erase the Windows and Linux disk
#   unoauto_compat/_serial: urc.c stands in
OUT=" ac97 acpi_host bios_entry hv_phases hv_svm hv_vmx ide pc64_mtrr pc64_native pc64_pci \
 unoauto_serial unoauto_compat unovirt installer "
LIST=$(sed -n 's/^    for f in \(pc64_fetch .* ntfs\); do$/\1/p' build.sh)
[ -n "$LIST" ] || { echo "FAIL: the kernel file list in pc64/build.sh moved"; exit 1; }
for f in $LIST exfat; do case "$OUT" in *" $f "*) ;; *) job $f U $f.c;; esac; done
for f in native net_snp urc entropy stubs adsp pci_fw gpu u3d_adreno; do job q_$f U ../q8b/$f.c; done
job cpu S ../q8b/cpu.s
job unosound_seq U ../unosound/unosound_seq.c
job uno_task U ../unosched/uno_task.c
job uc_rx V unocode/uc_rx.c
job uno_rx U ../unorx/uno_rx.c
for f in ujs_core ujs_math ujs_lex ujs_comp ujs_vm ujs_lib ujs_promise ujs_api; do job $f U ../unojs/$f.c; done
for f in uw_dom uw_html uw_css uw_style uw_layout; do job $f U ../unoweb/$f.c; done
for u in unomedia um_audio um_wav um_midi um_mp3 um_aac um_inflate; do job uml_$u U ../unomedia/$u.c; done
for u in um_image um_stub um_png um_jpg um_gif um_bmp um_tga um_pnm um_qoi um_ico um_webp um_vp8; do
    job umi_$u U ../unomedia/$u.c; done
for u in uno3d uno3d_soft uno3d_game; do job u3_$u U ../uno3d/$u.c; done
for u in unoui unoui_input unoui_anim unoui_wmanim; do job ui_$u U ../unoui/$u.c; done
for t in $(find ../unoui/themes -name '*.c' | sort); do job th_$(basename $t .c) U $t; done
for f in quickjs libregexp libunicode dtoa qjs_port; do job qjs_$f Q quickjs/$f.c; done
job qjsweb Q qjsweb.c
for f in $(find ../csslib/css/src ../csslib/parserutils/src -name '*.c' | sort); do
    case $f in *css/src*) k=C;; *) k=P;; esac
    job "$(echo ${f#../} | tr / _ | sed 's/\.c$//')" $k $f; done
job css_wapcaplet C ../csslib/wapcaplet/src/libwapcaplet.c
for f in css_port uw_select uw_cascade; do job css_$f C ../csslib/$f.c; done
SKIP=" ghash_pclmul sysrng aes_x86ni aes_x86ni_cbcdec aes_x86ni_cbcenc aes_x86ni_ctr aes_x86ni_ctrcbc chacha20_sse2 "
for c in $(find bearssl/src -name '*.c' | sort); do
    b=$(basename $c .c); case "$SKIP" in *" $b "*) ;; *) job bs_$b B $c;; esac; done

export CC B
export F_U="$UCF" F_V="$UCF -w" F_S=""
export F_Q="$BASE $LAX -w -Iquickjs/compat -Iinclude -Iquickjs -I. -I../unojs -D__DJGPP -U_WIN32 \
 -U_WIN64 -U__MINGW32__ -U__MINGW64__ -Dalloca=__builtin_alloca -DJS_NAN_BOXING=0 -DUNO_COLOR=1 -DUNO_PC64"
CSS="$BASE $LAX -w -I../csslib/compat -Iinclude -I../csslib/css/include -I../csslib/parserutils/include \
 -I../csslib/wapcaplet/include -DWITHOUT_ICONV_FILTER -D_ALIGNED= -DNDEBUG"
export F_C="$CSS -I../csslib/css/src" F_P="$CSS -I../csslib/parserutils/src"
export F_B="$BASE -w -DUNO_PC64 -Iinclude -Ibearssl/inc -Ibearssl/src"
one() { IFS='|' read -r o k s <<< "$1"; f="F_$k"; $CC ${!f} -c -o "$B/o/$o.o" "$s" 2> "$B/o/$o.err" \
        || { echo "FAIL: $s" >&2; grep -m8 'error' "$B/o/$o.err" >&2; exit 255; }; }
export -f one
echo "[q8b] compiling $(wc -l < $B/jobs) files"
xargs -P "$JOBS" -d '\n' -I{} bash -c 'one "$1"' _ {} < $B/jobs
grep -h 'warning:' $B/o/q_*.err || true

RT=$($CC -rtlib=compiler-rt -print-libgcc-file-name)
$CC -nostdlib -Wl,--subsystem,efi_application -e q8b_entry -Wl,--dynamicbase -Wl,-Xlink=-errorlimit:0 \
    -o $B/BOOTAA64.EFI $B/o/*.o "$RT" 2> $B/link.err || {
    grep -o 'undefined symbol: .*' $B/link.err | sort -u; grep -v 'undefined\|referenced\|^$' $B/link.err | head; exit 1; }
if $NM $B/BOOTAA64.EFI 2>/dev/null | grep -q uno_app_main_; then
    echo "FAIL: app code in the kernel image"; exit 1; fi
ls -l $B/BOOTAA64.EFI

# ---- the .UNO modules: cosmo64's AArch64 recipe, unchanged -------------------------
if [ "${APPS:-1}" != 0 ]; then
    rm -rf $B/apps; mkdir -p $B/apps
    (cd ../cosmo64 && NOPROBES=1 OUT=../q8b/build/apps LMBIN="$LMBIN" APPCF="$(echo "$UCF" | sed 's/-I\([^ ]*\)/-I..\/pc64\/\1/g')" sh mkapps.sh)
fi

# ---- the two big modules cosmo64 has no room for: UnoCode and the Python runtime ----
# pc64/build.sh's recipes ([3c2], [3d]) with this compiler.
if [ "${APPS:-1}" != 0 ]; then
    O=$B/big; rm -rf $O; mkdir -p $O/py
    KX=$B/apps/kexports.txt
    MODF="$UCF -w -mno-stack-arg-probe -DUNO_APP_SYM=uno_app_main"
    bigmod() {          # <name> <flags> <obj>...: import check, thunks, link, flatten
        n=$1 fl=$2; shift 2
        $NM "$@" | awk '$1=="U"&&$2!=""&&$2!~/^__/{u[$2]=1} $1!="U"&&NF>=3{d[$3]=1}
            END{for(s in u) if(!(s in d)) print s}' | sort -u > $O/$n.syms
        comm -23 $O/$n.syms <(sort -u $KX) > $O/$n.bad
        [ -s $O/$n.bad ] && { echo "FAIL: $n imports what the kernel does not export:"; cat $O/$n.bad; exit 1; }
        python3 tools/mkuno.py thunks $O/$n.syms $O/${n}_thunks.s aarch64
        $CC -c -o $O/${n}_thunks.o $O/${n}_thunks.s
        $CC -shared -nostdlib -e uno_app_main -Wl,--exclude-all-symbols \
            -o $O/$n.dll "$@" $O/${n}_thunks.o "$RT"
        python3 tools/mkuno.py convert $O/$n.dll $B/apps/$(echo $n | tr a-z A-Z).UNO $fl
    }
    UCS="$(sed -n '/for s in uc_main/,/; do/p' build.sh | tr -d '\\' | sed 's/.*for s in//;s/; do.*//')"
    L=""
    for s in $UCS plat/uc_net_pc64 plat/uc_secret_pc64 plat/uc_proc_pc64; do
        o=$O/$(basename $s).o; L="$L $o"
        $CC $MODF -Iunocode -I../unojs -Ibearssl/inc -c -o $o unocode/$s.c
    done
    bigmod unocode 1 $L

    PYF="$MODF -DMICROPY_GCREGS_SETJMP=0 -Iupy -Iupy_port -I$O/py"
    PS="$(ls upy/py/*.c) upy/shared/runtime/gchelper_native.c upy_port/pc64_upy_port.c
        upy_port/mod_uno.c upy_port/mod_unoauto.c upy_port/mod_unoscript.c apps/pyrt.c"
    python3 upy_port/mkupy.py --top upy --port upy_port --build $O/py --cpp "$CC -E" --cflags "$PYF" -- $PS > $O/mkupy.log
    L=$O/pyregs.o; $CC -c -o $O/pyregs.o ../q8b/pyregs.s
    for s in $PS; do
        o=$O/py/$(echo $s | tr '/.' '__').o; L="$L $o"
        echo "$o|$s"
    done > $O/py.jobs
    L="$O/pyregs.o $(cut -d'|' -f1 $O/py.jobs | tr '\n' ' ')"
    export PYF
    xargs -P "$JOBS" -d '\n' -I{} bash -c 'IFS="|" read -r o s <<< "$1"; $CC $PYF -c -o "$o" "$s" || exit 255' _ {} < $O/py.jobs
    bigmod pyrt 2 $L
fi

# ---- the ESP -------------------------------------------------------------------------
E=$B/esp
rm -rf $E; mkdir -p $E/EFI/BOOT $E/APPS $E/MEDIA $E/DOCS $E/PICTURES
cp $B/BOOTAA64.EFI $E/EFI/BOOT/
cp $B/apps/*.UNO $E/APPS/
cp media/* $E/MEDIA/
cp fonts/Sans.ttf $E/SANS.TTF; cp fonts/Mono.ttf $E/MONO.TTF
cp fonts/Ubuntu.ttf $E/UBUNTU.TTF; cp fonts/ChiKareGo2.ttf $E/CHICAGO.TTF
python3 ../tools/check_licenses.py
cp docs_esp/*.MD $E/DOCS/
mkdir -p $E/SDK; cp sdk/*.PY sdk/*.py sdk/*.pyi $E/SDK/ 2>/dev/null || true
for f in pictures/*; do case $f in *README*) ;; *) cp "$f" $E/PICTURES/;; esac; done
printf '# Hello from the disk\n\nUnoDOS on the Radxa Dragon Q8B. This file is on the **boot stick**.\n' > $E/HELLO.MD
printf '<h1>Disk HTML</h1><p>An <b>HTML</b> file loaded from the boot stick.</p>' > $E/PAGE.HTML
(cd $E && find . -type f | sort | xargs sha256sum) > $B/esp.sha256
du -sh $E; ls $E/APPS
