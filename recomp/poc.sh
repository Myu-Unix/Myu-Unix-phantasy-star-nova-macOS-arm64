#!/bin/sh
# 1. Lift the PoC functions, compile them for the host, run them and diff against the Unicorn oracle.
# 3. Atomic stress test (below). 2. Instruction fuzzer: every instruction shape in the game (VFP/NEON, then core integer; control flow
#    and exclusives excepted), lifted alone and run on random and adversarial states, against Unicorn.
# usage: recomp/poc.sh [python]   (python must have capstone + unicorn; default: venv/bin/python)
set -e
cd "$(dirname "$0")/.."
PY=${1:-venv/bin/python}
ELF=out/patch.elf; JS=out/patch.elf.json; B=build/poc
mkdir -p $B build/fuzz
$PY -I recomp/lift.py $ELF $JS --out $B --tests recomp/tests/poc.json
clang -O2 -std=c11 -ffp-contract=off -Wall -Wno-unused-label -Wno-unused-variable -Wno-nullability-completeness \
      -Irecomp/runtime -o $B/test $B/lifted.c $B/test_main.c recomp/runtime/runtime.c
$B/test $ELF > $B/lifted.txt
$PY -I recomp/tests/oracle.py $ELF recomp/tests/poc.json > $B/oracle.txt
if diff $B/oracle.txt $B/lifted.txt > $B/diff.txt; then
    echo "PASS: $(wc -l < $B/lifted.txt | tr -d ' ') steps identical (registers, flags, VFP regs, data+stack hashes)"
else
    echo "FAIL: see $B/diff.txt"; exit 1
fi
[ -f out/vscan.json ] || $PY -I tools/vscan.py $ELF $JS out/vscan.json
[ -f out/vscan_core.json ] || $PY -I tools/vscan.py $ELF $JS out/vscan_core.json --all
for k in vfp_neon:out/vscan.json core:out/vscan_core.json; do
    name=${k%%:*}; shapes=${k#*:}
    if $PY -I recomp/tests/fuzz_insn.py $ELF $JS $shapes build/fuzz/$name > build/fuzz/$name.txt 2>&1; then
        echo "PASS: instruction fuzzer ($name): $(grep snippets build/fuzz/$name.txt)"
    else
        echo "FAIL: instruction fuzzer ($name), see build/fuzz/$name.txt"; grep -v '^unicorn error' build/fuzz/$name.txt | head -20; exit 1
    fi
done
# 3. Exclusives under contention: the game's lifted atomic increment from 8 host threads.
$PY -I recomp/lift.py $ELF $JS --out build/atomic 0x81291434 > /dev/null
clang -O2 -std=c11 -ffp-contract=off -w -Irecomp/runtime -o build/atomic/stress build/atomic/lifted.c recomp/tests/atomic_stress.c -pthread
build/atomic/stress || exit 1

# 4. host fibers (SceFiber HLE): run/switch/return-to-thread, cross-thread resume
echo "== host fibers"
recomp/tests/fiber_test.sh

# 5. guest setjmp/longjmp as host non-local jumps (runtime/sjlj.c, lift.py SETJMP/LONGJMP)
mkdir -p build/sjlj
clang -O1 -std=c11 -w -I/opt/homebrew/include -Irecomp/runtime -o build/sjlj/test recomp/tests/sjlj_test.c recomp/runtime/sjlj.c
build/sjlj/test | tail -1 | grep -q PASS && echo "PASS: setjmp/longjmp (sjlj)" || { echo "FAIL: setjmp/longjmp"; exit 1; }
