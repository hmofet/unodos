#!/bin/sh
# Concurrency stress pass (CONTRACT-ARCH Phase 7 / §10 / §15.2). Same workload as
# COOP, SMP+TSan (guarded), SMP+TSan+race. Checks: COOP==SMP==expected; guarded SMP
# is TSan-clean; the unguarded build is caught by TSan. (TSan needs ASLR off here:
# run under `setarch -R`.)
set -e
CC="${CC:-gcc}"; ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"; mkdir -p build
F="-std=c11 -Wall -Wextra -I unosched"
R="setarch -R"; command -v setarch >/dev/null 2>&1 || R=""
fail=0

$CC $F unosched/uno_sync.c unosched/unosched_test.c -o build/sched_coop
COOP_OUT=$(./build/sched_coop); echo "$COOP_OUT"
echo "$COOP_OUT" | grep -q "\[OK\]" || { echo "[FAIL] COOP result"; fail=1; }

$CC $F -DUNO_SMP -fsanitize=thread -O1 unosched/uno_sync.c unosched/unosched_test.c -lpthread -o build/sched_smp
SMP_OUT=$($R ./build/sched_smp 2>build/sched_smp.tsan); echo "$SMP_OUT"
echo "$SMP_OUT" | grep -q "\[OK\]" || { echo "[FAIL] SMP result"; fail=1; }
if grep -q "ThreadSanitizer" build/sched_smp.tsan; then echo "[FAIL] guarded SMP tripped TSan"; fail=1; else echo "[PASS] guarded SMP is TSan-clean"; fi

$CC $F -DUNO_SMP -DUNO_RACE -fsanitize=thread -O1 unosched/uno_sync.c unosched/unosched_test.c -lpthread -o build/sched_race
$R ./build/sched_race >/dev/null 2>build/sched_race.tsan || true
if grep -q "data race" build/sched_race.tsan; then echo "[PASS] DISCRIMINATION: TSan caught the unguarded race"; else echo "[FAIL] TSan did not catch the race"; fail=1; fi


# OFFLOAD job model (Phase 10): floor/accel equivalence under COOP and SMP.
$CC $F unosched/uno_sync.c unosched/uno_job_test.c -o build/job_coop
JC=$(./build/job_coop); echo "$JC" | grep -q "ALL PASS" || { echo "[FAIL] job COOP"; fail=1; }
$CC $F -DUNO_SMP unosched/uno_sync.c unosched/uno_job_test.c -lpthread -o build/job_smp
JS=$($R ./build/job_smp); echo "$JS" | grep -q "ALL PASS" || { echo "[FAIL] job SMP"; fail=1; }
echo "[$([ $fail -eq 0 ] && echo PASS || echo FAIL)] OFFLOAD job: accel==portable on COOP and SMP"

# Task tier (uno_task.c): COOP with real stacks. The part that cannot be argued
# correct is the context switch, and there is one per calling convention, so the
# SAME test is built for each one this machine can run:
#   native            whatever the host is (System V x86-64 on the build box)
#   mingw under wine  Microsoft x64 - the object code pc64 itself links
#   aarch64 under qemu-user
# A variant whose toolchain is missing is SKIPPED, loudly. A caller that must
# not lose one names it in UNO_TASK_REQUIRE (pc64's gate requires "mingw").
T="unosched/uno_task.c unosched/uno_sync.c unosched/uno_task_test.c"
task_variant() {      # label  runner-or-""  compiler and flags...
    _l="$1"; _r="$2"; shift 2
    if ! "$@" $T -lm -o "build/task_$_l" 2>"build/task_$_l.err"; then
        echo "[FAIL] task tier ($_l): did not build"; cat "build/task_$_l.err"; fail=1; return
    fi
    _o=$($_r "./build/task_$_l" 2>&1) || true
    if echo "$_o" | grep -q "\[OK\]"; then echo "[PASS] task tier ($_l): $(echo "$_o" | tail -1)"
    else echo "[FAIL] task tier ($_l)"; echo "$_o"; fail=1; fi
}
task_skip() {         # label  why
    case " ${UNO_TASK_REQUIRE:-} " in
        *" $1 "*) echo "[FAIL] task tier ($1): required here, but $2"; fail=1 ;;
        *)        echo "[SKIP] task tier ($1): $2" ;;
    esac
}
task_variant native-O2 "" $CC $F -O2
task_variant native-O0 "" $CC $F -O0
MINGW="${MINGW:-x86_64-w64-mingw32-gcc}"
if ! command -v "$MINGW" >/dev/null 2>&1; then task_skip mingw "$MINGW is not installed"
elif ! command -v wine >/dev/null 2>&1;   then task_skip mingw "wine is not installed"
else
    WINEDEBUG=-all; export WINEDEBUG
    task_variant mingw-O2.exe wine "$MINGW" $F -O2
    task_variant mingw-O0.exe wine "$MINGW" $F -O0
fi
A64="${A64:-aarch64-linux-gnu-gcc}"
A64RUN=""
for q in qemu-aarch64-static qemu-aarch64; do
    command -v $q >/dev/null 2>&1 && { A64RUN=$q; break; }
done
if [ "$(uname -m)" = aarch64 ]; then :      # native already covered it
elif ! command -v "$A64" >/dev/null 2>&1; then task_skip aarch64 "$A64 is not installed"
elif [ -z "$A64RUN" ];                    then task_skip aarch64 "qemu-aarch64 is not installed"
else
    task_variant aarch64-O2 "$A64RUN" "$A64" $F -O2 -static
    task_variant aarch64-O0 "$A64RUN" "$A64" $F -O0 -static
fi
# DISCRIMINATION: the same test with the lock taken out of the read-yield-write
# loop has to lose updates, every time, or the passing build proved nothing.
$CC $F -O2 -DUNO_RACE $T -lm -o build/task_race
if ./build/task_race 2>&1 | grep -q "LOST UPDATE"; then echo "[PASS] DISCRIMINATION: the unlocked build lost updates"
else echo "[FAIL] the unlocked build did not lose updates"; fail=1; fi

echo ""; [ $fail -eq 0 ] && echo "ALL PASS, COOP result == SMP result == expected; guarded clean; race caught; task tier clean" || echo "FAILURES"
exit $fail
