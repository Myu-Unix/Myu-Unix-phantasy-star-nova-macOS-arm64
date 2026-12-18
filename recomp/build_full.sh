#!/bin/sh
# Whole-program build: relocate + link modules, lift everything, compile, link build/full/nova.
#   recomp/build_full.sh            (first build ~5 min on 8 cores; later builds recompile changed chunks only)
#   build/full/nova [--trace]       run from the repository root (app0: = rom/patch over rom/app)
# Env at run time: NOVA_TRACE=1 HLE log, 2 + every import call, 3 + guest call chain per import;
#                  NOVA_HLE_STUB=1 makes unimplemented imports return 0 instead of stopping (default: stop).
set -e
cd "$(dirname "$0")/.."
PY=venv/bin/python
# Carve the ELFs out of the game's SELFs (once): the v1.05 eboot and the bundled libc/libfios2.
mkdir -p out
[ -f out/patch.elf ] || $PY -I tools/self_info.py rom/patch/PCSG00351/eboot.bin out/patch.elf > /dev/null
for m in libc libfios2; do
    [ -f out/modules/$m.elf ] && continue
    mkdir -p out/modules
    $PY -I tools/self_info.py rom/patch/PCSG00351/sce_module/$m.suprx out/modules/$m.elf > /dev/null
done
[ -f out/link/link.json ] || $PY -I recomp/link.py out/link NovaMRom=out/patch.elf@0x81000000 \
    SceLibc=out/modules/libc.elf@0xE0000000 SceFios2=out/modules/libfios2.elf@0xE0100000
$PY -I recomp/lift.py --link out/link/link.json --out build/full --jobs "$(sysctl -n hw.ncpu)"
make -f recomp/full.mk -j"$(sysctl -n hw.ncpu)"
