# Decompilation process log

This file covers how the boot path of `NovaMRom` (v1.05 `eboot.bin`) was decompiled, so the steps can be repeated and extended. The results are in `analysis/entrypoint.c` (hand-lifted C) and `analysis/names.json` (the label database). The summary lives in `RESEARCH.md` §10.

## Tooling (all in `tools/`, Python plus Capstone; no Ghidra needed)

| Script | Purpose |
|---|---|
| `self_info.py <eboot> <out.elf>` | Unpacks the SELF into an ELF and writes `<out.elf>.json` with module info and the import/export tables (NID → stub address). |
| `resolve_nids.py` | Adds names to NIDs from a vitasdk/vita-headers checkout. To let `disasm.py` label stubs, add the names into the JSON as a `"names": {nid: name}` map. |
| `disasm.py <elf> <json> <addr…> [--names analysis/names.json]` | Annotated disassembly of the whole function containing each address. Function bounds and ARM/Thumb mode come from `.ARM.exidx`. It folds `movw`/`movt` pairs and PC-relative literal loads into constants, and labels import stubs, strings and known globals. |
| `index.py <elf> <json> <out.json>` | Indexes the whole image in about 6 s: callees and `movw`/`movt` constants for each of the 40,180 functions. |
| `xref.py <index> callers <addr>` / `refs <value>` / `refs-range <lo> <hi>` | Cross-references over the index. |
| `callchain.py <index> <names.json> <depth> <addr…>` | Reverse call trees (callers of callers). Chains end at functions reached only through vtables or function pointers. |
| `vtables.py <elf> <json> <out.json> [<fn>…]` | Finds address-taken functions and candidate vtables, and reports which table and slot references a given function. Bridges the gaps left by `callchain.py`. |
| `deep.py <elf> <json> <index> <depth> <addr…>` | Lists the imports and strings reachable within `depth` call levels, for identifying a function quickly. |

Setup:

```sh
python3 -m venv venv
venv/bin/pip install capstone pyelftools pyyaml
venv/bin/python -I tools/self_info.py rom/patch/PCSG00351/eboot.bin out/patch.elf
# add the "names" map (see resolve_nids.py), then:
venv/bin/python -I tools/index.py out/patch.elf out/patch.elf.json out/patch.index.json
venv/bin/python -I tools/disasm.py out/patch.elf out/patch.elf.json 0x81a074ae --names analysis/names.json
```

## Method

1. **Find the entry.** `sce_module_info` (from `e_entry`) gives `module_start` = 0x819B78A0. The module's export table gives the same address with the Thumb bit set (0x819B78A1, NID 0x935CD196). It also exports `sceProcessParam` (0x82472DC4: magic `PSP2`, SDK 0x03150021, pointers to main-thread priority, stack size and `sceLibcParam`).
2. **Read the crt0 start routine.** `module_start` tail-calls the SNC crt0 at 0x819B770C. It splits argv, runs `.preinit_array` (empty) and `.init_array` (1,460 constructors, 0x82494178–0x82495848), then calls `main` (0x81A074AE) and `exit`. This is standard SNC crt0, so the symbols `__dso_handle`, `__init_array_*` and the rest can be named with confidence.
3. **Follow globals with `xref refs`.** `main` dereferences 0x82473C78 without ever writing it. `xref refs 0x82473c78` finds the writer: the `Application` constructor (0x81A06B2A). Its caller chain ends at an `.init_array` entry, `_GLOBAL__sub_I_*` at 0x81AEE0D2, which builds the object in BSS and registers it with `TSingleton` (shown by an assert path string).
4. **Recover classes from vtables.** Constructors store `vtable + 8` (Itanium ABI layout: offset-to-top and a typeinfo slot first). The typeinfo slot is **0**, so the game was built with **no RTTI**. Class names have to come from assert strings and source paths. Comparing base and derived vtables shows which slots the game overrides. The base has many slots pointing at the single shared `bx lr` at 0x81B1DD98, which is identical-code folding of empty virtuals.
5. **Characterise callees quickly.** For each unknown callee, collect the imports and strings reachable within N call levels (`tools/deep.py`). Strings such as `Aska_GxmMain`, `%s/disc1/f00001.bin` and `AHSLDiskCacheVita` name most subsystems immediately.
6. **Write C by hand** in `analysis/entrypoint.c`, marking each claim as [sure] (read from code) or [guess] (interpretation). Record every new name in `analysis/names.json` so later disassembly picks it up.

7. **Work bottom-up from imports** when top-down reaches a virtual call. List the callers of a characteristic import (`sceGxmDisplayQueueAddEntry`, `sceCtrlPeekBufferPositive`, `sceFiberSwitch`, `sceKernelCreateThread`, …). Each turned out to have exactly one wrapper. Walk up with `callchain.py`; where it stops at a vtable target, use `vtables.py` to find the table and slot. Then match the slot against the indirect call you started from. This is how `g_TaskSystem->_d0->vtbl[+0x44]` was identified as `TaskSystem_Tick`.
8. **Re-check field semantics against the disassembly** before writing C. The first draft of `Gxm_DisplayQueueCallback` misread the "same framebuffer" test, which actually compares width and height.

## Pitfalls seen

- **Capstone signed immediates.** Branch targets above 0x80000000 come back negative and have to be masked with `& 0xFFFFFFFF`. This was fixed in `disasm.py`.
- **Literal pools inside functions.** A linear sweep decodes pool words after an unconditional branch as instructions; for example 0x81A061D8 in `Application_Initialize` shows up as `ldr r0,[r3,#0x68]`. A recompiler needs recursive-descent decoding, or must treat pool ranges (PC-relative `ldr` targets) as data.
- **Weak NULL symbols.** `movw rX,#0; movt rX,#0` sequences in crt0 are unresolved weak symbols (the preload-module list). They are not real addresses.
- **BSS objects** (e.g. 0x824C4390) lie past the segment-1 file size, so `disasm.py` doesn't label them as `&…`.
- The vita-headers NID database names one sceLibKernel import `ksceKernelDelayThread`, which looks like a db alias for `sceKernelDelayThread`.

