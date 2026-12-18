# Static recompiler: design and PoC status

**Goal:** turn every guest function of `NovaMRom` into **machine-generated C** that clang compiles for arm64 macOS. This doc covers the lifter (`recomp/lift.py`), the runtime (`recomp/runtime/`) and the differential test harness (`recomp/tests/`).

## Run it

```sh
python3 -m venv venv && venv/bin/pip install capstone pyelftools pyyaml unicorn
venv/bin/python -I tools/self_info.py rom/patch/PCSG00351/eboot.bin out/patch.elf   # + add "names" map (docs/DECOMPILATION.md)
recomp/poc.sh                     # lift → compile → run → diff against Unicorn; prints PASS/FAIL
venv/bin/python -I recomp/lift.py out/patch.elf out/patch.elf.json --stats          # whole-binary coverage (~3 min)
```

## Design

**Guest state.** All guest state lives in `Cpu` (`recomp/runtime/cpu.h`):
- `r[16]` and the NZCV flags, each stored as its own 0/1 field;
- `fpscr`;
- a 64×32-bit VFP/NEON bank, a union in which `s0..s31` alias `d0..d15`.

**Memory.** Guest memory is one 4 GiB host reservation (`g_mem`). Guest address `A` is `g_mem + A`, and loads and stores go through `memcpy` helpers, which compile to plain `ldr`/`str`. The ELF segments are copied to their link addresses (0x81000000 and 0x8246C000), so **no relocation pass is needed** as long as the image stays at its link base.

**One C function per guest function:** `void f_<addr>(Cpu *c)`.
- Function bounds and ARM/Thumb mode come from `.ARM.exidx`.
- Decoding is linear within the function, which keeps Thumb IT-block state, combined with recursive descent. Only reachable instructions are lifted, so literal pools stay data; the decoder resyncs after them.
- Branches inside a function become `goto L_<addr>`.
- `tbb`/`tbh` become a `switch`. The table length is bounded by the lowest target.
- An instruction in an IT block (or a conditional ARM instruction) becomes `if (cond) { … }`.

**Calls and returns.**
- `bl`/`blx #imm` sets `c->r[14]`, then:
  - calls `f_<target>(c)` directly if the target is lifted;
  - calls `rt_hle(c, nid, name)` for import stubs;
  - calls `rt_call(c, target)` otherwise (binary search in the generated `g_fn_table`).
- `blx rN`, `bx rN` and tail branches out of the function go through the same paths.
- `bx lr`, `pop {…, pc}`, `ldr pc, [sp], #4` and `mov pc, lr` all become `return;`. The guest stack (`sp` = `c->r[13]`) lives in guest memory, so the return address is still pushed and popped there; the host stack only carries the C call chain.

**PC-relative literals.** Literals below the end of segment 0 (read-only) are folded into constants at lift time. `adr` is folded too.

**Flags.** Flags are computed only by instructions that set them:
- `ADDS(c, a, b, carry_in)` covers add, adc, sub, sbc, rsb, rsc, cmp and cmn (subtraction is `a + ~b + 1`).
- Logical ops set N and Z, and take C from the shifter carry-out (`LSL_C` and similar).
- Carry for a modified immediate: C is bit 31 when the constant needed a rotation (approximation: >0xFF and not a Thumb replicated pattern).

**VFP (scalar).** Scalar VFP maps to host `float`/`double`:
- `vmla`/`vmls` are **unfused**, so code **must be compiled with `-ffp-contract=off`**. The test suite detects FMA contraction: with `-ffp-contract=fast`, the quaternion test differs in one bit (`s1` = 0xB4000000 instead of 0).
- Arithmetic is emitted in ARM pseudocode order through helpers (`FADDS`, `FMULD`, … in `cpu.h`): `vmls` = `d + (-(a*b))`, `vnmla` = `(-d) + (-(a*b))`, `vnmls` = `(-d) + a*b`. The fast path is plain IEEE arithmetic. A NaN result takes a slow path that applies ARM's FPProcessNaNs from the operand bits (first sNaN, else first qNaN, in operand order, else the default NaN). Without this, clang's legal rewrites (`-d + p` → `p - d`, commuted multiplies) change the sign or payload of NaN results.
- `vcmp` sets the FPSCR NZCV bits, and `vmrs APSR_nzcv, fpscr` copies them to the flags.
- Float→int conversion saturates and maps NaN to 0, as ARM does.
- Assumed mode: FPSCR.FZ = 0, DN = 0, round to nearest (see "FPSCR modes" below).

**NEON (Advanced SIMD).** NEON is lifted to arm64 NEON intrinsics (`recomp/runtime/neon.h`).
- One value type, `V` = `uint8x16_t`. A D-register operand is loaded into the low half and only the low half is written back, so every lane-wise op is written once for the D and the Q form. Register file: `d<n>` = `c->f.du[n]`, `q<n>` = `d<2n>:d<2n+1>`.
- **Classification** (`is_neon` in `lift.py`): Q registers, scalars `d[x]`, NEON-only mnemonics, and **D-register data processing whose type is not f64** are NEON. `vadd.f32 d0, d1, d2` is a 2-lane vector op, not a double add. Before this fix the VFP path silently lifted about 2,600 such instructions (`vmul.f32 d,d,d` ×1,091, `vmla.f32 d,d,d` ×1,054, `vadd.f32 d,d,d` ×438, `vmov.f32 d,#imm`, …) as `double` arithmetic. They were counted as "emitted" in the old 99.80 % figure.
- **ARMv7 NEON floating point always uses the "standard FPSCR"**, whatever FPSCR says: flush-to-zero on inputs and outputs, default NaN, round to nearest. arm64 with FPCR = 0 does neither, so every float op flushes denormal inputs (`NFI`), computes, then fixes its output (`NFO`):
  - denormal results become ±0;
  - NaN results become `0x7FC00000`.
  - Output flushing is decided **before rounding**: a result that is tiny but rounds up to ±FLT_MIN must still become ±0. `NFO_EDGE` detects the ±FLT_MIN results of add/sub/mul and recomputes those lanes in double, which is exact in that range. This is a rare scalar slow path.
- `vmla`/`vmls` (NEON) are two separately rounded and flushed operations. `vrecps`/`vrsqrts` are **unfused** on ARMv7 (ARMv8 `frecps`/`frsqrts` are fused), so they are built from mul and sub with the `inf × 0` special case. `vrecpe`/`vrsqrte` use the host estimate instructions on flushed inputs: same 8-bit tables, confirmed by the fuzzer.
- `vneg`/`vabs` are sign-bit operations (no flush). f32↔f16 (`vcvt.f16.f32`) flushes the f32 input, keeps half denormals and produces the destination's default NaN.
- Modified immediates (`vmov`/`vmvn`/`vorr`/`vbic #imm`) are decoded from the raw encoding (AdvSIMDExpandImm), because Capstone prints `vmov.i64 d25, #0xffffffff` ambiguously.
- Element and structure transfers (`vld1`/`vst1` multiple, all-lanes `{d[]}`, single lane `{d[x]}`, `vld2`/`vst2`, writeback `!` and post-increment by register) go through helpers (`N_LD1`, `N_LD1DUP`, `N_LD2`, …). Lane syntax is parsed from `op_str`, because Capstone does not expose it.
- Not modelled: the cumulative FPSCR exception flags (IOC, DZC, OFC, UFC, IXC, IDC) and the saturation flag QC (`vqmovn`). The game never reads FPSCR except through `vmrs APSR_nzcv`.

## PoC result (2026-12-15)

Two checks run on every lifter change. `recomp/poc.sh` runs both, takes about 20 s and prints three PASS lines.

### 1. Function-level differential test (Unicorn oracle vs lifted C, compiled with `clang -O2`)

| Test | Result |
|---|---|
| `Rng_SubtractiveSeed` 0x81A20D02 ×2 seeds (literal pool inside function, smull) | identical |
| `MT_InitByArray` 0x81A210F4 (MT19937 init_by_array) | identical |
| `MT_GenrandInt32` 0x81A21204 ×3000 calls (twist loops, conditional flags) | identical |
| `Quat_RotateVector` 0x81A240D6 ×2 (VFP vmul/vmla/vsub, denormal input) | identical |
| `Mat33_Inverse` 0x81A01A38 ×3: regular, singular (returns 0), denormal entries (NEON D-form f32, `vrecpe`/`vrecps` Newton, `vbsl`, compares, `vld1 {d[]}`, lane stores) | identical |
| `Mat44_Mul` 0x81ABBC7C (`vld1.8` lists, by-scalar `vmul`/`vmla` q,q,d[x], `vpadd`) | identical |
| vec4 reciprocal/clamp 0x820A1224 (`q0` register argument, `vrecpe` of 0/−0/denormal, `vmin`/`vmax`, `vbif`, `vrev64`, `vmov.i64`) | identical |
| **ARM-mode** NEON quantize 0x82020E88 (`vcvt` f32↔u32, rodata constants) | identical |

For each step the harness compares:
- r0–r13 and NZCV;
- s0–s31 and d16–d31;
- an FNV hash of the whole data and BSS segment (0xBC3A0 bytes);
- an FNV hash of a 64 KiB stack and test-data window;
- for repeated steps, a hash of every return value.

Two negative controls confirm the harness catches errors: one mutated constant, and FMA contraction. Steps can set `sregs` and `"mode": "arm"`.

### 2. Instruction-level differential fuzzer (`recomp/tests/fuzz_insn.py`)

`tools/vscan.py` catalogues every instruction *shape* in reachable code: mnemonic, operand kinds, lanes, writeback and shift kind, with example addresses. There are 191 VFP/NEON shapes (`out/vscan.json`) and 407 core shapes per ARM/Thumb mode (`out/vscan_core.json`, `--all`).

How the fuzzer works:
1. For up to 4 real example instructions per shape, it copies the game's own encoding into a one-instruction snippet.
2. It lifts the snippet and runs it on 40 states, both as C and in Unicorn (exactly one instruction).
3. It compares r0–r14, NZCV, FPSCR (without the cumulative flags), d0–d31 and a CRC of an 8 KiB data area.

The states:
- Memory base registers point into the data area.
- The first 8 states draw float lanes from small adversarial pools: denormals, NaN payloads, sNaN, ±inf, ±FLT_MIN, `1−2⁻²⁴` (whose product with FLT_MIN is the pre-rounding flush edge), large integers.
- The rest are mixed random.

Control flow (covered by the function-level test) and exclusives (a lone `strex` has no monitor) are skipped.

| Suite | Snippets | Runs | Result |
|---|---|---|---|
| VFP + NEON | 710 | 28,400 (71,000 at `--trials 100`) | all identical |
| Core integer, ARM + Thumb | 1,210 | 48,400 | all identical |

Negative controls (`FUZZ_CFLAGS=-DNEON_TEST_NO_EDGE` / `NO_FTZ` / `NO_DN`) produce 39, 568 and 2,458 mismatching runs. So the pre-rounding flush edge, flush-to-zero and default NaN are each really exercised.

**Bugs found and fixed by the fuzzer.** All were silent wrong-code bugs, not crashes:
- The NEON D-form f32 ops lifted as double (above).
- Scalar `vmls`, `vnmla`, `vnmls` and `vnmul` returned the wrong NaN sign or payload (above).
- ARM-mode shift aliases: `lsl rd, rm, #imm`, also `lsr`/`asr`/`ror`, conditional and `s` forms. Capstone reports these as `mov` with the shift attached to the register operand, and the lifter used that register's *value* as the shift amount. These are used in the ARM-mode library code.
- `adc.w`/`sbc.w` (Thumb-2, S=0) updated the flags: Capstone's `update_flags` is wrong for them, so the S bit is now taken from the printed mnemonic.
- ARM post-indexed `strh rt, [rn], #imm` lost its writeback: Capstone reports `writeback` instead of `post_index`. Any offset operand after the memory operand now means post-indexed.
- `tbb`/`tbh` bound heuristic: it read one entry too many when the table ends in an alignment byte (`00` → target = the table itself), and lifted table bytes as code (0x81436552 `bxns r0`). An entry must now target at or beyond the end of the entries read so far.

**Whole-binary lift (`--stats`, `build/coverage.txt`):**
- All 40,180 functions decode; 6.58 M reachable instructions.
- **Only 10 instructions in 4 functions remain unhandled.** None of them is real code:
  - 8× `svc`/`mcrr` are Thumb bytes decoded as ARM inside exidx "ARM" ranges (0x822DB738, 0x822AB908, 0x81FFF61C);
  - one `udf #0x2c` (0x81619DF4) is a deliberate trap.
- Before NEON support, 355 functions (0.9 %) had unhandled instructions.
- A random sample of 3,000 functions gives 49 MB of C, which compiles with **0 errors and 0 warnings** (`clang -O1`, 52 s). Extrapolated, the full image is about 650 MB of C, which will need to be split into chunks and compiled in parallel.

"Emitted" still does not mean "verified". Verification means the function-level tests plus every instruction *shape* fuzzed. Shape coverage is per example encoding (up to 4 per shape), not per register combination.

## Whole-program build and native boot (2026-12-16)

```sh
recomp/build_full.sh              # link.py (if needed) → lift.py --link → make -f recomp/full.mk
build/full/nova --trace           # from the repo root; NOVA_TRACE=2/3, NOVA_HLE_STUB=1 (see the script header)
```

**Pipeline.**
1. `recomp/link.py` relocates the eboot and the bundled `libc.suprx` and `libfios2.suprx` (SceLibc at 0xE0000000, SceFios2 at 0xE0100000) and resolves imports. An import of a bundled module becomes LLE (a direct call into its lifted code); anything else becomes HLE (`hle_<nid>`). It patches variable imports and writes the patched ELFs plus `link.json`.
2. `lift.py --link` lifts all three modules: 41,832 exidx functions and 75 extra entries in 106 chunks of C (about 480 MB).
   - It also writes `thunks.c`: one thunk per import stub (an import's address can be taken), weak `hle_<nid>` fallbacks and the dispatch table.
   - It also writes `boot.c`: the modules, segments, `module_start` entries, TLS templates and the process param.
3. `recomp/full.mk` compiles the chunks (`-O1`, about 4 min on 8 cores from scratch) and the runtime (`recomp/runtime/*.c`) and links one 125 MB executable.

**Extra entries.** `.ARM.exidx` lists no linker veneers (`movw ip; movt ip; bx ip`; 0x81B1DB34 holds a block of them) and no mid-function entries. Before this fix, 21,949 direct call sites went to 73 such targets through the `rt_call` fallback, which fails. Now each lifted function reports direct call or tail-call targets that start no known function. Each such target becomes its own C function covering `[target, end of the enclosing function)`, and the enclosing function stays whole. The lift repeats until no new target appears (3 rounds, 75 entries). The list is kept in `build/full/extra_entries.json`, and those functions go in trailing chunks (`chunk_9xx.c`) so the normal chunks keep their contents.

**Import calls in link mode** always go through the stub thunk. The thunk checks `g_trace` once: level 2 logs every import call with r0–r3 and lr, and level 3 adds the guest call chain, taken from the host backtrace because lifted functions are named `f_<addr>`. `rt_fatal` always prints that chain.

**Runtime** (`recomp/runtime/`):
- `boot.c`: logging, the kernel-object table (UIDs from 0x40010001), the guest memory-block allocator (0x83000000–0xDFF00000) and module loading. Boot runs each dependency's `module_start` **on its own guest thread** and joins it, like the Vita loader; libc ends `module_start` with `sceKernelExitThread(0)` and never returns. The main module's `module_start` (`crt0_start`) then runs on the main thread, with priority and stack size taken from the process param (+0x14/+0x18).
- `hle_kernel.c`: threads on pthreads (64 MiB host stack each, guest stack from the memory-block allocator, 4 KiB TLS block in TPIDRURO for `sceKernelGetTLSAddr`); semaphores, event flags (including clear-pattern and cancel), LwMutex/LwCond with recursion and timeouts; memory blocks; `sceKernelGetModuleInfoByAddr`; time, RTC and libc time.
  - **`sceKernelGetModuleInfoByAddr` is required.** `crt0_start` registers the eboot's TLS (16 bytes, template at 0x8246BF80) through libc's `_sceLdTlsRegisterModuleInfo`, which reads `tlsInit`/`tlsInitSize`/`tlsAreaSize` from it. If it fails, libc calls `abort()`.
- `hle_io.c`: `sceIo*` over a small VFS (`app0:` is read-only, `rom/patch/PCSG00351` layered over `rom/app/PCSG00351`; other devices map to `out/vfs/<dev>/`), `sceClibPrintf`/`Snprintf` (a guest-varargs formatter), `sceDbgAssertionHandler`, the FIOS overlay service (no overlays, so a path resolves to itself) and AppMgr.
- `hle_fiber.c`: SceFiber on host fibers (see limitation 4).

**Result.** With 127 imports implemented, `crt0_start` runs:
- libc's TLS registration and the 1,460 static constructors;
- `main` → `Application_Initialize`: it allocates the 192 MiB `ASKA_HEAP`, the GXM blocks (`Aska_CDRAM` 96 MiB, `Aska_GxmMain` 26 MiB, `ringBuffer`, `patcherHost`, …) and `nova phycont` (7 MiB), and creates 24 threads (20 Framework `Aska` threads and 4 CRI FS/Server threads);
- reads of `app0:disc1/f00001.bin`, `f00002.bin` and `NOVA_FileList_Vita_patch.cpk`.

It reaches the frame loop: `main` → `NovaApplication_Run` (0x81AEE048) → `TaskSystem_Tick` (0x81A23014). With `NOVA_HLE_STUB=1`, the remaining imports (GXM, NGS, Ctrl, Touch, SystemGesture, ScreenShot, AppUtil, Display; 33 distinct NIDs so far) return 0. In that mode the process stays up, and Framework threads poll pad and touch every ~12 ms. The tick then blocks in 0x81A24408: it posts a request with an `Event` through 0x81ACDA22 and waits for it. The serving side is render/display code, so the next step is real **SceGxm/SceDisplay HLE**, not more kernel work.

### Graphics (2026-12-16)

The display, GXM and presenter layers are described in RESEARCH.md §16. Run with a window: `NOVA_HLE_STUB=1 build/full/nova`. Use `NOVA_HEADLESS=1` for no window, `NOVA_FBDUMP=600` to dump a frame and `NOVA_DUMP_GXP=1` to dump shaders. The GXM backend hooks (`gxm_backend_begin_scene/draw/end_scene` in `gxm.h`) are implemented by the Vulkan backend `recomp/runtime/gxm_vk.cpp`, which translates the programs with the vendored Vita3K translator (RESEARCH.md §16, "Vulkan backend").

### System libraries (2026-12-16)

SceNgs, SceAudio (SDL3, ATRAC9 via vendored LibAtrac9), SceNet/SceNetCtl and the merged `app0:` listing that unblocked CPK loading are described in RESEARCH.md §17. The game reaches its title screen with music. Debug aid: setting `NOVA_PROBE=0x8178d280,...` while running `lift.py --link` makes those guest functions log their entries (arguments and string arguments, `runtime/debug.c`). It changes the generated C, so relift without it afterwards. `recomp/tests/net_test.sh` is a loopback test of the network HLE.

## Known limitations and next steps

1. ~~NEON~~: done (above).
2. **FPSCR modes.** Scalar VFP assumes FZ = 0, DN = 0 and round to nearest. No module ever sets RunFast: the eboot has no `vmsr fpscr`, and `libc.suprx` writes FPSCR only in `longjmp` (restoring the bits `setjmp` saved) and `fesetenv`. So the mode is whatever the kernel gives a new thread, and this has not been confirmed. Arm's reset value is IEEE mode. **To settle it**, read FPSCR in a thread on real hardware or in Vita3K (`vmrs r0, fpscr` in a homebrew). If FZ turns out to be 1, the scalar helpers get the same NFI/NFO treatment as NEON.
3. **Atomics: done.** `ldrex*` records (address, size, value) in the `Cpu`'s exclusive monitor; `strex*` is a host compare-and-swap of the recorded value (`__atomic_compare_exchange_n`, seq_cst) and fails if the monitor is open, the address differs or memory changed. `clrex` opens the monitor; `dmb`/`dsb` become `__atomic_thread_fence(__ATOMIC_SEQ_CST)`. All ldrex/strex pairs in the game are compiler-generated retry loops, so a CAS against the loaded value gives the same results as a real monitor (an ABA store of the same value between `ldrex` and `strex` lets the `strex` succeed, which those loops cannot observe). Test: `recomp/tests/atomic_stress.c` runs the lifted atomic increment at 0x81291434 from 8 host threads × 1,000,000 calls and expects exactly 8,000,000 (a plain-store control loses about 80 % of updates). Two atomic game functions are in `poc.json`.
4. **Fibers: done** (`recomp/runtime/hle_fiber.c`). Each SceFiber gets an 8 MiB lazily committed host stack, its own `Cpu`, and an arm64 context switch (`fib_switch`: x19–x30, sp, d8–d15, as AAPCS64 requires across a call). Having a `Cpu` per fiber matters: the lifted frames on a fiber's host stack hold a pointer to it, so a fiber suspended on one guest thread can be resumed by another. `recomp/tests/fiber_test.sh` checks Run/Switch/ReturnToThread argument passing and a cross-thread resume, and measures about 60 ns per Run+ReturnToThread round trip.
5. **Indirect calls** use a binary search per call. Replace it with a direct-mapped table over the code range (4 or 8 bytes per halfword of text), seeded with the 16,907 address-taken functions and relocation targets.
6. **Imports: kernel, I/O, fibers, display, GXM (with a first Vulkan backend), dialogs and input done; audio (SceNgs, AudioOut, AvPlayer) and network next.** See "Whole-program build and native boot" above. Error codes returned by the HLE are approximate except where vita-headers define them. Thread priorities and affinity are recorded and left to the host scheduler. Thread event handlers are accepted and never called; libc uses them to free the TLS of exiting threads, which leaks.
7. **Size and speed.** Each instruction has a comment, and every flag write is materialised. Dropping the comments and eliminating dead flags (most `ADDS` results are overwritten before being read) will cut both C size and compile time.
8. **Return model.** `pop {pc}` is treated as a return without checking the popped value. This is fine for compiler-generated code; add a debug-mode assertion (`popped == lr at entry`) to catch exceptions such as longjmp-like code.
9. **Carry for modified immediates** is approximated (see above). It is exact for ARM-mode rotated immediates and for every Thumb pattern except rotations that happen to produce ≤0xFF; such encodings are not canonical.
