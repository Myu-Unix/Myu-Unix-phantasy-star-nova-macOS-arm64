# Phantasy Star Nova (PCSG00351): `eboot.bin` research

Status (2026-12-18):
- **Shader cost at 4x** (§42, 2026-12-19): the f16 pack emulation in the translated fragment shaders is about half of all GPU time. The fast pack (`NOVA_SHADER_FASTPACK=2`, now the default; `=0` restores the exact emulation) takes 4x from 16.3 to 9.4 ms of GPU per frame and from 30 to ~56 fps in the base. F1/F2 are gone: F3's menu covers the overlay and the internal resolution.
- **English text from the Project Nativ fork's localization** (§38): `tools/localize_en.sh` builds an English patch-archive overlay from this Arks-Layer copy into `out/lang/en/`, served over app0 by the VFS (`NOVA_LANG=original` for the copy's own text). Movies keep the fan's subtitles.
- Initial triage is done.
- The boot path and the runtime architecture are decompiled (§10–11).
- **The static-recompiler PoC passes differential tests against a reference ARM emulator** (§12). This includes NEON, and every instruction shape is fuzzed against Unicorn.
- SCE relocations and variable imports are decoded and validated (§13).
- **The whole game is recompiled into one native arm64 binary that boots** (§15, 2026-12-16). It links with LLE libc and FIOS2, kernel/IO/fiber HLE, real atomics and host fibers. `crt0_start`, 1,460 static constructors, `main` and `Application_Initialize` run natively, creating 24 threads and the GXM memory blocks, and execution reaches `TaskSystem_Tick`.
- **System libraries: the game reaches its title screen with music** (§17, 2026-12-16). The stall before the main CPK came from the VFS: listing `app0:` showed only the patch layer, so the game never found `NOVA_FileList_Vita.cpk`. With a merged listing, all three CPKs are bound and the title screen ("PRESS START BUTTON") renders correctly. SceNgs is implemented (CRI ADX2's audio graph: PCM and ATRAC9 voices, busses, master), with SceAudio on SDL3, and the title BGM plays. SceNet/SceNetCtl run on host sockets (loopback-tested; the game stays offline). Movies: SceAvPlayer on FFmpeg since §29 (2026-12-17; confirmed in game by the user).
- **Internal resolution 2x/4x behind `NOVA_SCALE`, switchable with F2 at run time** (§31, 2026-12-17/18): surfaces render at S× on the GPU, guest memory gets the box-filtered native copy, and the presenter copies the scaled image on a shared Vulkan device. Checked headless (base, 1920×1088) and windowed; at 2x the base runs at ~30 fps on the M1 (1x: 42–52) until scenes are asynchronous.
- **Every import the game uses is implemented; `start.sh` no longer stubs or skips** (§36, 2026-12-18): SceJpeg on FFmpeg was the last one. `NOVA_HLE_STUB` and `NOVA_LENIENT` are now opt-in, so a missing import or a call through a dead object stops the game with the debug report.
- **Graphics bring-up, stage 3: a Vulkan GXM backend renders the game's draws** (§16, 2026-12-16). It translates shaders with the vendored Vita3K translator and draws on MoltenVK; every draw the game issues so far renders, at 59 fps windowed. (The black picture at that stage was the CPK stall resolved in §17.)
- **Graphics bring-up, stages 1–2 done** (§16, 2026-12-16). Display, GXM and system-service HLE let the frame loop run at 60 fps: about 3 scenes and textured draws per frame, with the display queue flipping a 960×544 framebuffer. An SDL3 + Vulkan (MoltenVK) window presents it. **Nothing is rasterised yet:** the next stage is translating the game's USSE shaders to SPIR-V (85 programs at boot).

**Short answer: yes, the executable can be decompiled.** Both eboots (base `rom/app` 1.00 and patch `rom/patch` 1.05) are *fake-signed* SELFs. Their segments are stored **uncompressed and unencrypted**, so no keys or console are needed. The inner ELF can be carved out directly, and its ARMv7 code disassembles cleanly. Every import resolves to a known SDK function. No symbol table survives, so names have to be recovered by hand or from strings, RTTI-like class-name tables and debug paths.

**Use the 1.05 patch eboot (`rom/patch/PCSG00351/eboot.bin`) as the target.** The 1.00 eboot is useful only for diffing.

---

## 1. Container (SCE/SELF header)

| Field | Value |
|---|---|
| Magic / version | `SCE\0`, v3, header_type 1 (SELF) |
| header_len | 0x1000 (the ELF begins at file offset 0x1000) |
| Metadata block @0x600 | **all zeros**: fake-signed (FSELF, as made by NoNpDrm/FAGDec-style dumping for Vita3K) |
| App info | authid `0x2100001_01CCE015F`, self_type 8 (application) |
| Segment info | every segment `compression=1 (none)`, `encryption=2 (plain)` |

Because of this, `eboot.bin[0x1000:]` *is* the ELF. `tools/self_info.py` rebuilds it from the segment-info table to stay robust.

The modules in `sce_module/` (`libc`, `libfios2`, `libult`, `libsmart`, `libface` `.suprx`) have the same fake-signed header and can be unpacked the same way.

## 2. ELF layout (v1.05 patch; v1.00 in brackets)

- `e_type = 0xFE04` (**ET_SCE_RELEXEC**: relocatable executable), `e_machine = 40` (ARM). No section headers.
- `e_entry = 0x012EC114` [`0x0125B424`]: encodes segment 0 plus the offset of `sce_module_info`.

| # | Type | vaddr | filesz / memsz | Flags | Content |
|---|---|---|---|---|---|
| 0 | LOAD | 0x81000000 | 0x146BF90 (≈20.4 MiB) | R-X | code + rodata + module info |
| 1 | LOAD | 0x8246C000 | 0x29868 / 0xBC3A0 | RW- | data + bss (~750 KiB) |
| 2 | 0x60000000 (SCE_RELA) | – | 0x66AC08 (≈6.4 MiB) | | SCE relocation table (seg 0/1) |
| 3 | 0x60000000 (SCE_RELA) | – | 0xF554 | 0x10000 | second relocation table |
| 4 | 0x6FFFFF01 | – | 0x3116 | | SCE comment / stub object names (`crt0_main_snc`, `libSceGxm_stub`, …) |

Base 0x81000000 is the conventional Vita load address. Because the module is RELEXEC, a recompiler must either apply the SCE relocations itself or pin the image at its link address. The relocation format is the standard Vita one that Vita3K and `vita-elf-create` implement.

### Module info

- Name **`NovaMRom`**, version 0x0101, type 6.
- module_nid `0xADCF21BE` [`0xC4F05F44`]. It changes between versions.
- `module_start` = 0x819B78A0 [0x81951CE8]. There is no `module_stop`.
- TLS: 0x10 bytes.
- `.ARM.exidx` 0x132E8D8–0x137D080, `.ARM.extab` 0x137D080–0x138EC9C. This is key for function discovery (§4).
- One export block, the module's own (1 function: `module_start`; 3 variables: module info, process param and similar).

## 3. Toolchain and middleware

- **Compiler: SN Systems SNC 3.10.12613**, SDK **3.150.021** (string `Append: SNC3.10.12613 SCE03150021`; param.sfo `sdk_ver=03150000`, `c_date=20141024`). The stubs come from `crt0_main_snc`. Expect SNC code-generation idioms, not GCC ones.
- **CRI Middleware, statically linked** (build dates Jul–Aug 2014): CRI Atom/AtomEx 1.31–1.41 with ADX and AT9 codec plugins and an NGS output path, and CRI File System 2.65 with CPK Analyzer, FsBinder and GroupLoader. These handle `NOVA_FileList_Vita*.cpk`. Audio formats are ACB/ACF/AWB.
- No Havok, Bink or Scaleform strings were found. The engine looks in-house: `C:\ProjNova\master\Program\Application\{Framework,Nova,Network}\Source\...`.
- Leaked source paths (49 unique) give module and class names, for example `Framework/Application.cpp`, `Fiber.cpp`, `HandleManager.cpp`, `CSV.cpp`, `Nova/EnemyManager.cpp`, `QuestDLCManager.cpp`, `PlayerCharacterManager.cpp`, `ConductorCommandAI.cpp`, `Network/AdhocPortonPSV.h`. Many gameplay class and command names appear as plain strings (`ActionCommandBulletShoot`, `ActionSkillResonanceBullet`, …), which suggests a reflection or factory table.
- The game uses **SceFiber** (Framework `Fiber.cpp`) for cooperative job scheduling. A recompiler has to model this.

## 4. Code statistics (v1.05)

- **Functions: 40,180**, taken from `.ARM.exidx`. The prel31 entries carry the Thumb bit:
  - 39,269 are **Thumb-2**.
  - 911 are **ARM**: a block near 0x81A0890C (likely hand-written or library asm) and the import stubs at the end of text, which are `mvn r0,#0; bx lr` placeholders patched by the loader.
- About 6.65 M instructions decoded linearly with Capstone. On a random sample of 3,000 functions, 98.6% of bytes decode before hitting inline data (literal pools).
- About 499 k **VFP/NEON** instructions (about 7.5%). FP and SIMD are heavy, as expected for a 3D action game.
- 1,640 `tbb`/`tbh` jump tables. A recompiler has to resolve these by bounds analysis.
- About 64 k register-indirect branches (`blx rN` / `bx rN` other than `lr`), mostly C++ virtual calls.
- Atomics: 3,184 `ldrex`/`strex` pairs, 21 `ldrexd`/`strexd` pairs, 2,021 `dmb`. The code is multithreaded (SceThreadmgr, plus the CRI threads).
- No `svc` instructions. All OS access goes through the import stubs.
- 8 embedded `GXP` shader blobs in the eboot. Most shaders are presumably in the CPK.

## 5. Imports (identical set in 1.00 and 1.05)

There are **33 libraries, 500 functions and 12 variables**. **All 512 NIDs resolve** against the `vitasdk/vita-headers` NID database. The full list is in [`docs/imports_v1.05.md`](docs/imports_v1.05.md).

| Library | # | Notes |
|---|---|---|
| SceGxm | 120 | Full GXM renderer: shader patcher, precomputed draw/state, render targets |
| SceLibc / SceLibm / SceLibstdcxx | 82+6v / 37 / 28+5v | CRT, served by `sce_module/libc.suprx` |
| SceLibKernel / SceThreadmgr / SceSysmem / SceIofilemgr / SceProcessmgr | 38+1v / 14 / 5 / 4 / 1 | Threads, memory blocks, file I/O |
| SceNgs | 34 | Audio voices (CRI NGS backend) |
| SceNet / SceNetCtl | 24 / 7 | Ad hoc multiplayer |
| SceCommonDialog / SceIme | 22 / 3 | Save, IME, net-check and trophy dialogs |
| SceAvPlayer | 13 | FMV playback (`NOVA_FileList_Vita_movie.cpk`) |
| SceAppUtil | 10 | Save data, DRM open/close (add-on content) |
| SceNpTrophy / SceNpManager | 7 / 1 | Trophies |
| SceSystemGesture / SceTouch / SceCtrl | 7 / 3 / 3 | Input |
| SceFiber | 6 | Cooperative fibers |
| SceJpegUser | 6 | JPEG decode |
| SceAudio, SceDisplay(+User), ScePower, SceRtcUser, SceSysmodule, SceAppMgrUser, SceScreenShot, SceDebugLed, SceThreadmgrCoredumpTime | small | |

`libfios2`, `libult`, `libsmart` and `libface` are **not imported directly** by the eboot. They are loaded through `sceSysmoduleLoadModule` or as dependencies of other modules. Only the libc family is linked by NID.

From a static-recompilation point of view, 500 HLE functions is a small and well-documented surface. Vita3K already implements nearly all of them.

## 6. Other files

- `NOVA_FileList_Vita.cpk` (2.8 GB), `_movie.cpk` (395 MB) and `_patch.cpk`: CRI CPK archives. They can be extracted with standard CPK tools (e.g. CriPakTools, YACpkTool).
- `disc1/f0000{0,1,2}.bin`: small blobs. `f00001.bin` begins with `VSHA` (874 KB). `f00001.bin` and `f00002.bin` are read at boot by `0x81B199EC` (`%s/disc1/f00001.bin`, via sceIoOpen/Read), which runs inside `Application_Initialize`. Their format has not been identified yet.

## 7. How to decompile (recommended workflow)

1. Extract the ELF:
   `python3 tools/self_info.py rom/patch/PCSG00351/eboot.bin out/patch.elf`
   This writes `out/patch.elf` plus `out/patch.elf.json` (module info, imports and exports with NIDs).
2. Load `out/patch.elf` in **Ghidra with the [VitaLoaderRedux](https://github.com/CreepNT/VitaLoaderRedux) extension**. It understands ET_SCE_RELEXEC, applies SCE relocations, and names imports and exports from NIDs. Ghidra's ARM decompiler handles Thumb-2, VFP and NEON. IDA with a Vita loader plugin is an alternative.
3. Seed functions from `.ARM.exidx` (`tools/exidx.py`), which gives exact start addresses and ARM/Thumb mode for all 40 k functions. Use the `.ARM.extab` unwind info for frame layout.
4. Name things:
   - Apply CRI and SNC library signatures. The CRI version strings give exact versions; matching against other 2014 SNC/CRI Vita titles helps.
   - Use the assert and source-path strings, and the class-name string tables.
   - Diff 1.00 against 1.05 to confirm stable names.
5. Resolve NIDs: `python3 tools/resolve_nids.py <vita-headers> out/patch.elf.json docs/imports_v1.05.md`.

A full Ghidra decompile is mechanical. *Readable* decompilation of about 40 k functions (20 MB of code) is a long-term manual project, as for any large commercial title. CRI and libc are a large slice that can be matched with signatures instead of hand-written.

## 8. Notes for static recompilation

- **Feasible.** Function boundaries are known (exidx), there is no self-modifying code or JIT (code is R-X), and the OS surface is a fixed set of 500 resolved NIDs.
- Main challenges:
  - **ARM/Thumb interworking.** Indirect calls through vtables need a lookup table from guest addresses to host functions, built from exidx plus relocation targets.
  - **Jump tables.** There are 1,640 `tbb`/`tbh` tables plus SNC-style `ldr pc` tables.
  - **NEON/VFP semantics**, including flush-to-zero and default-NaN behaviour.
  - **Fibers and threads.** SceFiber context switches need host fibers or coroutines. `ldrex`/`strex` map to host atomics.
  - **GXM.** The graphics API and its USSE shaders (GXP) need translation to a host API. Vita3K's GXM and shader recompiler is the reference.
  - **Relocations.** It is simplest to load the image at 0x81000000 and apply the 6.4 MB SCE_RELA tables at build time.
- Vita3K, which this dump was prepared for, is the best oracle for HLE behaviour and for differential testing.

## 9. Open items

- ~~Parse and count the SCE_RELA entries~~: done (§13). Still to do: merge their ABS32 code pointers with the 16,907 address-taken functions from §11 into the dispatch table.
- Identify the format of `disc1/f0000x.bin` (`VSHA`): start from the reader at 0x81B199EC.
- Build the class/vtable map. There is no RTTI (`-fno-rtti`, confirmed), so class names must come from asserts and source paths.
- Diff the 1.00 and 1.05 functions. Version 1.05 has 1,062 more functions (39,118 → 40,180) and about 0x9A000 (≈616 KiB) more text and rodata.
- Survey the CPK contents and the shader formats (GXP, AHSL disk cache).
- Name the ~35 init subsystems in `Application_Initialize`, and find the game's root task (`sub_81AED4C8`) and the scene/state machine under it.
- Find the GXM render path: scene begin/end wrappers 0x81AA7258, 0x81AA7384 and 0x81AA7DCE, and the render-target creators 0x81AA494B, 0x81AA4AC1 and 0x81AA7B85.
- Recompiler next steps are listed in `docs/RECOMPILER.md`. NEON, atomics, fibers and the kernel/IO HLE are done. Still open: FPSCR modes, the dispatch table, and GXM/NGS/input HLE.

## 10. Boot path (decompiled)

The detailed process is in [`docs/DECOMPILATION.md`](docs/DECOMPILATION.md). The lifted C is in [`analysis/entrypoint.c`](analysis/entrypoint.c), and labels are in [`analysis/names.json`](analysis/names.json).

```
module_start 0x819B78A0 (export NID 0x935CD196)
 └ crt0_start 0x819B770C   SNC crt0: __dso_handle, TLS register, argv split,
    │                      .init_array (1,460 ctors) → main → exit
    ├ _GLOBAL__sub_I_NovaApplication 0x81AEE0D2 (one of the ctors)
    │   └ Application_ctor 0x81A06B2A: g_Application = &obj (BSS 0x824C4390),
    │     config defaults, "aska0000.bin"; vtable → NovaApplication 0x8246B1A8
    └ main 0x81A074AE
       ├ parse "-p<N>"/"/P<N>" → u16 0x8249C25E   (purpose unknown; maybe a port)
       ├ Application_Initialize 0x81A06076
       │   ConfigureMemory (192 MiB main heap) → Memory_Initialize → "app0:" root
       │   → sceAppUtilInit → RTC-seeded RNG → Gxm_Initialize (0x81A24EF4)
       │   → TaskSystem (0x4C0 bytes, fiber-based) → ~35 subsystem inits (each bool)
       │   → disc1/f00001.bin, f00002.bin → AHSL shader disk cache
       ├ g_Application->mainThreadId = sceKernelGetThreadId()
       ├ NovaApplication_Run 0x81AEE048   (vtable slot +0x10)
       │   setup → root task (0x100 bytes) registered with TaskSystem
       │   loop { sub_81A71D2A(frame update); TaskSystem->_d0->vtbl[0x44]() }
       │   until g_exitRequest (0x8249C264) ∈ {1,2}
       └ three shutdown calls → return 0
```

Findings:

- **The engine is called "Aska"** (`Aska_GxmMain`, `Aska_CDRAM`, `Aska::Swap Sema`, thread name `Aska`, `aska0000.bin`). The shader language and cache are **AHSL** (`AHSLDiskCacheVita`, `AHSLProfileData`).
- The game is built on a Framework layer (`Application`, `TSingleton<T>`, `CriticalSection`, `Event`, `Semaphore`, `Thread`, `Barrier` wrappers around SceKernel). Most subsystems create their own threads, so the recompiled runtime needs real host threads.
- The code uses the stack protector (`__stack_chk_guard` at 0x822EDA14). There is no RTTI. Empty virtual functions are folded into one `bx lr` at 0x81B1DD98.

The frame loop, the display path and the threads are covered in §11.

## 11. Runtime architecture (frame, display, threads)

The lifted C is in `analysis/entrypoint.c`, in its second half.

### Frame = TaskSystem tick on fibers

- `NovaApplication_Run` calls `g_TaskSystem->_d0->vtbl[+0x44]` once per loop iteration. That slot is **`TaskSystem_Tick` (0x81A23014)**, found through the vtable scan: `vtbl_TaskSystem` is at 0x8241F2F8.
- `sub_81A71D2A` is only a deferred-update hook. It runs `sub_81A7109E` when the flag at +0x2BF8 of the object at 0x824779AC is set.
- A tick walks **32 phases**. For each task in a phase:
  - a plain task gets `vtbl[+0x34] Update(phase)`;
  - a fiber task (`flags & 0x10`) is resumed with **`Fiber_SwitchTo` (0x81A23768)**, which wraps `sceFiberRun`, `sceFiberSwitch` and `sceFiberReturnToThread`.
- Between tasks, a lock-free 64-entry ready ring (ldrex/strex) resumes fibers that became runnable.
- Worker lanes (up to 32, each with its own Event) are woken from a bitmask. Each phase ends with a barrier.
- **Consequence for the recompiler:** guest code is suspended *in the middle of guest functions* and resumed later. Recompiled C keeps its call chain on the host stack, so every SceFiber needs a **host fiber with its own host stack**, plus its guest stack and CPU context. On arm64 macOS that means a small hand-written context switch (or `ucontext`, which is deprecated). Six fiber imports are involved: Run, Switch, ReturnToThread, GetSelf, Finalize and `_sceFiberInitializeImpl`.

### Display

- `Gxm_InitDevice` (0x81A24AB4) calls `sceGxmInitialize` with 2 pending display-queue entries, `Gxm_DisplayQueueCallback` (0x81AA9413), a callback data size of 0x18 and a 16 MiB parameter buffer.
- `GxmDevice_Flip` (0x81AA9320):
  1. calls `sceGxmPadHeartbeat`;
  2. calls `sceGxmDisplayQueueAddEntry(prevSync, curSync, {dev, base, pitch, width, height, vsyncFlag})`;
  3. rotates two buffers, blocking if the next one is still on screen.
- `Gxm_DisplayQueueCallback` waits on a semaphore, then calls `sceDisplaySetFrameBuf`: immediately if the resolution is unchanged and no vsync was requested, otherwise at the next frame followed by `WaitVblankStart`. It then signals the flip event.
- **Vulkan hook point:** in HLE, `sceGxmDisplayQueueAddEntry` and its callback become *submit plus present of the swapchain image* for the framebuffer at `base`.

Memory blocks (from `sceKernelAllocMemBlock`):

| Name | Size | Type |
|---|---|---|
| `Aska_CDRAM` | 96 MiB | CDRAM (`0x09408060`) |
| `Aska_GxmMain` | 26 MiB | uncached LPDDR (`0x0C208060`) |
| `ringBuffer` | 2.6 MiB | |
| `patcherHost` | 128 KiB | |
| vertex USSE | 256 KiB | |
| fragment USSE | 16 KiB | |

The 192 MiB main heap comes on top of these. Apple Silicon has unified memory, so the guest's "GPU memory" can live in the same host allocation as the rest of guest memory. GXM surfaces and textures could then be imported or aliased into Vulkan buffers instead of copied. This still needs to be validated against MoltenVK.

### Threads created by the game

| Creator | Thread name | Notes |
|---|---|---|
| `Thread_Create` 0x81A23516 | `Aska` (generic Framework thread) | Used by most subsystems in the init chain |
| `VSync_CreateThread` 0x81A2435E | `VSync` | |
| `RenderCallBack_CreateThread` 0x81AA9718 | `Aska::RenderCallBack` | Entry 0x81AAA94A. Uses sema `Aska::RenderCallBack Fence` / `Callback` |
| `criThread_Create` 0x819DA44C | `CriThread` | CRI middleware (file system, audio). `Cri_NgsAudioServer` 0x819F7E21 calls `sceNgsSystemUpdate` and `sceAudioOutOutput` |
| `Movie_Init` 0x81366F26 | `MovieAudioThread` | SceAvPlayer + AudioOut |
| `Trophy_Init` 0x8146B6EC | `TrophyThread` | NP comm ID `NPWR06160` |

### Input (for the SDL3 backend)

- **Pad:** `Pad_Read` 0x81B1C958 is the only caller of `sceCtrlPeekBufferPositive`. It is reached from `PadDevice_Update` (slot +0x24 of vtable 0x8246BDBC). `sceCtrlSetSamplingMode` and `sceCtrlReadBufferPositive2` are also imported.
- **Touch:** `Touch_Read` 0x81A25044 is the only caller of `sceTouchPeek`. It is reached from `TouchDevice_Update` (slot +0x24 of vtable 0x8241F434). The game also uses **SceSystemGesture**, whose touch recognisers are fed from touch data. Front and back panels are queried with `sceTouchGetPanelInfo`.
- No SceMotion imports, so no gyro or accelerometer is needed.

The HLE surface for input is therefore small: SDL3 gamepad maps to `SceCtrlData`, SDL3 mouse/touch maps to `SceTouchData`, and SystemGesture can stay HLE on top of the synthesised touch data.

### Indirect-call targets

`tools/vtables.py` finds **16,907 address-taken functions** (data words equal to a function start) and **5,157 candidate tables** (runs of ≥2). These are the entries the recompiler's guest-address→host-function dispatch table must contain, along with relocation-derived targets. Many render-capable classes share a large vtable shape (84–85 slots, with a draw-like slot at +0x130), which points to a deep scene-object hierarchy.

## 12. Static recompiler PoC

Details are in [`docs/RECOMPILER.md`](docs/RECOMPILER.md). The code is in `recomp/`, and `recomp/poc.sh` runs it.

- `recomp/lift.py` lifts ARMv7 Thumb-2/ARM, VFP and **NEON** to C, one function per guest function, over a `Cpu` struct and a flat 4 GiB guest memory. NEON maps to arm64 intrinsics with the ARMv7 "standard FPSCR" semantics (flush-to-zero decided before rounding, default NaN, unfused `vrecps`/`vrsqrts`), in `recomp/runtime/neon.h`.
- **Function-level differential test.** 8 real game functions (12 steps) are lifted, compiled with clang for arm64, run, and compared bit for bit with the original code running in Unicorn. The functions: RNG seed, MT19937 init and 3,000× genrand, a VFP quaternion rotation, a NEON 3×3 inverse (regular, singular, denormal), a NEON 4×4 multiply, a NEON reciprocal/clamp with a `q0` argument, and an ARM-mode NEON function. **All identical.**
- **Instruction-level differential fuzzer** (`recomp/tests/fuzz_insn.py`, new). Every instruction shape the game uses, 191 VFP/NEON and 407 core per mode, is lifted alone from the game's own encodings and run on random and adversarial states against Unicorn. That is 1,920 snippets and 76,800 runs, **all identical**. Negative controls show that flush-to-zero, default NaN and the pre-rounding FLT_MIN edge are each exercised.
- **Silent wrong-code bugs fixed** (found by the fuzzer and the shape scan):
  - about 2,600 NEON D-register f32 ops had been lifted as `double` arithmetic;
  - scalar `vmls`/`vnmla`/`vnmls`/`vnmul` NaN results;
  - ARM-mode shift-by-immediate aliases;
  - flags of `adc.w`/`sbc.w`;
  - ARM post-indexed `strh` writeback;
  - a `tbb` bound off by one.
- **Whole binary.** All 40,180 functions decode, and only 10 instructions in 4 functions are unhandled (data decoded as code, plus one deliberate `udf` trap). Before NEON, 355 functions had unhandled instructions. A random 3,000-function sample compiles with no errors or warnings.
- **New rule: compile lifted code with `-ffp-contract=off`.** ARMv7 `vmla` is not fused, and with FMA contraction the test changes one bit.

## 13. SCE relocations, variable imports, libc parameters

- **Relocations** (`tools/sce_reloc.py`). There are two old-style formats: format 0 (long, 12 bytes, with an optional second code at `P + 2·dist2` for MOVW/MOVT pairs) and format 1 (short, 8 bytes, unsigned 22-bit addend).
  - eboot: 744,402 relocations: THM_MOVW/MOVT 317,748 each, ABS32 107,828, ARM MOVW/MOVT 539 each.
  - libc.suprx: 9,831 relocations.
  - **Applying them at the link base reproduces every stored word** (0 differences), because the linker stores prelinked values. This validates the parser, and it means a module can be moved to another base by applying `relocate()` with new segment addresses.
- **Variable imports.** Each imported variable has a reference list: a header word whose count is in bits 7..23, followed by `(code, offset)` pairs. `code >> 8` is the relocation type (0x2F/0x30, Thumb MOVW/MOVT) and the offset is relative to segment 0. The loader patches these MOVW/MOVT pairs with the variable's address.
  - SceLibKernel `0x93B8AA67` (`__stack_chk_guard`) has about 33k references: the stack protector in about 16k functions.
  - Because the lifter folds MOVW/MOVT constants from the image, variable imports and relocations must be applied to the image **before** lifting.
- **Process param** at 0x82472DC4: `PSP2`, version 6, SDK 0x03150021. The main thread has priority 0x10000100 and a 256 KiB stack.
- **SceLibcParam** at 0x823B97B0. This is what libc's `SceLibcParam` variable import (`0xDF084DFA`) resolves to.
  - libc heap: 1 MiB (default 256 KiB).
  - The game **replaces malloc** (table at 0x823B973C), **operator new** (0x823B9770) and the TLS malloc (0x823B9798) with its own allocator, so libc calls back into game code.
- **Bundled modules** (`sce_module/`, extracted to `out/modules/`). All are ET_SCE_RELEXEC and **also linked at 0x81000000**, so they must be relocated.
  - `libc.suprx` exports SceLibc (344 functions, 23 variables), SceLibm (201) and SceLibstdcxx (507, 603). It imports only 56 functions: SceLibKernel, SceIofilemgr, SceProcessmgr, SceSysmem, SceThreadmgr and **SceFios2 ×11**.
  - `libfios2.suprx` exports SceFios2 (154).
  - `libult` (SceUlt), `libsmart` and `libface` are not needed by the eboot or libc.
- TLS is not accessed through `mrc p15` (TPIDRURO) anywhere in the eboot. It goes through libc and kernel calls.

## 14. Open items (recompiler)

- ~~USSE → SPIR-V shader translation and a Vulkan GXM backend~~: first version done (§16, "Vulkan backend"). Its limitations are listed there.
- ~~Why the game draws no content~~: solved (§17). The `app0:` directory listing showed only the patch layer, so the game's CPK scan never found the base and movie CPKs.
- ~~SceNgs (audio, CRI `Cri_NgsAudioServer`)~~, ~~SceAudio~~, ~~SceNet/SceNetCtl~~: done (§17). SceCtrl/SceTouch/SystemGesture on SDL3, AppUtil (savedata) and ScreenShot (no-op) were done in §16.
- ~~Still unimplemented (§17): SceAvPlayer, SceJpeg, SceIme~~: all done. SceAvPlayer in §29 (FFmpeg), SceIme in `hle_ime.c` (character name, §18), SceJpeg in §36 (FFmpeg). No import is left unimplemented, and `start.sh` no longer sets `NOVA_HLE_STUB=1` (§36).
- ~~Savedata is not persisted~~: done (§18). Saving after character creation and CONTINUE both work.
- ~~Thread event handlers are accepted but never called~~: done (2026-12-18, `hle_kernel.c`). SceLibc registers one handler at init, `SceLibcLdTlsDestructTCB` (libc 0x81008864, linked at 0xe0008864): thread 0x10027 (every thread of the process), mask 8 (EXIT), common 0. It ignores its arguments, reads the exiting thread's TLS slot 0x8c (an array of per-thread blocks with a count) and frees each block and the array through libc's free hook, so it must run *on* the exiting thread. Handlers are now kept in a table and called on the guest thread with `(type, uid, status, common)`: EXIT after the entry returns or on `sceKernelExitThread`/`ExitDeleteThread`, before waiters see the thread finished; START before the entry (no handler uses it). The main thread and runtime-owned host threads (SceAvPlayer, display queue) do not fire events. Checked headless (CONTINUE → base, 90 s): 10 exits (Aska workers, MovieAudioThread) ran the handler, no error, base frame normal.
- ~~Random heap corruption / use-after-free crashes (Aska thread entry, TaskSystem callback dispatcher)~~: the eboot's TLS block was not initialised from its template (§19).
- ~~Graphics: colour surface format 0x80800000 drawn as U8U8U8U8_ABGR, no depth force-load, white boxes/quads in the tutorial~~: fixed or implemented (§28). The visible problems there no longer appear in play, field included (user report, 2026-12-19). Never confirmed in isolation: depth force-load, tiled colour surfaces, PVRTC on real data, patch 3.

- Control-flow audit (§25): done for eboot, libc and libfios2 (2026-12-17); the `addw pc` alignment fixed and setjmp/longjmp exercised in game. Still open from §20: the zeroed rodata vtable (430 s); `protect_text` (on by default, all of segment 0 incl. rodata) will name the writer in the next log that reaches it.
- Scalar FPSCR mode on real hardware: FZ/DN at thread start (see RECOMPILER.md, limitation 2).
- Internal resolution (§31, `NOVA_SCALE`): works at 2x/4x; at 2x the base drops to ~30 fps because scenes are synchronous. Next: async scenes (§27). The presenter's window at 2x still needs a visual check by the user.

## 15. Native boot (whole-program recompilation)

How to run it is in `docs/RECOMPILER.md` ("Whole-program build and native boot"): `recomp/build_full.sh`, then `build/full/nova --trace`.

What the boot needed, in order:
1. **Dependency `module_start` on its own thread.** libc's `module_start` (0xE0000804) ends with `sceKernelExitThread(0)` (NID 0x0C8A38E1, SceThreadmgrCoredumpTime) instead of returning, because the Vita loader runs it on a thread of its own. The runtime does the same and joins the thread. FIOS2's `module_start` returns normally.
2. **TLS registration.** `crt0_start` (0x819B770C) calls libc `_sceLdTlsRegisterModuleInfo(__dso_handle, …)`. That calls `sceKernelGetModuleInfoByAddr` and reads `tlsInit`/`tlsInitSize`/`tlsAreaSize` (SceKernelModuleInfo +0x48/+0x4C/+0x50). The eboot's TLS template is 16 bytes at 0x8246BF80 (from SceModuleInfo `tls_start`/`filesz`/`memsz`). If this fails, `crt0_start` calls `abort()`, which shows up as libc's stack-check message path at 0xE0000944.
3. **Veneers.** About 22k call sites go through linker veneers (`movw ip; movt ip; bx ip`, for example the block at 0x81B1DB34) that have no exidx entry. The lifter now finds them and gives each its own function (75 extra entries).
4. `crt0_start` then runs `__init_array` (0x82494178–0x82495848, **1,460 constructors**, all lifted), then `main(g_argc, g_argv)` and `exit`.
5. **Lifter fix (2026-12-16): "fell into data" traps were emitted ahead of the entry label.** A trap is the address where linear decode meets undecodable data on a fall-through path. The usual case is the literal pool after a call to a noreturn function, which the lifter treats as returning. The trap label was written at the top of the C function, so the first call to that function aborted at once. The binary has exactly one such function: `sub_820923d0`, a NEON bounds/visibility update ending in `__stack_chk_fail` with a pool at 0x82092558. It is first called after New Game, which gave `rt_unimpl: 0x82092558: undecodable (fell into data)`. Traps are now emitted in address order with the code.

Observed after `main` (`NOVA_HLE_STUB=1`, first 0.4 s):
- Memory blocks: `SceLibcMalloc` 1 MiB, `ASKA_HEAP` 192 MiB, `ringBuffer` 2.6 MiB, `fragmentBuffer` 16 KiB and 256 KiB, `patcherHost` 128 KiB, `Aska_CDRAM` 96 MiB (type 0x09408060), `Aska_GxmMain` 26 MiB and `nova phycont` 7 MiB (type 0x0C80D060).
- Threads: 20× `Aska` (entries such as 0x81A23803; argSize 4) and `CRI FS Data Decompression 0`, `CRI FS File Access 0`, `CRI FS Memory File System` and `CRI Server Manager`. No fiber is created before the first tick.
- Files: `app0:/disc1/f00001.bin`, `app0:/disc1/f00002.bin` and `app0:NOVA_FileList_Vita_patch.cpk` (flags 0x4001).
- Stubbed imports hit during init:
  - SceGxm: Initialize, CreateContext, ShaderPatcherCreate, Map*Memory, SyncObjectCreate, ProgramGetParameter, ShaderPatcherRegisterProgram, Texture*;
  - SceNgs: system and rack init, voice defs;
  - SceCtrl/SceTouch sampling setup and Peek (polled every ~12 ms by a Framework thread);
  - SceSystemGesture recognisers, SceScreenShot, `sceAppUtilInit`, `sceDisplayGetRefreshRate`.
- `main` reaches the frame loop: `main` → `NovaApplication_Run` (0x81AEE048) → `TaskSystem_Tick` 0x81A23014 → 0x81A7756C → 0x81A24692 → 0x81A24408. That function creates an `Event`, posts a request through 0x81ACDA22, and waits. With display and GXM stubbed, nothing completes it.

## 16. Graphics bring-up (display, GXM, presenter)

**Why the frame loop blocked.** After §15, `TaskSystem_Tick` waited in 0x81A24408 for the global vblank counter (0x8249D100) to advance; 0x81A24692 waits for a number of vblanks. The counter is advanced by the game's **VSync thread** (entry 0x81A2480C), which:
1. creates a kernel callback `VBlankCallback` (0x81A24875);
2. registers it with `sceDisplayRegisterVblankStartCallback`;
3. loops on `sceDisplayWaitVblankStartCB`, so the callback runs on that thread.

The VSync thread is created by `VSync_CreateThread` (0x81A2435E). It is called from a state machine (0x81A8E4F8) on a Framework thread, but only after `sceGxmInitialize` and the related setup succeed.

**What is implemented** (`recomp/runtime/`):
- `hle_display.c`:
  - a host vblank clock at 59.94005 Hz, with `sceDisplayWaitVblankStart[CB]` and vblank-start callbacks;
  - `sceDisplaySetFrameBuf` (immediate, or latched at the next vblank) and `sceDisplayGetRefreshRate`;
  - `NOVA_FBDUMP=<vblank,...>`, which writes `build/fb_<n>.ppm` (`tools/ppm2png.py` converts it).
- Kernel callbacks (`hle_kernel.c`) belong to their creating thread and run inside its `*CB` waits. `rt_guest_call` runs guest code from HLE and preserves the caller's registers.
- `hle_gxm.c`: all 120 SceGxm imports.
  - **Display queue:** a guest thread runs the game's display callback for each `sceGxmDisplayQueueAddEntry`. The game's callback (`Gxm_DisplayQueueCallback`) then calls `sceDisplaySetFrameBuf` and waits for vblank.
  - **Fences:** notifications are written at `EndScene`, and sync objects need no waits, because work is synchronous.
  - **Shader patcher and programs:** GXP parameters are parsed from the binaries. The header offsets were checked on the game's shaders: parameter count +0x24, parameter offset +0x28, default uniform buffer size in words +0x64, fragment flag at bit 0 of +0x14.
  - **Uniforms and textures:** default uniform buffers are reserved from an 8 MiB per-context ring. Textures are encoded and decoded through a documented 16-byte layout.
  - **State and draws:** the full context draw state is tracked, and draws and precomputed draws are recorded and passed to a backend hook (`gxm_backend_*`, null for now).
  - **Transfers:** `sceGxmTransferCopy` and `sceGxmTransferDownscale` run on the CPU.
- **Hard-float ABI confirmed for imports:** `sceGxmSetViewport` takes its six floats in s0–s5, and `sceGxmDepthStencilSurfaceSetBackgroundDepth` in s0.
- `hle_sys.c`:
  - **Common dialogs:** the trophy setup, savedata, net-check and IME dialogs finish at once with OK. `main` polls `sceNpTrophySetupDialogGetStatus` until FINISHED.
  - **Trophies:** NP trophy calls succeed, and unlocks are logged.
  - **AppUtil:** savedata calls succeed, with no slots. (Superseded: real savedata and its dialog in §18.)
  - **Input:** SceCtrl and SceTouch read `InputState`; SystemGesture reports no events, and ScreenShot calls are no-ops.
- `present.c`: an SDL3 window on the process main thread and a Vulkan swapchain on MoltenVK, linked directly because there is no Vulkan loader on this host (Apple M1, Vulkan 1.2). Each vblank, it copies the guest framebuffer to an image and blits it, aspect-fitted.
  - Input: keyboard, gamepad, and the mouse as the front touch panel.
  - `NOVA_HEADLESS=1` disables the window.

**Observed** (`NOVA_HLE_STUB=1`, which is still needed for SceNgs/audio):
- the frame loop runs at 60 fps, with about 180 scenes/s and about 1.5 draws per scene over the first 20 s;
- the Framework threads, VSync, two `Aska::RenderCallBack` threads, `SceGxmDisplayQueue`, `TrophyThread` and the CRI threads all run;
- per frame, the render thread sets depth and stencil state, sets textures with filters and address modes, reserves uniforms and draws;
- `main` polls touch gestures and the pad.

The framebuffer at 0x902A0100/0x9049E100 stays black because nothing rasterises.

**Shaders.** `NOVA_DUMP_GXP=1` writes every registered program to `out/shaders/<fnv64>.gxp`. During boot, the game registers **85 programs** (59 fragment, 26 vertex) with **1,394 USSE instructions** in total (median 9, maximum 143). Translating them to SPIR-V is the next stage.

References for the USSE encoding:
- [psvgxp](https://github.com/motoharu-gosuto/psvgxp): a partial, reverse-engineered encoding grammar, with no license;
- [Vita3K](https://github.com/Vita3K/Vita3K) `vita3k/shader/`: a complete USSE → SPIR-V translator, about 500 KB of C++ under GPL-2.0-or-later.

**Decision (2026-12-16): port Vita3K's translator.** It is vendored as source in `third_party/vita3k` (commit e59932a9), so we can patch it for this game. `PATCHES.md` there lists what was copied, the shims and every local change (marked `[nova]`).
- Build: `make -f third_party/vita3k.mk` produces `build/vita3k/libvita3k_shader.a`. glslang's SPIR-V builder and fmt are fetched by `third_party/fetch_deps.sh` at Vita3K's submodule pins.
- Dropped dependencies: spdlog and boost (replaced by a small fmt logger shim) and SPIRV-Cross (only used for Vita3K's OpenGL target).
- **Result:** `build/vita3k/gxp2spv out_dir out/shaders/*.gxp` translates **all 85 boot shaders**, and all 85 pass `spirv-val --target-env vulkan1.2`. This uses `Target::SpirVVulkan`, default hints (RGBA8 surface and textures) and no vertex attribute hints.
- Build pitfalls:
  - The code needs C++23.
  - It must be built with `-DNDEBUG`, as Vita3K's release builds are: two shaders trip a debug assert in its branch analyzer.
  - On this host, `/usr/local/include` holds symlinks to the SDK's C headers, and clang searches it before libc++, which breaks any C++ build. `vita3k.mk` therefore lists the system include directories explicitly (`-nostdinc`).
- Next: a Vulkan GXM backend that feeds the translator real hints (vertex attributes, texture formats, surface format) and caches pipelines.

**Running:** `./start.sh` builds if needed and runs `build/full/nova` (with `NOVA_HLE_STUB=1` by default until 2026-12-18, §36); its header lists the environment variables and controls.

### Vulkan backend (`recomp/runtime/gxm_vk.cpp`, 2026-12-16)

The `gxm_backend_*` hooks are implemented in C++, linking `build/vita3k/libvita3k_shader.a`. **The `nova` binary therefore falls under the GPL** (GPLv3 as built: Homebrew FFmpeg is GPL-3.0-or-later and MoltenVK is Apache-2.0; the project itself is GPL-2.0-or-later, see README.md). Design (first version, correctness first):
- **Its own Vulkan device** on MoltenVK, separate from the presenter's, so it also runs under `NOVA_HEADLESS=1`. Both devices coexist (59 fps windowed).
- **Synchronous scenes through guest memory.** `BeginScene` uploads the guest colour surface into an image. The draws go into one render pass. `EndScene` submits, waits, and copies the image back to guest memory. The presenter, `NOVA_FBDUMP`, CPU transfers and render-to-texture all keep working without a surface cache: a cached texture that overlaps a surface written back is re-uploaded.
- **Shaders:** `shader::convert_gxp(Target::SpirVVulkan)`, with hints from the bound state (vertex attributes, texture formats, colour format). Entry points are `main_vs`/`main_fs`. The translator's interface follows Vita3K's Vulkan renderer in non-memory-mapped mode:
  - set 0: `renderVertInfo` UBO (b0), `renderFragInfo` UBO (b1), vertex/fragment uniform buffers as SSBOs (b2/b3). Buffer 0 is the default buffer; buffer i+1 is `sceGxmSet*UniformBuffer(i)`. They are packed at vec4-aligned offsets from `get_uniform_buffer_sizes`.
  - set 1: unused (no programmable blending).
  - set 2/3: 16 vertex and 16 fragment combined image samplers.
  - Viewport: enabled → a Vulkan viewport of (xOff−|xScale|, yOff−yScale, 2|xScale|, 2·yScale), with z scaled in the shader. Disabled → the full surface and `viewport_flag = 0`.
- **Vertex data** is rebased on the smallest index and repacked so every fetched attribute sits in its own 4-aligned slot (Metal needs 4-aligned strides). Fans become lists, and indices are always u32. MoltenVK on the M1 supports scaled formats but not RGB (3-component) vertex formats, which are widened to 4.
- **Textures** are decoded on the CPU to RGBA8: swizzled (Morton), tiled (32×32) and linear layouts, packed unorm formats with all GXM swizzles, and BC1–3. Only mip 0 is uploaded. The cache is keyed by descriptor, and the content hash is re-checked every 64 scenes. Unsupported formats show as magenta and are logged once.
- **State:** blend, colour mask, depth func/write, stencil (two-sided), cull, depth bias, region clip → scissor. Pipelines are cached by a memcmp key.
- **HLE fixes made along the way** (`hle_gxm.c`):
  - The context defaults used wrong encodings. GXM's ENABLED values are 0, and depth/stencil func ALWAYS is 0x01C00000/0x0E000000.
  - `sceGxmDepthStencilSurfaceGetFormat` now masks only the TILED type bits (0x11000).
  - `sceGxmDrawInstanced`'s last argument is the index wrap: indexCount/wrap instances of wrap indices.
  - `sceGxmSetUniformDataF` now uses Vita3K's packing: array elements of vectors padded to 8 bytes for float types, and scalar array elements 4 bytes each.

**What the game draws** (`NOVA_GXM_DEBUG=1`), 3 to 6 scenes per frame:
1. A clear quad into an offscreen 960×544 `U8U8U8U8_ARGB` surface at 0x90CE0080, with a DF32M_S8 depth buffer. The colour comes from the vertex default uniform buffer, words 2–5.
2. A downsample/bloom chain: 240×136 at 0x90EE0040, then 120×68 at 0x8FD65290, sampling linear ARGB textures.
3. A composite onto the display buffer (`ABGR`, 0x9069C100/…; texture units 0 and 4).

So far 10 shaders and 5 pipelines are used, all draws render, and none are skipped. **Validation:** forcing the clear colour through its uniform buffer to (.3, .4, .5, .6) gives bytes `80 66 4d 99` (B,G,R,A) in the ARGB surface. These propagate through the downsamples, and the composite brightens them in the displayed frame. That checks uniforms, vertex fetch, viewport, readback, linear texture decoding with the ARGB swizzle, and the composite, end to end.

Debugging: `NOVA_GXM_DEBUG=1` logs each scene and draw (programs, viewport, blend, depth, the first vertices and fragment uniforms). `NOVA_GXM_DUMP=n` writes the first n scenes' colour surfaces to `build/scene_<k>.ppm` (bytes as stored). `NOVA_GXM_BACKEND=0` selects the null backend.

**Limitations / next** (depth load, mipmaps, U8_R, swizzled targets, cubes and PVRTC were addressed in §28, 2026-12-17):
- Depth/stencil are never loaded or stored: force-load is logged once.
- No MSAA (but see §34: a multisampled target over a non-downscaled surface is mapped as its sample grid), mipmaps, PVRT/P4/P8/F16/F32 textures, or colour formats other than U8U8U8U8 ABGR/ARGB.
- No mask-update program (those draws are skipped).
- No programmable blending (shaders that read the framebuffer).
- The colour round trip through guest memory costs about 2 MiB each way per 960×544 scene. A surface cache that keeps images on the GPU and writes back only for CPU readers or display would remove it.
- Shaders and pipelines compile synchronously on first use.

## 17. System libraries: CPK mounting, audio (SceNgs/SceAudio), network (2026-12-16)

### The stall before the main CPK was the VFS, not audio

SceNgs was the main suspect (§14), and it was broken: the stub returned 0 without writing the size out-parameters, so CRI's work-size check failed (below). But fixing NGS did not unblock loading. The real cause:
- The game finds its archives by **listing `app0:`** and binding every `*.cpk` it finds. This is `sub_8178D280` → `sub_8178D7B4` (builds the list from the base path at 0x82473C64 and the `.cpk` suffix) → `criFsBinder_BindCpk` (0x819DE5EA). Not one archive name is a string in the eboot.
- `sceIoDopen("app0:")` opened only the first overlay layer that exists (`rom/patch`), which holds just `NOVA_FileList_Vita_patch.cpk`. The base layer's `NOVA_FileList_Vita.cpk` and `NOVA_FileList_Vita_movie.cpk` were never listed.
- `hle_io.c` now lists a directory as the **union of the overlay layers**, with the upper layer winning. The three CPKs are bound within 0.13 s of boot.
- The per-frame resource-manager task `sub_81220D9A` (singleton at 0x82493F0C, vtable 0x823E816C) only drains a queue of mount requests (`+0x28` vector, `+0x40` list count). It was a red herring: it is not where the initial CPKs are mounted.

After that the game runs through the trophy setup dialog, three movie slots (skipped), the savedata check and its SEGA/logo sequence. **It shows the title screen ("PRESS START BUTTON", ver. 1.05) at ~40 s** (headless), with the title BGM playing. The patch eboot's title screen also says "English patch [DEBUG BUILD]", so the v1.05 eboot in `rom/patch` carries a fan translation.

### SceNgs (`recomp/runtime/hle_ngs.c`)

How CRI ADX2 ("CRI NGS/VITA Ver.1.10.00") uses NGS:
- `criNcvVita_Initialize` (0x819D7324) **sizes its work area twice**. `sub_819D6786` calls `sceNgsSystemGetRequiredMemorySize` and `sceNgsRackGetRequiredMemorySize` on a scratch system (an 8 KiB static buffer at 0x824985E0) that it initialises and releases (three times during boot). `sub_819D6A58` then builds the real graph, and the call fails with "not enough work size" if the two disagree. Sizes therefore have to be deterministic functions of the descriptions.
- The graph (`sub_819D6A58`): system {43 racks, 89 voices, **granularity 256**, 48 kHz}; a rack of 32 **Template1** voices (= `BUSS_NORMAL_PLAYER`); a rack of 16 **ATRAC9** voices; 8 mixer busses; 1 master buss. Handles are kept at 0x82526FB0.
- **Server thread** "CRI Atom AudioOut" (`Cri_NgsAudioServer`, 0x819F7E20): `sceAudioOutOpenPort(MAIN, 256, 48000, stereo)`, then a loop of `sceNgsSystemUpdate` → `sceNgsVoiceGetStateData(master, module 1, buf, 256*4)`, which gives 256 interleaved s16 stereo frames, → `sceAudioOutOutput`. The blocking output paces the loop.
- **Voices** (`sub_819F57FA` / `sub_819F5854` / `sub_819F5A80`): module 0 = player (params id 0x1015CE6, 0x54 bytes), module 3 = EQ (0x1015CEC, 0x48 bytes), module 4 un-bypassed. CRI decodes HCA/ADX itself and **streams PCM by double buffering**: buffer i gets `next_buffer_index = 1-i` and loop count 0, and the player's module callback (0x819F6807, SWAPPED_BUFFER) refills the buffer that just finished. BGM goes through the ATRAC9 rack.

The model, with Vita3K's `ngs/` (GPL-2.0-or-later) as the reference for layouts and semantics:
- Every handle is a guest address inside memory the game provides. Its first two words hold a magic value and a host-object index.
- Parameter locking keeps a snapshot that the processor reads while the game edits the live buffer.
- Each update processes the voices in a topological order of the patch graph. Patches mix through their 2×2 volume matrix; busses pass their input through; the master converts to s16.
- Player and ATRAC9 modules share a buffer walk (end / loop / swap, with callbacks on the updating thread and the NGS lock released). Decoded source frames feed a linear resampler (playback frequency × scalar → 48 kHz).
- **ATRAC9** is decoded with **LibAtrac9** (MIT, vendored in `third_party/libatrac9`), one superframe at a time. A superframe may span buffers.
- **HE-ADPCM (HEVAG, player `type` byte 0x4F = 1) is decoded (2026-12-16).** In game, CRI sends sound effects through it; the title screen uses none. Before this they played as silence, which is why hits on enemies were missing. Format: 16-byte frames of 28 samples, one frame per channel in turn; byte 0 = coef index bits 0–3 << 4 | shift, byte 1 = coef index bits 4–7 | flag; 14 bytes of nibbles, low nibble first; `s = (nib << (20-shift) + Σ hist[i]·coef[i] / 32) >> 8`, with the unclamped value fed back into a 4-sample history, and flag 7 = a silent frame. The 128×4 table is `recomp/runtime/hevag_coefs.h`, taken from Vita3K `codec/src/pcm.cpp`, which got it from vgmstream. **Check:** across 16,384 in-game frames, no header had a coef index > 127 or a shift > 12 (random data fails ~60%). The in-game WAV has no clipping, and its first-difference/RMS ratio is 0.2–0.3 (tonal; noise would be ~1.4).
- **Not modelled:** ATRAC9 discard-start/end trimming, and all effects: EQ, envelope (key-off ends a voice at the next update with no release), reverb, compressor, delay, distortion, pitch shift, the mixer module's gains.

**SceAudio** (`hle_audio.c`): each port is an SDL3 audio stream on the default device. `sceAudioOutOutput` blocks while more than max(2 grains, 2 device periods) is queued, and without a device the host clock paces it instead. **Crackling fix (2026-12-16):** the limit used to be 2 grains (512 frames), but CoreAudio on a MacBook runs at 44.1 kHz with a 1024-frame period, which needs ~1115 source frames per pull. Each period was therefore ~30% silence padding, and the server loop ran at 87 grains/s instead of 187.5, so the output was crackly and starved. The NGS output itself was clean (the `NOVA_WAV` recording with `NOVA_AUDIO=0` had no discontinuities). The limit now comes from `SDL_GetAudioDeviceFormat` (8920 bytes ≈ 46 ms here). Check: `NOVA_WAV` with the device on records 58.3 s of audio in a 60 s run (≈27 s before). `NOVA_AUDIO=0` disables the device; `NOVA_WAV=file.wav` records the main port. SDL is told not to install signal handlers, so SIGINT/SIGTERM still end the process.

**Check:** `NOVA_WAV` over 64 s is silent until the title (~38 s), then peaks at 22770 with an RMS of 1–4.5k. Its spectrogram shows tonal, harmonic content (music, not decoder noise).

### SceNet / SceNetCtl (`hle_net.c`)

- **Only the ad hoc multiplayer layer** "AdhocPortonPSV" (`C:\ProjNova\...\Network\AdhocPortonPSV.cpp`, 0x81B17C8E–0x81B18452, 0x81FFD334–0x81FFD43C) touches the network. It uses `sceNetSocket(…, AF_INET, SCE_NET_SOCK_DGRAM_P2P=6)`, binds `{ad hoc address, port 3658, vport}`, and exchanges data with `sceNetSendto`/`sceNetRecvfrom`, plus `sceNetCtlAdhoc{RegisterCallback,GetInAddr,GetPeerList,Disconnect}`. 0x81A071AE uses the resolver and `inet_pton`. Connect/accept/epoll/send/recv are imported but have no direct callers.
- Ad hoc mode is entered through `sceNetCheckDialog`, which `hle_sys.c` answers "not connected", **so the game stays offline**.
- Implementation:
  - host sockets with BSD errno passed through (`0x80410100|errno`, and the per-thread `sceNetErrnoLoc` slot), `SO_NBIO`, and µs timeouts;
  - P2P datagrams become UDP, with the vport as the port (`NOVA_NET_P2P_BASE` offsets it) and the 3658 port restored on receive;
  - epoll is `poll(2)` over a 32-byte `SceNetEpollEvent`, and the resolver is `getaddrinfo`;
  - the ad hoc address is the host's first non-loopback IPv4 (`NOVA_NET_ADDR` overrides it), and the peer list is empty.
- **Test:** `recomp/tests/net_test.sh` (loopback) checks P2P vports, NBIO/EAGAIN, epoll, TCP, the resolver and SceNetCtl: PASS. **Not done:** peer discovery and ad hoc events, i.e. real multiplayer between two instances.

### Other HLE and tools added

- SceAvPlayer was explicit at first: `sceAvPlayerInit` returned a NULL handle, which the game treats as a failed movie (0x8136701E) and skips. Implemented on FFmpeg in §29; `NOVA_MOVIES=0` restores the skip.
- **SceIme (in-game keyboard, `hle_ime.c`, 2026-12-16): character naming after New Game.** The game does not use the IME dialog here. `sub_812160c6` calls `sceImeOpen` with an SceImeParam on its stack: SDK 0x03150021, Japanese only (0x2000), a 20 KiB work area at `this+0xC8`, `arg` = `this`, handler 0x812163B9, text filter 0x812163E5, initialText `this+0x46`, maxTextLength `this+0x50DC` and inputTextBuffer `this+0x68` (UTF-16). The per-frame `sub_812162b4` calls `sceImeUpdate` while the state `this+0x18` is 1. The handler `sub_812163b8` only looks at the event id. UPDATE_TEXT (1) sets `this+0x50D8`, which makes the game re-read the buffer and truncate it to maxTextLength. PRESS_CLOSE (4) and PRESS_ENTER (5) both set the state to 2. The update then commits the name, calls `sceImeClose` and sets the state to 3. In the HLE, the host keyboard is the IME: SDL text input while it is open, with the keyboard→pad mapping muted until all keys are released after close. Enter is OK and Escape is close; the typed text shows in the window title. The text filter (a 2 KB function) is not called yet.
- **Debug aids** (no relift needed for the first):
  - `NOVA_WATCH=addr,…` logs changes to guest u32s (`debug.c`).
  - `NOVA_PROBE=addr,…` at lift time (`lift.py --link`) makes those guest functions log their entry with r0–r3, lr, and any arguments that point at strings. That is how the CPK scan and `criFsBinder_BindCpk` were found. Relift without it afterwards.
  - CRI's error counters are at 0x824732E0/E4, and the game's CRI error callback is 0x8178D627; both stayed at 0 during boot.

Next steps: the game after character creation (intro, first mission); SceJpeg; the SceIme text filter; ~~movies through libavcodec~~ (§29); NGS effects and envelopes (EQ, envelope release, reverb and the mixer gains are still bypassed, so effects can sound dry or too loud or soft); ad hoc peer discovery.

## 18. Savedata and headless UI driving (2026-12-16)

### Why the game looped on "The character you have designed will be saved"

The save is driven by a **SceSaveDataDialog state machine**, `sub_81424dc6` (state at `this+0x634`), which only advances when `sceSaveDataDialogGetSubStatus() == FINISHED (2)`. The old stub returned 0 for the sub-status, and `GetResult` zeroed 0x50 bytes, wiping the caller's `slotInfo` pointer. The dialog never "finished", so the game re-asked. `sceAppUtilSaveDataDataSave` was also a no-op.

### The game's flow (traced)

- **Boot:** `sceIoOpen(savedata0:system.bin)`. If present: a FIXED/LOAD dialog (target slot −1, from a global at `[0x82493EAC]+0x28` that is unset at boot), then `SlotGetParam(255)` and a 0x180-byte read of `system.bin`. At the title: `SlotSearch(existing, 0..20)` (a hit puts the cursor on CONTINUE), then `sceAppUtilSaveDataMount("PCSG00141")` and, on NEW GAME, `Mount("PCSG90131", passcode)`, which is **PSO2 Vita's** title id (the "PSO2 Save Bonus Award" popup if it mounts).
- **Save** (Start the Game → Yes): LIST/SAVE dialog (20 slots, ids 0–19) → SYSTEM_MSG type 2/3 (confirm / overwrite, picked by `slotInfo->isExist`) → SYSTEM_MSG type 5 (progress), during which `sub_8142392e` calls `sceAppUtilSaveDataDataSave` twice: `system.bin` (0x180 bytes, slot 255 "SYSTEM DATA") and `savedata<slot>.bin` (0x8AF14 bytes, mode 1, slot param subtitle `"<name>/<class>Lv<n>/<h>:<mm>"`). It then calls `SubClose` if the sub-dialog is still running → SYSTEM_MSG type 6 (finished) → Finish/Term.
- **Load** (CONTINUE): LIST/LOAD → SYSTEM_MSG 2 → 5 → `sceIoOpen(savedata0:savedata<slot>.bin)` + read → 6.

### Implementation (`recomp/runtime/hle_savedata.c`)

- Data files go to `out/vfs/savedata0/` (the hle_io VFS). Slot params (SceAppUtilSaveDataSlotParam, 0x34C) go to `out/vfs/savedata0/sce_sys/slot<id>.bin`, and a slot exists iff that file exists. `DataSave` writes the files (modes 0 file, 1 file + truncate, 2 directory) and creates or updates the slot (status, sizeKB, modifiedTime). `DataRemove` deletes files and, in mode 0, the slot. `SlotSearch` and `SlotGetParam` read the slot files. `Mount` (another title's save as `savedata1:`) succeeds only if `out/vfs/savedata1/` exists.
- **Dialog:** no UI. Each Init/Continue is answered at once with result OK, button YES (1), sub-status FINISHED. Progress dialogs (PROGRESS_BAR, SYSTEM_MSG type 5) stay RUNNING until `SubClose`. LIST picks the most recently written slot (else the first empty one for SAVE; LOAD/DELETE with nothing to pick → USER_CANCELED). `NOVA_SAVE_SLOT=<id>` forces the slot. `GetResult` fills mode/result/buttonId/slotId and `slotInfo` {isExist, slotParam}. Struct offsets are in the file header.
- **Checked:** new game → save writes `system.bin` (384 B), `savedata0.bin` (569,108 B) and both slot files, and the game goes on to NOW LOADING and the intro. A fresh boot then finds the slot, and CONTINUE loads it into the intro with the created character.
- Not modelled: a real slot chooser/confirmation UI (always YES), and the error-code/no-space paths. The meaning of the FIXED dialog with slot −1 at boot is not understood, but answering OK works.

### Driving the UI headlessly: `NOVA_INPUT`

`present.c` replays a script of timed inputs (in vblanks, 60 Hz), with or without the window (`<vb>:scale` switches the internal resolution like F2, §31): `<vb>:<button>[:<frames>]`, `<from>-<to>/<period>:<button>` (repeat), `<vb>:text=<chars>`, `<vb>:enter` / `<vb>:escape` (for SceIme). Button names: up down left right l r triangle circle cross square start select, and the PS TV extras l2 r2 l3 r3 (§43). Combine it with `NOVA_FBDUMP=<vb,...>` and `tools/ppm2png.py` to see where you are; for a contact sheet, use `ffmpeg -pattern_type glob -i 'f_*.png' -filter_complex "scale=320:-1,tile=4x5" sheet.png`.

**This game confirms with ○ (circle); × is back/cancel.** Timings are vblanks from process start (headless and windowed alike, since the vblank clock is the host's).

**Fastest path from a clean save directory (`rm -rf out/vfs/savedata0`) to the end of character creation and the first save, about 90 s:**

```sh
NOVA_HEADLESS=1 NOVA_AUDIO=0 NOVA_TRACE=1 \
NOVA_INPUT=2600:start,2800:circle,3900-4300/45:circle,4400:down,4460-4640/60:circle,4700:text=Nova,4760:enter,4840:circle,4960:circle,5060:up,5120:circle \
build/full/nova
```

| vblank | input | what happens |
|---|---|---|
| ~2400 | — | title "PRESS START BUTTON" |
| 2600 | start | menu NEW GAME / CONTINUE / OPTION (cursor on NEW GAME with no save) |
| 2800 | ○ | NEW GAME → load → CHARACTER CREATE menu at ~3850 |
| 3900–4300, ○ every 45 | ○ ×9 | steps 1–3 (race/sex, class, base character) with defaults. It stops with the cursor on "Edit Character" (optional). Don't press ○ again or you enter the editor; × there asks "abandon character?" |
| 4400 | ↓ | 4 Select Voice |
| 4460–4640, ○ every 60 | ○ | voice 1 chosen, then 5 Enter Character Name opens SceIme (~4640) |
| 4700 / 4760 | text / enter | name typed, IME closed |
| 4840 | ○ | "Do you want to register this name?" (default Yes) |
| 4960 | ○ | 6 Start the Game → "The character you have designed will be saved. Continue?" **(default No)** |
| 5060 / 5120 | ↑ / ○ | Yes → save dialogs → `out/vfs/savedata0/` written at ~5360 (89 s), NOW LOADING, intro cutscene from ~5900 |

**Analog sticks** (2026-12-17): `lup ldown lleft lright rup rdown rleft rright` are held like buttons, pushed fully (`13000:lup:150`), which is enough to walk the character headlessly.

**Isolated runs** (keep `out/vfs/savedata0` untouched, and run several games at once): paths are cwd-relative, so run from a scratch directory with `rom` and every `out/*` except `vfs` and `logs` symlinked, plus its own `out/vfs/savedata0` (a copy) and `build/`.

**To the tutorial** (§28): CONTINUE on a fresh new-game save, then ○ every 90 vb until about 13000. The first tutorial popup appears at about 12300; close it with × (× every 200 vb from 11000), then gameplay. The NEW GAME recipe above drifted once and ended in the character editor: check the frames.

**CONTINUE with an existing save:** `NOVA_INPUT=2600:start,2800:circle`. The cursor already sits on CONTINUE (don't press ↓), and the save loads at ~2880 (48 s).
- **2026-12-18 (save `lily_Lv5`, the base):** `2800:circle` came too early and the title menu stayed up. What works: `NOVA_INPUT=2600:start,2700:start,3000:circle,3500:circle,3600:lup:300`. The base appears at about 3300 with an announcement box; ○ at 3500 closes it, and `lup` from 3600 walks the character across the bridge (frames 3700–4300). Walking dust is drawn at about 3880–3960 (§34).

**Screenshots of a game that is already running** (for example while the user plays; `screencapture` needs a screen-recording permission this host lacks): attach lldb and read the framebuffers straight from guest memory. `g_mem` is the 4 GiB guest reservation (it was `0x7000000000`). The displayed buffer addresses are in the `fbdump:` log lines (three rotating 960×544 RGBA buffers, e.g. `0x902a0100`, `0x9069c100`, `0x9049e100`). Each attach pauses the game for about 1 s. `lldb -p <pid> --batch -s cmds` with `memory read --force --binary --outfile f.bin --count 2088960 0x70<addr>` then `detach`; then `ffmpeg -f rawvideo -pix_fmt rgba -s 960x544 -i f.bin f.png`.

## 19. Heap corruption from an uninitialised main-module TLS block (2026-12-16)

### Symptoms

Two crashes, both nondeterministic:
- in the tutorial, `FATAL [Aska]: indirect call to 00000000` in the generic thread entry `0x81A23802`, which calls `this->vtbl[2]` (Run) after its start event flag. The object (`0x8A3AF9B4`) was already dead. It matches the `Framework::Thread` wrapper (`Thread.cpp`, `sub_81AF7964` Create → `sub_81AF79DA` Execute, used by `NovaTextureCompressThread` and others), whose Thread part sits at wrapper+4;
- at boot (~38 s, about 1 run in 3 with `NOVA_TRACE=1`), `indirect call to <garbage>` on the main thread in `sub_8187CDB8`. That function is the TaskSystem's callback dispatcher: 16 buckets of `{fn, …, arg}` vectors at `this+0x34`. The buffer it was walking was full of `0xCCCCCCCC`, i.e. freed while it was in use.

### Cause

The producer `sub_8187ACF6` picks its bucket by a **per-thread index kept in an eboot TLS variable** (`__tls_get_addr(&{mod 0, off 4})`, initial value −1). The first use takes the next value of an atomic counter (`0x82471488`). `NOVA_WPROT` (below) showed the main thread and `Aska` workers all writing bucket 0. Their libc TLS structs were distinct, but the index was 0 everywhere, and the counter never moved.

SceLibc's `__tls_get_addr` (LLE, `0xE0008DB4` → `0xE0008C22`) **allocates TLS blocks only for modules ≠ 0. For module 0 (the eboot), it stores `mrc p15 TPIDRURO` as the block address.** So the kernel must initialise the area TPIDRURO points to from the main module's TLS template, for every thread. The template is 16 bytes at `0x8246BF80`: `ffffffff ffffffff 00000000 00000000`. `thread_create` handed out a zeroed page, so every eboot TLS variable started at 0 instead of its initial value. Every thread then shared bucket 0, and the unlocked vector push/swap raced, which corrupted the game heap. Use-after-free crashes like the Aska one follow from that.

### Fix (`hle_kernel.c`, `thread_create`)

- The TLS area is now 0x2000 bytes: `sceKernelGetTLSAddr` slots at `[base, base+0x1000)`, and **TPIDRURO = base+0x1000, initialised with the main module's template** (`g_boot_modules[last].tls_init/filesz`; memsz must fit in 0x1000).
- **Checked:** the counter now advances (0, 1, 2 … one per thread that posts callbacks). Four traced runs to 80 s with button spam: no crash (it was 1 in 3 before). CONTINUE still reaches the in-game scene, and `poc.sh` passes. The tutorial Aska crash itself was not reproduced headlessly (it needs ~400 s of manual play), but it is the same heap corruption.

### Kernel object fixes made along the way (`hle_kernel.c`)

- `sceKernelDeleteEventFlag` and `sceKernelDeleteSema` now **wake waiters with `SCE_KERNEL_ERROR_WAIT_DELETE` (0x80028008)** instead of leaving them blocked forever. The Thread class releases a created-but-never-executed thread by deleting its event flag, and its owner then waits in `sceKernelWaitThreadEnd`. The host structs are kept (a woken waiter still uses them).
- Deletes are type-checked (`ko_del_typed`), so a stale UID can no longer delete an object of another type.
- Sync calls (`WaitSema`, `WaitEventFlag`, `Lock`/`UnlockLwMutex`, deletes) on an unknown UID now log `unknown uid` (first 20 only), since a silently failed lock shows up much later as corruption.

### Debug aids added

- `NOVA_WPROT=addr:len` (`debug.c`) write-protects the host page and logs each faulting write in the range: the thread name and UID, the lifted function (`f_<addr>`) and the libc TLS pointers. The page is re-protected every 1 ms, so this samples writes rather than catching all of them. It is the tool for "which thread touches this object".
- `sceKernelStartThread` records the starting guest call chain and the first argument word (usually `this`). `rt_fatal` prints them for a crash on that thread (`thread … was started from: …`). An indirect call to 0 also dumps the object in r0 and its vtable.

## 20. Aska crash after the tutorial: a vtable in rodata found zeroed (2026-12-16; the `sub_81a280ba` crashes are explained and fixed in §24)

### Symptom (user report, ~430 s, after the tutorial is completed)

`FATAL [Aska]: indirect call to 00000000` in `sub_81a1f276` (called from the thread entry `0x81A23802`). That function is the `Run` of the thread object in the singleton at `[0x8249C570]` (Thread part at +4; started by `sub_81a1f0e4`). It loops forever over three object pointers at `this+0x18/0x1C/0x20` and calls `obj->vtbl[9]` (+0x24) on each, sleeping 8 between passes. `sub_81a1f1dc(i)` returns slots 1–2.

The failing object `0x83D13060` (ASKA_HEAP) had the vtable pointer `0x8246BDBC` (the vtable symbol is 0x8246BDB4, set by the destructors `0x822E9F14`/`0x822E9F50`, whose class derives from the one with vtable 0x8246913C). **In the ELF that vtable holds `822e9f15 822e9f51 822ea095 81a0eb21 …`, but at the crash all 8 dumped words read 0.** So something wrote zeros into the eboot's **read-only** segment 0 (code + rodata). This is not the TLS bug from §19, which had already been fixed.

### Guard added (`boot.c`, `protect_text`)

After loading, every module's first segment (code + rodata) is `mprotect`ed read-only. This is what the Vita does, so no correct code writes there. Only whole 16 KiB host pages are protected. The tail page is included when no other segment shares it, so NovaMRom is protected over 0x81000000–0x8246C000, which covers the vtable. A write there is now fatal at once: `write to read-only guest text/rodata at <addr> (holds <old>) from f_<lifted fn or HLE>`, with the guest call chain and the thread's starter. `NOVA_RO=0` turns this off. **Check:** CONTINUE plus 200 s of ○ spam triggers no fault (the culprit runs later), and `poc.sh` passes. **Next:** reproduce by playing past the end of the tutorial; the fatal line names the writer.

### Related fix: `gmem_free` zeroed the next block

`gmem_free` released a block with `mmap(MAP_FIXED)` over `[base, base+size)`. Blocks are 4 KiB-granular, but arm64 macOS pages are 16 KiB, and the kernel rounds the range out to whole pages, which **zeroed up to 12 KiB at the start of the following block**. Now only whole host pages inside the block are remapped and the edges are memset. The game does not free memory blocks in the first ~150 s, so this did not cause the crash above, but it would corrupt memory once it does.


### Second crash, further in (user report; not reproduced)

`FATAL [main]: indirect call to 00000000` at `0x81A287CC` in `sub_81a280ba`, an Aska framework updater. It takes a float time in s0, checks flags at `this+8` (0x120), and walks arrays of 0x20-byte entries (`this+0x4C/0x54/0x58`, counts at `+0x20/0x28/0x2C`). Each entry has its target object at +8, a u16 index at +0x1C into the table at `this+0x48`, and flags at +0x1E. The loop calls the target's vtbl +0xA4, then +0xB4 (other paths use +0x30, +0xA0 and +0xE0). The "object" was `0x40400000` (the float 3.0), and the entry pointer `r4 = 0x8303FD10` points into the main thread's stack, not the heap. So `this` (`r6 = 0x8BC33C08`, ASKA_HEAP) was dead or corrupt. The read-only guard did not fire. Caller chain: `81a29dee 818ba432 818b709a 818b5c2c 818a6be4 818a0838 818890d4 81b99f88 816b61d4 81876220 81de3380` (TaskSystem). With the first crash, this points to heap corruption or a use-after-free that starts after the tutorial; the cause is still unknown.

**Workaround:** `NOVA_LENIENT=1` turns an indirect call to an address with no lifted function into a no-op that returns 0, and logs `NOVA_LENIENT: skipped …` with the chain (first 200). It is meant only for playing on to a save. The state after a skip is suspect. (`start.sh` set it by default until 2026-12-18. The cause was fixed in §24, and it is opt-in again since §36.)

### Third occurrence: white screen after an in-game cutscene (user log, ~733 s, `NOVA_LENIENT=1`)

Same function and call sites as the second crash (`sub_81a280ba`, `blx` at 0x81A287CC → vtbl +0xA4 and 0x81A287E4 → vtbl +0xB4), but this time **on an `Aska` worker** (chain ends `… 81b99f88 81eca24c 81a1cc48 81a23802`) instead of the main thread (`… 81b99f88 816b61d4 81876220 81de3380`). So the same updater runs as a TaskSystem job on either thread.
- The loop is the `(this+8 & 0x120) == 0x120` path: `count = this+0x28`, `array = this+0x54`, 0x20-byte entries, target object at +8, skipped if `(entry+0x1E & 7) != 0`. Reachable code references `POS_ROOT` and the Framework STL vector/string, so this looks like a model's **animation/motion binding list** (time in s0, a time range at this+0x80/0x84, a loop flag at +0x8F).
- The "targets" are garbage that changes from entry to entry: 0x40400000 (3.0f), 0, 2, 0x7A3C5E91, 0x84DFC710 (its "vtable" is floats 1.0, 1.0, 1.0, 0, …), and **0x83265668, a live Framework job object** (vtable 0x8241F01C, slot 2 = 0x81A1CC49, the job entry in this very chain). The entry array was freed and its memory reused while `count` stayed unchanged: a **use-after-free of the binding array**, not a single bad pointer. It is consistent with the model or its motion being torn down at the end of the cutscene while a job still updates it.
- With `NOVA_LENIENT` the calls are skipped every ~2 ms forever, and the game sits on a white screen (probably the post-cutscene fade or transition, which waits on this update).
- **Next:** log `this` (r6) at the first skip, then rerun with `NOVA_WATCH=<this+0x28>,<this+0x54>` (or `NOVA_WPROT` on the array) to see which thread frees or reallocates it, and whether that is concurrent with the job.

### Kernel UIDs now carry a generation (`boot.c`, 2026-12-16)

The object table had 65,536 slots shared by every kernel object type, handed out round-robin, and the UID was the slot alone. In gameplay the game creates about 10,000 objects in its first ~90 s after loading (event flags, semaphores, lightweight mutexes and conditions, files), so the table wraps after roughly 8–10 minutes. After that, a stale UID (an object the game already deleted) silently resolved to whatever object of the same type took the slot. Waiting on it, signalling it or deleting it then hit an unrelated live object. That is the time range of the §20 crashes (430 s, 733 s).
- A UID is now `UID_BASE + 2 * (gen * 65536 + slot)`, with 8,191 generations (UIDs stay below 0x80000000). Deleting bumps the slot's generation, so a stale UID resolves to nothing: an unknown-id error, as on the Vita.
- **Detector:** every lookup or delete of a stale UID logs `ko: STALE uid … chain: …` (first 50), and `ko: N objects created so far, M live` is logged every 10,000 creations.
- **Checked:** CONTINUE + 150 s of ○ spam headless: no stale use and no `unknown uid`. So it is not proven to be the §20 cause; a long play session past a cutscene will say.
- Project Nativ's Nova port (below) does the same (quarantine + generation in the UID). Its note says Nova creates and deletes "~340 lightweight mutexes and event flags a second".

## 21. Comparison with Project Nativ's Phantasy Star Nova port (2026-12-16)

`github.com/aggc01/phantasy-star-nova-recomp` (branch `psnova`, GPL-2.0) is a fork of Project Nativ, a general Vita static recompiler (Killzone: Mercenary, Uncharted: Golden Abyss and others). Same basic design as ours: ARM → C over a `Cpu` struct, a flat 4 GiB guest space, one host thread per guest thread, SDL3. It is at **0.2.0 Beta on Windows** and claims the full game (players are past the tutorial; its 19 issues are GPU/driver, setup and UX, none a crash like §20). What differs:
- **Much less HLE:** libgxm (`libgxm_es4`, `libgpu_es4`), `libscemp4`/`libsceavplayer`, libc and libfios2 run as **recompiled firmware/module code** (the player supplies `PSVUPDAT.PUP`). Only the kernel/syscall layer, NGS, IO, savedata and dialogs are hand-written, and GXM is *observed* below libgxm. We HLE SceGxm (`hle_gxm.c` + `gxm_vk.cpp`), AvPlayer and all dialogs, which is the biggest surface unique to us.
- **`RECOMP_SCHED=vita`**: strict priorities on 3 run slots, affinity, preemption at import boundaries, and a monitor that evicts a thread that holds a slot for a whole quantum. It is **off by default and not used for Nova** (`packs/PCSG00351/pack.toml` RUN_ENV). It was needed for Unit 13, whose freezes otherwise "turned out to be sync-semantics bugs". So Nova is stable there *without* Vita scheduling: a pure scheduling race is a less likely cause of §20 than an HLE or runtime semantics difference.
- Nova-specific runtime fixes they made that we already have: `sceKernelCancelEventFlag` waking waiters (Aska hangs after the first frame without it), a SceCtrlData of 0x20 bytes (theirs wrote 0x40 and smashed the input thread's stack). They also made precise `DelayThreadCB` sleeps (a frame-rate issue on Windows).
- Their Nova hooks (`hooks.c`) are performance and UX only: job workers and the main thread's barrier spin (`fn_81a7859e`, worker done/active flags at +0x30/+0x32) yield the core; there is no correctness workaround. Checked here: that barrier and the Framework spinlock (`ldrex`/`strex` + `dmb`, release `dmb; str -1; dmb`, e.g. in the job loop `sub_81fe3fd0`) are sound under our lifting (CAS + seq_cst fences).
- Debugging aids worth copying: `RECOMP_CLOCK=fixed` (guest time from the frame count), input record/replay, a stall profiler that prints the most common thread stacks after 150 ms without progress, and an abort handler that prints the last formatted string.

## 22. Rendering: what the Project Nativ port teaches (2026-12-16)

Their GPU path is different from ours: libgxm runs as recompiled code, with a software USSE interpreter as the reference and their own USSE → SPIR-V translator. Its comments still record game-specific facts. Checked against `gxm_vk.cpp`, `hle_gxm.c` and our vendored Vita3K translator:

| Their finding (Nova) | Us | Action |
|---|---|---|
| Weapon trails (ribbons) write their vertices **after** `sceGxmDraw`; drawing at the call gives "huge red/green/black wedges across the screen in fights" | drew at the call | **Patched:** draws are held until EndScene (`NOVA_GXM_DEFER`, on by default), and a wrap of the default-uniform ring draws what is held first (`gxm_backend_flush`) |
| CAST body pass: textures sampled through the **texture buffer**, whose slot→unit layout is the program's `texture_buffer_dependent_sampler` table (order 0 7 5 1 8 - 9 6 2). Slot = unit gave each body part another part's textures (green leg plates) | Vita3K hard-codes slot = unit and never reads that table | **Patched** in `translator/data.cpp` ([nova] patch 3); slot = unit stays the fallback. Not checked: none of the 85 dumped boot shaders has such a table. Dump the CAST shaders with `NOVA_DUMP_GXP=1` in character creation |
| Texture gamma modes must be honoured: without them "cutscene characters came out washed out (a red outfit pink, black suits grey) and the sky's pink glow saturated to magenta" (checked by them against real-Vita frames) | mode stored (word 0 bits 25–26), ignored by the backend | **Patched:** such textures upload as `R8G8B8A8_SRGB`, and the mode is part of the cache key (`NOVA_GXM_SRGB`, on by default). Per-channel modes (R, GR) are approximated as all-RGB |
| Cutscene ground (Fildia) partly in front of the near plane: depth **clamp** painted it over everything; it needs clip | Vulkan clips by default (`depthClampEnable` off) | nothing to do |
| Depth/stencil force-load across scenes is modelled (a scene that force-loads its depth gets the previous contents) | depth never loaded/stored (logged once) | **open**: a GPU depth surface that persists across scenes, plus DF32M_S8 load/store to guest memory |
| A file read into memory that held a freed render target must not be overwritten later by that stale target (their "noisy UI atlas") | no GPU surface cache: surfaces are written back at EndScene, and textures are re-hashed every 64 scenes | not affected now; matters once a surface cache exists. Until then a texture overwritten by a file read can show stale content for up to 64 scenes: a cheap fix is to mark `sceIoRead`/`pread` ranges as written (`V.written`) |
| Text atlases are DXT3/BC2 in Morton block order, glyphs in the 4-bit alpha, colour white (`docs/psnova/text-format.md`) | decoder handles BC2 explicit alpha and Morton over 4×4 blocks | looks right on paper. The white boxes behind HUD text (§14) are still unexplained: check the swizzle the game passes (`1BGR` would force alpha to 1), the skipped mask-update draws and the missing depth load |
| Visibility queries | not imported by Nova | n/a |

The three patches only passed a syntax check (`clang -fsyntax-only`; nothing was built while the user was testing a binary). To use them: `make -f third_party/vita3k.mk` (translator) and then `recomp/build_full.sh` (or `./start.sh --build`). Things to check then: a fight with weapon trails, the CAST body in character creation, cutscene colours against reference footage, and the boot/title frames for regressions (`NOVA_FBDUMP`). `NOVA_GXM_DEFER=0` and `NOVA_GXM_SRGB=0` give the old behaviour for A/B comparison.

**Black textures with twinkling pixels (2026-12-16, fixed; confirmed in game by the user).** Every user log has 16 lines `[vita3k-shader error] Unhandled load using texture buffer with sb mode 0 and lod mode 0`, from about 190 s (first gameplay scene). Vita3K's `smp` only handled texture-buffer loads (the dependent-sampler path above) with lod mode 2 (explicit LOD) and returned *without emitting the sample* for anything else, so the destination register stayed 0: the surface went black, and only lighting/specular terms added later showed, as stray bright pixels. The per-texture switch that emits those loads already passes LOD operands through, so [nova] patch 4 drops the restriction (and passes ddy for gradient mode). None of the 85 dumped boot shaders uses this path (all still translate). The user confirmed the black surfaces now render. The gameplay shaders that use this path are still not dumped (`NOVA_DUMP_GXP=1`); if a surface ever shows another part's texture, the next suspect is the slot→unit table of patch 3.

## 23. The §20 crash, continued: the binding buffer, and a one-run capture (2026-12-16)

**Fourth occurrence** (user, ~691 s, build with generation UIDs): the same `sub_81a280ba` loop on an `Aska` worker right after a cutscene, then a hang. So kernel UID reuse (§20) was not the cause. The junk targets include **0x7A3C5E91, our `__stack_chk_guard` value**, and live engine objects holding kernel UIDs (`83265708: 4001013d 4001013b 824691c4 …`). Earlier (second crash) the entry pointer was `0x8303FD10`, which lies in **`stack:main`**. The memory the loop walks looks like stack frames: canaries, saved registers, float arguments, pointers to local objects.

**The object (static analysis).** `sub_81a26e78` binds a model's motion: it allocates one buffer at `this+0x4C` and carves sub-arrays out of it, `+0x50` (count `+0x24`), **`+0x54` (count `+0x28`, the 0x20-byte entries the crashing loop walks)** and `+0x58` (count `+0x2C`). `sub_81a26cfa` resets the object: if flag `+8 & 0x10`, it calls `sub_81a26c5a` (which presumably frees the buffer), then zeroes `+0x20…+0x7C`. The crash therefore means a job read `this+0x54`/`+0x28` after the buffer behind them was freed and reused (or after `this` itself died). Which thread freed it, and when relative to the job, is the open question.

**One-run capture (built and smoke-tested):**
- **Heap history** (`NOVA_HEAPLOG=1`, `recomp/runtime/heaplog.c`). `lift.py` wraps the game allocator's entry points (`_HEAP_HOOKS`): alloc `0x81A19B9E`/`0x81A197D4`/`0x81A188DA` (heap, size → r0), free `0x81A18DA2` (heap, block = user − 0x20; `block+0` = size + 0x20). Every event goes to a ring (`NOVA_HEAPLOG_EVENTS`, default 2M, 272 MiB virtual) with thread, time and raw return addresses, symbolised only for a report. Rate: ~700k events during the first 8 s of loading, then slow (≈950k by 75 s), so the ring covers minutes of play.
- **Report** (`rt_debug_report`): at the first bad indirect call of each of 4 call sites (with `NOVA_LENIENT`), at every `rt_fatal`, and on `kill -USR1 <pid>` (the guest main thread, registers as of its last import call; for hangs). It prints every register, the guest memory block each pointer register is in (`gmem_name`: `stack:main`, `ASKA_HEAP`, …), 0x60 bytes at each, and, for each pointer and each pointer word in those dumps, the newest heap events covering it: "allocated/FREED at t by thread, chain …". So for the crashing loop it shows `this` (r6), its buffer `[r6+0x4c]`, the array `[r6+0x54]` and who freed them.
- **`start.sh`** saves every run's stderr to `out/logs/nova-<date>-<time>.log` (last 20 kept). `NOVA_DEBUG=1` turns on the crash-hunting set (now `NOVA_HEAPLOG=1`).
- Checked: `poc.sh` PASS; a headless CONTINUE run records events, and SIGUSR1 prints a report that resolves heap blocks to their allocation chains.

## 24. The §20 crash is a stack-pointer imbalance: ARM jump tables were lifted as `return` (2026-12-16, fixed)

**Fifth occurrence** (user log `out/logs/nova-20261216-213542.log`, 613 s, main thread, same `sub_81a280ba` sites 0x81A287CC/0x81A287E4). That run had no `NOVA_DEBUG=1` (no `heaplog:` line), so the report has no heap history. Its registers are still conclusive:
- `sub_81a280ba` sets `fp = (sp + 8) & ~0xF` once at entry and never writes `sp` again. The report has **`fp` (r11) = 0x8303FC30, so `sp` was ≈ 0x8303FC28, but `sp` = 0x8303FC00 at the bad call: 0x28 bytes lower.** Only a callee that returned with a different `sp` can do that.
- The loop's callee-saved registers come back wrong: the entry pointer `r4` = **0x8303FD10**, a slot just above this function's own canary (`fp+0xE0`), and the end pointer `r5` = 0x82459F2C, a module table (the two can never meet, so the loop walks on). The second crash (§20) had **the same r4 = 0x8303FD10**: deterministic, which a heap use-after-free would not be.
- `this` (r6 = 0x8BC6FB18) is intact; its fields (`+0x28` count, `+0x54` array) read 0, i.e. the binder was simply reset. The "garbage targets" of §20/§23 (stack-guard value, floats, stack pointers) are this function's own stack frame read as entries.
- The later report (649 s, lr 0x81A0EB3D, `sub_81a0eb20`, an `equals(a, b)` that compares `a->vtbl[2]()` with `b->vtbl[2]()`) is fallout: it is called with `this` = the loop's local at `fp+0x80`.

**Check added (`runtime.c` `rt_call`, `boot.c` `rt_sp_mismatch`):** every indirect call (`blx rN`, all virtual calls) compares `sp` before and after. A mismatch logs `SP MISMATCH: indirect call to <callee> changed sp A -> B (delta); r4..r7; chain`, once per callee (32 max), and the first one also gets the full debug report. Always on (one compare per indirect call). The direct callees of `sub_81a280ba` (0x81A27930, 0x82026668/734/7E0/890, 0x822EBAF4/D94) were checked by hand and are balanced. If the culprit is called directly from a virtual method, the report names that method; look inside it for the function whose return paths do not restore `sp`.
- Checked: `poc.sh` PASS; headless CONTINUE + 200 s of ○ spam gives no mismatch (the culprit runs later, in gameplay or a cutscene).

**Found** (user log `out/logs/nova-20261216-215828.log`, `NOVA_DEBUG=1`, 613.9 s on an `Aska` worker): `SP MISMATCH: indirect call to 81ad437c changed sp 9773fd10 -> 9773fce8 (-40)`, then the same −40 propagating out through `81a338b7` and `82030365` into `sub_81a280ba`, then the familiar bad calls at 0x81A287CC/E4. `sub_81ad437c` is an **ARM-mode** function (a property getter: `switch (id)` over 55 cases) whose switch is an ARM jump table, `ldr pc, [pc, r1, lsl #2]` followed by absolute words. `lift.py` classified **every** `ldr pc, …` as a return (`is_return`), and the load lifter emitted `return;` for any load into pc. So whenever the switch took a case, the function returned at once, without its epilogue: `push {r4-r9, fp, lr}` + `sub sp, #8` = the 40 bytes. Its callers then restored their callee-saved registers from the wrong slots.

**Fix (`lift.py`):**
- `is_return`: only `ldr pc, [sp], …` (a `pop {pc}`) is a return, and its sp write-back is now applied (it was dropped before).
- `ldr_table`: `ldr pc, [pc, rN, lsl #2]` is a jump table. Its size comes from the guarding `cmp rN, #max` (otherwise it reads until the first case label). Decode follows every case, and it is lifted as `switch (rN) { case i: goto L_…; default: computed jump }`.
- Any other `ldr pc, [...]` is lifted as a computed tail jump (`rt_call(c, ld32(addr)); return;`) instead of a return.
- `--stats` prints `ldr pc sites`: the eboot has **14 ARM jump tables in 12 functions** (0x81A687A0, 0x81A688E8, 0x81AD206C, 0x81AD248C, 0x81AD40E8, 0x81AD437C, 0x81AD619C, 0x81AD6430, 0x81AE3BE4, 0x81AE3CDC, 0x81AE46B0, 0x81AE4804) and no other `ldr pc` form. All 14 were silently wrong before: each returned at its switch with a garbage r0 and, if it had pushed anything, a shifted sp.
- Test: `poc.json` steps `arm_ldr_pc_jump_table_case_*` (the leaf 0x81A687A0, 11 cases including out of range). The spec's `sp` moved to 0x6FFFFFF0 so that `[sp]` (the stack argument) is mapped in the oracle. `poc.sh` PASS; full rebuild; headless CONTINUE + 150 s: boots, loads the save, no `SP MISMATCH`, no lenient skip.
- The `rt_call` sp check stays on (cheap) as a tripwire for any other imbalance.

**Confirmed by the user (2026-12-16):** with the rebuilt binary the game plays past the old crash point and saves.

This also explains the §20/§23 observations: the "use-after-free" junk was this function's own frame, read through a shifted `r4`/`r5`, and it happened right after cutscenes because the animation binding queries those property getters then. Still open, possibly unrelated: the zeroed rodata vtable of the first §20 crash (430 s). `protect_text` would now catch the writer.

## 25. Control-flow audit against Project Nativ's lifter (2026-12-16; completed 2026-12-17)

After §24, their lifter (`recompiler/analyze.py`, `recompiler/recomp.py` on branch `psnova`) was compared with `lift.py` for everything that writes or reads pc. Their ARM jump-table handling is the same as our §24 fix (size from the guarding `cmp`), so the §20 crash could have been found by comparing lifters, though nothing there labels it as a Nova crash fix.

| Their handling | Ours | Status |
|---|---|---|
| ARM `ldr pc, [pc, rN, lsl #2]` tables; `ldr pc, [sp], #N` = return with `sp += N`; other `ldr pc` = computed jump | same since §24 | fixed |
| `ldm`/`pop` with pc = return after the loads and write-back | same | ok |
| `mov pc, rN`, ARM `add pc, pc, rN` switch, Thumb `add pc, rN` | would raise `Unhandled`; `--stats` shows none reachable | ok (not used) |
| Thumb pc-relative `add`/`addw` read `Align(pc, 4)` (a real Killzone bug of theirs) | `adr` aligned; the only other pc read is one `addw r4, pc, #0x1da` at 0x819FBE30 | **fixed 2026-12-17**: that site was right only because its pc is 4-aligned; `lift.py` now applies Align(PC, 4) to Thumb `addw`/`subw rd, pc` (checked against Unicorn at aligned and misaligned pc). `add.w rd, pc, #imm` (T3) is UNPREDICTABLE and left as is (Unicorn/QEMU do not align it; none in the game) |
| Tail branches leave lr alone (a real Nova bug of theirs) | `branch()` drops the lr write of `call()` | ok |
| Direct targets that start no function (veneers, mid-function entries) | `emit_link` extra entries (21,936 veneer calls, 12 other) | ok |
| **Guest `setjmp`/`longjmp`: a host `_setjmp` at each call to the setjmp import, and the longjmp import restores the registers and host-`_longjmp`s there** ("every Lua error crashed: Lua 5.1 raises them with longjmp") | same since 2026-12-16 (below); before, libc's own setjmp/longjmp were lifted as plain functions and a lifted longjmp restored sp/r4–r11 and then *returned to its own caller* | **fixed** (not yet seen firing in game) |

**setjmp/longjmp (fixed 2026-12-16, see the next paragraph; this was the audit's highest priority).** The eboot imports both. `longjmp` has one caller, `sub_81afddc6`, which is Lua 5.1 `luaD_throw` (`L->errorJmp` at +0x70, status at +0xC8). `setjmp` has 3 callers (0x81AFDEE5, 0x81AFE973, 0x81AFEB0F: `luaD_rawrunprotected` and the like), and the game runs Lua scripts (`Script_%s_Doll.lua`, `Widget*.lua`). Any Lua error, including one that a script raises on purpose and catches with `pcall`, therefore continues with another frame's registers. It is a direct call, so the §24 `rt_call` sp tripwire does not see it. Fix, as theirs: in `lift.py`, at each call to the setjmp import, emit a host `_setjmp` into a per-guest-buffer record (r4–r11, sp, lr, d8–d15, fpscr), and HLE `longjmp` to restore them, set r0 = val (1 for 0), and `_longjmp` to the host frame. Their fallback: a longjmp to a buffer with no recorded setjmp calls the original. Until then a cheap detector is an HLE wrapper on the longjmp import that logs every call with the chain.

**setjmp/longjmp fix (2026-12-16).** `lift.py --link` emits `if (_setjmp(*rt_sj_enter(c)) == 0) f_<setjmp stub>(c);` at each direct call (not a tail call) to `SceLibc::setjmp`, so the host frame of the guest's setjmp caller is recorded. The `SceLibc::longjmp` stub thunk runs libc's lifted longjmp, which restores every guest register (sp, r4–r11, lr, d8–d15, fpscr; r0 = val or 1), and then `rt_sj_land`, which host-`_longjmp`s to the recorded frame. There `_setjmp` returns non-zero, the guest setjmp call is skipped, and lifted code continues with the restored registers. This reuses libc's own buffer format, so the runtime never parses the jmp_buf (`runtime/sjlj.c`).
- The records live in a global table keyed by the guest jmp_buf address (4096 slots, 8-way probe, the oldest is evicted), not a per-thread one: a guest fiber can resume on another host thread together with its host stack.
- A record is used only if it belongs to the same `Cpu` and the restored sp equals the sp at the setjmp call. Otherwise longjmp falls back to the old behaviour (return to its caller) and logs `longjmp: no host setjmp frame` with the chain, for the first 16 misses. The first 8 successful jumps are logged (`longjmp #n`), and all of them with NOVA_TRACE.
- Generated sites: 0x81AFDF08, plus the two other callers in chunk_049. Indirect calls to setjmp (none known) get no record and hit the logged fallback.
- **Exercised in game (2026-12-17)** with `NOVA_SJLJ_SELFTEST=N` (or `@S`: the first call after S seconds), in `sjlj.c`: on the Nth `luaD_rawrunprotected` (0x81AFDEE4) it swaps the frame's saved body/ud (`[sp+0xd8]`/`[sp+0xd4]`) for `luaG_runerror` (0x81AFD9DE) and the game's own dummy message "This is a error message." (0x823BD7A8), so lifted guest code raises a real Lua error: runerror → errfunc → luaD_throw → longjmp import → host `_longjmp`. With `=1` (the first protected call, at 0.26 s during boot): `longjmp #1: buf 8303fc88 val 1 -> host setjmp frame`, then the game boots, CONTINUE loads the save, and gameplay renders normally (frame at 90 s checked). With `@70`, no protected call happened in 70–200 s of town play: Lua protected calls are a boot/load-time affair here, which is why no natural longjmp was ever logged.
- Test: `recomp/tests/sjlj_test.c`, now step 5 of `poc.sh`, with mock guest setjmp/longjmp in libc's semantics: 400k throws from deep frames, nested protected calls (pcall in pcall), registers checked at the landing, and the fallback. `poc.sh` PASS. Full rebuild; headless CONTINUE + 150 s: the save loads, no crash, and **no longjmp fired in that window**, so it is not yet exercised by the game. To exercise it, find a Lua error path (a script `error()` caught by `pcall`) and look for `longjmp #1` in the log.

**Static sp-balance check (`tools/cfaudit.py`).** Abstract interpretation of the sp offset over each function's CFG (push/pop, vpush/vpop, `add`/`sub sp, #imm`, write-back loads and stores, jump tables, and no-return calls through veneers: `__stack_chk_fail`, `abort`, `exit`, `longjmp`), checking that every return and every tail branch or jump sees offset 0 and that merges agree. Run on the eboot (≈3 min): **no unbalanced function**. The 840 first flagged were all dead code after a no-return `bl` to the stack-check veneer at 0x81B1DB34. Run on the pre-§24 decoding, it flags the 12 jump-table functions, so it would have found §24 without a game run.

**Audit completed (2026-12-17).** The varargs-frame tracking (`mov ip, sp; push {r0-r3}; push {…, ip, lr}` … `ldm sp, {…, ip, lr}; mov sp, ip`, 3,516 functions) now runs to the end, and an alloca (`mov sp, rN` from an untracked register) makes sp *dynamic* until it is restored from a register holding a known offset (`mov sp, fp`); paths that join with and without the alloca merge to dynamic, keeping the registers both agree on. Results:
- **eboot**: 40,180 functions, **0 unbalanced, 0 unchecked**. Pc reads: only pops, the 14 ARM jump tables, the `addw` above, and `mcrr p14, #0xc, r4, pc, c4` at 0x81FFF61C (a debug-coprocessor write, lifted as unhandled; never reached so far).
- **libc** (1,608 functions): 0 unbalanced; 1 unchecked exit, `longjmp` itself (0x81013DB8 at the module's own base: sp from the mangled jmp_buf, by design; handled by `sjlj.c`).
- **libfios2** (643 functions): 0 unbalanced, 0 unchecked. Its 13 alloca functions (`mov sp, r0/r1`, e.g. 0x81002352, 0x8100CC50, 0x81017566) all end `mov sp, fp; add sp, #k; pop {…, pc}` and now check.
So no other §24-class sp imbalance exists in any lifted module.

## 26. Debug overlay (F1) (2026-12-16)

`present.c` draws an overlay in the top-left corner. F1 cycles it through compact (one line: game FPS / target and internal resolution; the default), detailed (the 4 lines below) and hidden; `NOVA_OVERLAY=0` starts it hidden, `NOVA_OVERLAY=2` detailed. Glyphs are 2 guest pixels per font pixel (12x18 cells at 960x544, times the internal resolution; it was 1 from 2026-12-18 to 2026-12-19, back to 2 for readability). The compact line ends in a small grey hint at half the glyph scale, on the line's baseline, so the menus can be found (`PRESS F1` until 2026-12-19, now `F3: SETTINGS`, §40). It is drawn on the CPU into the presenter's staging copy of the frame, never into guest memory, before the upload, so it scales with the picture. The font is a built-in 5x7 bitmap, upper case only.
- **FPS**: the game's frame rate, as `sceDisplaySetFrameBuf` calls per second (`display_flip_count()`), sampled every 0.5 s, and the frame-rate target in force (`display_fps_target()`: the timing object's `+0xCC`, §30). Next to it: GXM scenes per second (`sceGxmEndScene`, `gxm_scene_count()`).
- **Rendering path**: from `gxm_backend_describe()`. Either the Vulkan backend with deferred or immediate draws, sRGB textures on or off and the surface cache on or off (`NOVA_GXM_DEFER`, `NOVA_GXM_SRGB`, `NOVA_GXM_SURFCACHE`, §27), or the null backend (`NOVA_GXM_BACKEND=0`, or no Vulkan device).
- **Present**: the presentation path (framebuffer copy + Vulkan blit), the guest framebuffer size, the swapchain size and the presenter's rate.
Checked by rendering it offline into a test image; not yet seen in the game window.

## 27. Internal resolution scaling: our backend vs Project Nativ's render scale (2026-12-17; step 1, the surface cache, done: see the end of this section)

**Why it is not a flag in `gxm_vk.cpp`.** Guest memory is the only home of every surface: `scene_begin` uploads the guest colour surface at native size, `scene_end` reads it back into `g_mem`, the presenter (`present.c`, a *separate* Vulkan device) copies the framebuffer out of `g_mem`, and render-to-texture re-decodes guest memory. Rendering at 2x alone would be discarded at every EndScene. The scaling itself is small (colour/depth images ×S; viewport, scissor and region clip ×S; `vinfo.sw/sh` and the Vita3K shaders' existing `finfo.res_multiplier`; depth is per-scene already). What it needs underneath is:
1. a **GPU-resident surface cache**: keep each target's image between scenes, reuse it at BeginScene when guest memory is unchanged, write guest memory at 1x (downscaled) only when something reads it;
2. **render-to-texture from the cache**: a texture over a cached target binds the scaled image (otherwise post-processing reads the 1x copy);
3. **presentation from the cache**: one device shared with the presenter, or a blit of the target at the `sceDisplaySetFrameBuf` address;
4. smaller items: `gl_FragCoord`/texel-fetch reads of targets, the 4096² readback limit, half-pixel seams in UI tuned for 960×544.

**How Project Nativ's port does it** (`github.com/aggc01/phantasy-star-nova-recomp`, branch `psnova`; `docs/runtime.md` "Render scale", `runtime/gfx/gfx_gpu.c`, `guestwatch.c`, `uiscale.c`, `packs/PCSG00351/pack.toml`). `RECOMP_RENDER_SCALE` 1–4 (6 in the UI), F2 cycles it:
- Targets, depth, views and copies live on the GPU at the scale; guest memory stays 1x and is synced **lazily**: downloads point-sample each pixel's block (through a cached 1x copy, `target_lo`), uploads replicate it.
- When to sync comes from **page protection** (`guestwatch.c`): a read watch makes a GPU-only target's pages inaccessible and the first CPU access faults and downloads it; texture pages are write-protected and stamped by a write clock so only touched textures are re-hashed. Host writes into guest memory (`read`/`pread`) are bracketed (`gwatch_write_begin/end`) because the kernel gets `EFAULT` instead of a fault.
- Reads of a target in another format/layout/region use GPU **views**; a read at another texel size fetches the 1x pixel under the sample (`snap_fetch` in their USSE → SPIR-V translator).
- **Nova-specific:** `RECOMP_TARGET_NATIVE=240x136,120x68` keeps the bloom chain at 1x (scaled, "the glow showed as blocky shifted copies beside each light", character creation at 6x). The depth-bias slope factor is scaled with the render scale.
- **UI at 2x+** (`uiscale.c`, `docs/psnova/ui-upscale.md`): HUD and text looked soft, with thin dark frames from bilinear reads half a texel past sprite edges in the atlases. UI textures are upscaled on worker threads (glyph masks: Catmull-Rom + contrast curve; art: xBR-style 2x), options HD / Original / Pixels.
- Also FSR 3.1 below the render scale, widescreen and automatic presets.

| | Project Nativ | us |
|---|---|---|
| surfaces | on the GPU, lazy guest sync | guest memory, round trip every scene |
| sync trigger | mprotect faults | none (textures re-hashed every 64 scenes, `V.written`) |
| render-to-texture | GPU views at scale, `snap_fetch` | re-decoded from guest memory |
| presenter | same GPU device | separate device, reads `g_mem` |

**Plan.** Both projects are GPL (`nova` already is), but their backend sits on SDL's GPU API and their own translator; only `guestwatch.c` (plain C) could be adapted closely. Order: (1) surface cache at 1x with a guestwatch-style sync and a device shared with the presenter, checked frame by frame against the current output (`NOVA_FBDUMP`); (2) scale S with the `240x136`/`120x68` targets kept at 1x and the depth-bias slope scaled; (3) render-to-texture from the scaled images; (4) UI texture handling if 2x looks soft. The cache would also remove the per-scene upload/readback at 1x and is a prerequisite for async scenes and for the open depth force-load item (§22).

**Step 1 done (2026-12-17): surface cache at 1x, render-to-texture from it, raw-byte texture checks** (`gxm_vk.cpp`, `struct Surf`, `surface_view`; `NOVA_GXM_SURFCACHE=0` turns it off). Measured first with `NOVA_PERF=1` (every 5 s: game fps, scenes/s, draws/s and the scene thread's time per second of wall time, by phase), headless, CONTINUE from the user's save into the base (`NOVA_INPUT=2600:start,2800:circle,3200-6000/120:circle,…`):

| per s of wall, in the base | before | after |
|---|---|---|
| game fps (cap 30) | 22–23 | 30 |
| texture decode | ~440 ms (140/s render targets re-decoded after their write-back, 64 MB/s; 120/s periodic re-checks that never found a change, 38 MB/s; 87 ms in the byte-wise FNV) | ~10 ms |
| colour upload at BeginScene | 28 ms | 0 (every scene reuses its image) |
| submit + wait (GPU) | ~210 ms | ~300 ms (more scenes per second) |
| `NOVA_FPS=60` | — | 54–59 fps, submit+wait ~460 ms |

- **Surfaces**: one image per (address, size, format, layout, stride) instead of one per size. A surface is *valid* (its image is its latest contents) from the scene that renders it until another surface overlapping it is rendered or a CPU transfer writes into it (`gxm_backend_mem_written`). A valid surface skips the upload at BeginScene. Images wait in `SHADER_READ_ONLY` after their scene (render pass final layout TRANSFER_SRC → readback → barrier). Write-back to guest memory still happens at every EndScene, so the presenter, `NOVA_FBDUMP` and CPU readers are unchanged.
- **Render-to-texture**: a texture whose address and size are those of a valid cached surface (not the one being rendered), with U8U8U8U8 over a 4-byte surface or U8 over the U8_R one, the same layout (linear with stride = align(w, 8), strided with the same byte stride, or swizzled) and no mip chain, samples a view of the image. Its swizzle becomes the view's component mapping (texel field i is component i of R8G8B8A8/R8, B,G,R,A of the ARGB surfaces' B8G8R8A8), with an sRGB view format for gamma textures (images are MUTABLE_FORMAT). Hits in the base: the 960×544 scene (`90ce0080`), the bloom chain 240×136 (`90ee0040`) and 120×68 (`8fd65290`), and both 512×512 swizzled U8 shadow maps sampled as U8_1RRR (`91ce0040`, `91e50040`), ~2,800 binds/s.
- **Other textures**: when a cached texture is due for a re-check (every 64 scenes, a surface write-back or a transfer over it), a fast 4-lane hash (`fasthash`, ~10 GB/s) of its guest bytes decides whether to decode at all.
- **Checked**: frames at the same points before/after (title, NOW LOADING, base) differ only in what moves (the spinning cube, idle pose, particles); bloom, shadows and UI are the same. Not checked: movies, fights, the field outside the base, character creation, the windowed presenter's frame rate.
- **Next**: async scenes. The GPU wait is now the largest cost (~30% of wall time at 30 fps, ~46% at 60). It needs per-scene resources in flight (stream buffer, descriptor pool, command buffers, readback buffers), write-back and notification writes at completion, and the display queue waiting for the scenes before a flip.

## 28. Rendering fidelity: shadow maps, swizzled targets, mipmaps, cubes, depth load (2026-12-17)

Done by a subagent and spot-checked here (popup frames before/after). Files: `gxm_vk.cpp`, `hle_gxm.c`, plus analog-stick pseudo-buttons in `present.c` (§18). Built with `make -f recomp/full.mk`; no lifter change.

**The white box with dashes (tutorial popup "[Moving and Camera Usage]") is fixed.** Before, its picture showed as a white box with rows of dark dashes; now it shows the screenshot (same save and inputs, old vs new binary). HUD text, banners, name labels and dialogs are clean through the tutorial. The three §22 suspects were ruled out: the text atlases are `0x86000000` (UBC2_ABGR, not a 1BGR swizzle); there were 0 mask-update draws in every run (title, intro, tutorial, base); and there was no depth force-load headless. Two real bugs were found, both in the **shadow map**: a 512×512 colour surface `0x80800000` with a DF32M depth buffer (e.g. colour `91cc0040`, depth `91d00040`).
- **U8_R colour format** (`0x80800000`) was rendered as RGBA8 and read back at 4 bytes per pixel: 1 MiB written into a 256 KiB surface, overrunning into the depth buffer that follows it. It is now an `R8_UNORM` target, with bytes per pixel per format in upload and readback.
- **Swizzled colour surfaces** (SceGxmColorSurface +4 type `0x08000000`) were treated as linear. The game samples the shadow map as a swizzled `U8_1RRR` texture (`0x5000`); read the old way, it decodes to exactly the dashed pattern. Swizzled surfaces are now unswizzled on upload and swizzled on readback. Tiled surfaces are logged once and still drawn as linear.
- Result: character shadows now appear (a blob under each character; before, none or a dotted pattern). Which single change fixed the popup is not isolated: cube maps, mips and the texture defaults below changed in the same build.

**Mipmaps and cube maps.** The game uses many BC1/BC3 textures with 2–11 levels, some linear ARGB textures with mips (character creation), and BC1 cube maps, which were bound as 2D views before. The decoder now follows Vita3K's layout walk (`upload_bound_texture`/`texture_source_size`): all levels and all 6 cube faces (with face alignment). Images have mip levels/layers; cubes are `CUBE_COMPATIBLE` with a CUBE view (and a dummy cube). Samplers: mip filter, LOD bias (field − 31)/8 as in Vita3K, open maxLod, the mag filter as min for linear-strided textures, and `samplerMirrorClampToEdge` when supported. `hle_gxm.c`: texture init now matches GXM (mip field = min(15, count − 1), so 0 → 15 "no chain"; address mode CLAMP; LOD bias 31; before REPEAT and 0), and `GetMipmapCount` returns (field + 1) & 15, 0 for linear-strided. Checked: levels 0–2 of a 512×512 BC1 decode correctly; the shimmer on distant ground is gone. The ground now looks softer at oblique angles (no anisotropic filtering, probably as on the Vita). `NOVA_GXM_MIPS=0` uploads level 0 only.

**Depth/stencil force-load** (§22): a persistent GPU image per depth surface, keyed by `depth_data`/`stencil_data` and size. The attachment is always STORE; a scene with force-load whose surface was rendered before uses a LOAD render-pass variant (pipelines are built against the compatible CLEAR variant), otherwise the surface is cleared to the background depth. Guest memory is not written (nothing reads depth from the CPU or as a texture so far). `NOVA_GXM_DEPTH_LOAD=0` gives the old always-clear behaviour. **Not verified:** no force-load ever happened headless (force-store is set on every scene); the user's windowed runs hit force-load at about 54–260 s.

**Format inventory** (each (format, type, gamma, mips, bias) is logged once as `texture format …`, with `NOT SUPPORTED` when unsupported; colour formats once each). Seen in title, intro, character creation, tutorial and base: BC1/BC2/BC3 swizzled, BC1 cube, U8U8U8U8_ARGB linear (render targets), U8_1RRR swizzled (shadow maps); colour formats U8U8U8U8 ARGB/ABGR and U8_R. The user's older logs show PVRT4BPP (`0x81000000`) at about 410–495 s (field): a PVRTC1 2/4 bpp decoder (PowerVR SDK algorithm) was added; it passed only a synthetic solid-colour test, **not real game data**. P4/P8 are irrelevant (`sceGxmTextureSetPalette` is not imported); F16 not seen.

**Patch 3** (§22, `texture_buffer_dependent_sampler`): still unverified. None of the 198 shaders dumped through the tutorial has a texture buffer; ten fragment shaders have ordinary dependent samplers (one with 8 entries, `d0360b358157cfd4`). The texture-buffer (CAST) shaders probably appear only in the field or with a CAST character.

**Debug additions (`gxm_vk.cpp`):** `NOVA_GXM_VB=from-to` limits `NOVA_GXM_DEBUG` to a vblank window and dumps every scene's surface (`build/scene_vb<vb>_<scene>_<addr>.pam`, U8 targets as grey) and every bound texture's levels (`build/tex_<addr>_<fmt>_<w>x<h>_l<n>.pam`). The draw log lists bound fragment textures and stencil state; the periodic scene line counts mask draws and force-load/store scenes; the first mask-update draw is logged.

**Update (2026-12-19, user report):** the user played through the field and saw none of the rendering problems listed here. So nothing open below is known to show up in play. None of them was confirmed on its own (no log or dump was taken).

**Open (not confirmed on their own):** depth force-load verification (a windowed run into the field) and DF32M load/store to guest memory if anything reads depth; tiled colour surfaces; PVRTC on real data (field, ~410 s); mask-update programs (unused so far); patch 3 needs a field/CAST shader dump.

## 29. Movies: SceAvPlayer on FFmpeg, YUV420 textures (2026-12-17)

Files: `runtime/hle_avplayer.c` (new; the stubs in `hle_sys.c` are gone), `gxm_vk.cpp` (YUV420 textures, CPU-transfer invalidation), `hle_gxm.c`/`gxm.h` (`gxm_backend_mem_written` hook), `full.mk` (links Homebrew `-lavformat -lavcodec -lswresample -lavutil`). Tested standalone first; **confirmed in game by the user (2026-12-17): "movies work great"** (the in-game checks below are done).

**The game's side** (Movie_Init 0x81366F26, all in 0x81366D9C–0x81367FDA):
- `SceAvPlayerInitData` (0x44 bytes): memory callbacks: allocate 0x81366F17 (→ Memory_Alloc(size)), deallocate 0x81366D93, allocateTexture 0x81367E31 (a CDRAM block `MovieTextureMemBlock`, at least 1 MiB-aligned, mapped with `sceGxmMapMemory`) and deallocateTexture 0x81367EBD. File callbacks: open/close are `return_false` (0x81B22475); readOffset 0x81367ED9 is `(obj, buf, u64 pos, len)` and reads through the game's own CRI FS loader (`this+0x2C8`), polling with `sceKernelDelayThreadCB(2000)` and returning len or -1; size 0x81367F7D. Event callback 0x81367FD3 → 0x81367B28. 6 output video buffers, basePriority 0xA0, no autoStart.
- The movie data comes from `NOVA_FileList_Vita_movie.cpk` through those callbacks: the path given to `sceAvPlayerAddSource` (base path 0x82473C64 + name) is never opened by the library.
- Event handler 0x81367B28: on STATE_READY (2) it wants **exactly 2 streams** (anything else sets the error flag `this+0x3C0`, and the movie is skipped). Video info gives width/height (`+0x2D8/+0x2DC`) and duration (ms → a frame count at 30 fps); audio gives channels and rate. It enables both and creates a width×height texture with engine format 0xC940C7, which 0x81A5F66A maps to **GXM 0x90003001 = YUV420P2, YVU_CSC1**. Then `this+0x3C1` = ready.
- Control (0x813677EE, message ids): 0x39 = Start, 0x3A = Pause/Resume, 0x3B = Stop (skip). Per frame (0x81367968): `sceAvPlayerGetVideoData`, and on success `sceGxmTransferCopy` of (w/2)×(1.5h) F32 pixels at a stride of w bytes. The rows overlap, so this is one contiguous copy of the w×h×1.5 NV12 frame plus one row: it reads w bytes past the frame. Update 0x813678C2: `IsActive` = 0 → Stop and `this+0x3C3` = finished.
- MovieAudioThread 0x81367D3E: a SceAudio port of 1024 frames, 48 kHz stereo. While `IsActive`: `GetAudioData` → output that buffer (volume from the game's settings), else 1024 frames of silence. `IsActive` = 0 exits the thread; Close (0x81366D9C) waits for it before `sceAvPlayerClose`.

**Movies:** 20 MP4s in the movie CPK (found by their `ftyp` boxes; the names are in the CPK's TOC). All are H.264 + AAC LC, 48 kHz stereo. One is 854×544 High profile with B-frames (5 s, tagged BT.601 limited/smpte170m); the others are 960×544 Constrained Baseline at 29.97 fps, 5 s to 268 s, untagged.

**Implementation (`hle_avplayer.c`):**
- Per player, a host thread that is a guest thread (`thread_start_host`), so it can call the game's callbacks. FFmpeg reads through a custom `AVIOContext` over readOffset, using a 64 KiB guest buffer. The 5-argument guest call is a local helper (`gcall`), because `rt_guest_call` takes 4.
- Output buffers come from the game's allocators, as the real library does: 6 video buffers through allocateTexture and 4 audio buffers through allocate. They are freed on Close.
- Video is decoded to NV12 (U first) with its width padded to a multiple of 16, repeating the last column. The padded width is reported as the stream and frame width, because the game uses it as the copy stride and GXM linear textures want 8-aligned rows; the 854 movie becomes 864 (about 1 % wider). Frames go into a 48-frame queue (≈1.6 s).
- Audio goes through libswresample to s16 stereo 48 kHz, into a 3 s FIFO, handed out in 1024-frame grains.
- STATE_READY is sent from the decode thread once 4 frames and 0.25 s of audio are buffered. It is also sent before any blocking wait, so a file with long interleave runs cannot stall before Start. An unplayable file still sends READY, with 0 streams, so the game takes its own skip path.
- Clock: wall time since `sceAvPlayerStart`, minus pauses. `GetVideoData` returns the newest frame that is due and drops older ones. `GetAudioData` returns the next grain and catches up by dropping when more than 200 ms behind the clock. `IsActive` turns 0 when demuxing has ended and both queues are drained. Start/Stop/end are logged with frames shown and dropped.
- `NOVA_MOVIES=0` restores the old skip (`sceAvPlayerInit` returns NULL).

**Textures (`gxm_vk.cpp`):** YUV420P2/P3 decode to RGBA on the CPU, LINEAR and LINEAR_STRIDED, with the chroma plane directly after Y. Vita3K uses power-of-two plane offsets when the mip field ≠ 15; not done here, because the game's contiguous copy means tight planes.
- Chroma order: GXM names formats from the most significant end, so YVU is taken as U first (NV12), which matches the AvPlayer output. `NOVA_YUV_SWAP=1` flips it without a rebuild.
- CSC0 and CSC1 both use BT.601 limited range. Which matrix each one really selects is unknown; the game only uses CSC1.
- **CPU transfers now invalidate cached textures**: `sceGxmTransferCopy`/`Downscale` report their destination range (`gxm_backend_mem_written`, with its own mutex because a transfer can come from any thread while the scene thread holds `V.m`). A texture overlapping a newer transfer is re-decoded at its next bind. Before this, a movie texture would have refreshed only on the 64-scene re-check, about once a second.

**Tests** (scratchpad harness: `hle_avplayer.c` linked against a mock runtime whose "game" does what 0x81367B28 / 0x81367968 / MovieAudioThread do, with readOffset over an extracted MP4 plus 2 ms per read):
- Video: 960×544 frames 45 and 120 and the padded 854-wide frame 45 are **bit-identical** (Y and UV) to `ffmpeg -pix_fmt nv12`.
- Audio: 8 s are **bit-identical** to `ffmpeg -f s16le` (384,000 frames). The AAC priming packet (pts −1024, skip side data) is already trimmed by libavcodec.
- Pacing: the 5 s logo plays 150/150 frames and ends by itself, with a 0.5 s pause/resume (22 silent grains = the pause). A 113 s movie skipped at 8 s gives 240 frames, 8.0 s of audio, 0 drops, a maximum timestamp gap of 34 ms, and about 3 MB read (it streams). All 20 movies open and play. An unplayable file gives READY with 0 streams and a clean Close.
- The real `decode_yuv420` source (extracted from `gxm_vk.cpp`) on the game's texture word layout for 0x90003001: **PSNR 50.5 dB** against FFmpeg's BT.601 limited → RGB (the rest is nearest vs. interpolated chroma). With the swap, 14 dB.

**Checked in game (2026-12-17, user):** the boot logos and intro movie play (log lines `sceAvPlayer: … h264 960x544` and `… ended at`/`stopped at`); colours (if faces look blue and skies orange, `NOVA_YUV_SWAP=1`); A/V sync (video runs on the wall clock and audio sits behind the SDL queue, about 50–80 ms); skipping with a button; and that the game's texture really is LINEAR (the `texture format 0x90003000 type 0x60000000` inventory line; anything else is logged `NOT SUPPORTED`).


## 30. Frame rate: the 30 fps cap and `NOVA_FPS` (2026-12-17; 60 fps is the default)

**Resolution is not a cost.** The game renders at the native 960×544; the presenter only does one linear `vkCmdBlitImage` of that frame to the window. Shrinking the output would save next to nothing. The real per-frame costs are the per-scene surface upload/readback through guest memory and the separate presenter device (§27).

**The frame limiter** `sub_81a24692` (called from `sub_81a7756c` in `TaskSystem_Tick`) waits until the vblank counter (0x8249D100) reaches the last frame + `60 / target`, with the target at `+0xCC` of the timing object `*0x82474314` (made by `sub_81a242bc`: target 60, minimum 15 at `+0xD0`). It then stores the vblanks that really elapsed (clamped to `60 / minimum`) at `+0x8C`, `1/n` at `+0x98` and `n / *(*0x82474318)` at `+0xB0`; `sub_81a7756c` publishes `+0xB0 × +0xC8` to 0x8249C258 and `+0x8C` to 0x8249C25C. So the game steps time from measured vblanks, which suggests (unverified) that logic follows real time at other rates.

**The game sets 30 fps itself**: the game init `sub_8178c3e4` stores 30 to `+0xCC` at 0x8178c5f4 (reached at about 0.07 s, before the title). `NOVA_FPS=60` overrides it through a lift-time instruction hook (`_INSN_HOOKS` in `lift.py`, whole-program link only) that calls `rt_target_fps` (`hle_display.c`) right after that store. Values are clamped to 15–60 (60, 30, 20 and 15 divide 60 evenly). The log says `frame-rate target: …`.

**User test (2026-12-17):** no visible difference at first: the game ran at ~23 fps, below even 30, because the GXM backend was the bottleneck (§27, surface cache). With the cache, headless in the base: 30 fps at the default cap, 54–59 at `NOVA_FPS=60`.

**60 is now the default** (`NOVA_FPS=30` or `0` keeps the game's 30). Evidence:
- The user played a whole mission at 60 without visible problems (2026-12-17).
- Static: 40 functions use the timing object. About 20 read the measured step (`+0xB0`, `+0xC8`), and the 10 that read the target `+0xCC` derive a per-frame step from it: `1.0 / target` (`sub_81a301c0`, `sub_81a30224`, `sub_81a30474`, `sub_81a4e58a`, `sub_82092d00`, `sub_82099194`, several choosing between it and the measured `+0xA8`) or `1000000 / target` µs (`sub_81aa38e0`). The engine takes the frame rate as a parameter, and the timing object itself is created with 60 (`sub_81a242bc`). Code that counts frames without any of these cannot be ruled out statically.

**Still to watch:** animation, physics, UI and Lua timing at 60 (anything that counts frames would run 2×), and whether the GPU path holds 60 given twice the scenes per second (F1 overlay).

## 31. Internal resolution: `NOVA_SCALE=2` / `4` (2026-12-17)

Steps 2–3 of the §27 plan, behind a flag (default 1 = unchanged). Files: `gxm_vk.cpp`, `present.c`, new `gxm_vk.h`.

**How it works.**
- Every colour surface image, depth image and colour-less scratch image is S× the guest size (`scale_for`: S unless the size is listed in `NOVA_SCALE_NATIVE=WxH,…` or would exceed 8192). Viewport, scissor/region clip and render area are ×S. The depth-bias slope factor is ×S, because the slope is per pixel. `vinfo.sw/sh` stay the guest size: Vita3K maps viewport-disabled screen coordinates to NDC with them. `finfo.res_multiplier` = S, so `gl_FragCoord` reads (`0xD000`) come back in guest pixels.
- A cached surface has a **mip chain down to the native size**: level log2(S) is w×h. At EndScene, level 0 is box-filtered down one 2:1 blit per level (point sampling for the U8 shadow map). That level is read back to guest memory, at every EndScene as before, so CPU readers, `NOVA_FBDUMP`, swizzled write-back and texture re-decodes all see 1x. An upload from guest memory (surface not valid) goes into that level and is replicated up to level 0 with NEAREST blits.
- **Render-to-texture** binds a view of the whole chain, so minifying passes (the 960×544 → 240×136 → 120×68 bloom chain) can use the native level. On top of this, Vita3K's own `sample_upscaled_surface` path (`texture.cpp`: `surface_lod`, `surface_mask` in the fragment render info, already compiled into every shader) is now fed. Each fragment texture bound from a scaled surface sets its bit in `surface_mask`, and `surface_lod` = log2(S). Blur taps and minified single samples then take the native footprint. `NOVA_SCALE_SURFACE_LOD=0` turns this off.
- **Presentation**: guest memory only has the 1x copy, so the presenter now runs on the backend's device. `present.c` calls `gxm_vk_init_shared` with SDL's instance extensions and a surface callback; the backend picks a queue family that can present and adds `VK_KHR_swapchain`. The backend's first scene waits (up to 5 s) for this. Per vblank the presenter holds the queue lock (`qm`: every submit/present/wait-idle and every change to the surface map or a surface's `valid`/`ready` goes under it) and asks `gxm_vk_display_lookup` for a cached 4-byte linear surface matching the framebuffer (address, size, pitch) whose latest scene has been submitted (`ready`). On a hit, it records a raw `vkCmdCopyImage` of level 0 into its own image (same bytes as guest memory, so ABGR/ARGB behave as before). Its blit to the swapchain is then a separate resource, so later scenes never wait on the swapchain. Other framebuffers still come from guest memory. The F1 overlay is drawn at S× into the corner of that image, over a dark box, and its line 3 says `GPU surface copy`. The log says `presenter: framebuffer … shown from the GXM backend's 1920x1088 image` once.
- Debug: with `NOVA_GXM_VB`, scaled scenes are also dumped at full size (`build/scene_vb<vb>_<scene>_<addr>_x<S>.pam`).

**Checked (2026-12-17).**
- Headless, CONTINUE into the base (`NOVA_INPUT=2600:start,2800:circle,3200-3400/120:circle`, vblank 4800). The 1920×1088 scene is correct (HUD, dialog, characters, sky). Crops against the native copy of the same frame: geometry edges, the weapon, text and ground texture are clearly sharper. The bloom around the bright sky looks the same as at 1x, with **no blocky shifted copies**. Project Nativ needed `240x136,120x68` at 1x for that; here the mip chain and the `surface_lod` path seem to cover it, so `NOVA_SCALE_NATIVE` defaults to empty. It is still available if a scene shows it.
- Windowed, 2x: the shared device comes up, the presenter takes the GPU path from the first frame, and there are no Vulkan errors over 95 s. I could not screenshot it (no screen-capture permission), so the window itself, the overlay box and resizing are **not checked visually**.
- 4x (headless, base): runs without errors at ~20 fps (3840×2176 targets; submit+wait ~570 ms per s).

**Cost** (M1, windowed, base, `NOVA_PERF=1`, 60 fps target):

| | 1x | 2x |
|---|---|---|
| game fps | 42–52 | ~30 |
| scenes/s | ~300–370 | ~205 |
| submit+wait per s of wall | ~400–470 ms | ~500 ms |

At 2x each scene's GPU time is about 2.4 ms, against 1.4 ms at 1x. With synchronous scenes the CPU waits for all of it, so the game holds 30 (`NOVA_FPS=30` is the matching setting) but not 60. **Async scenes** (§27 "Next") are what would buy it back. Cheaper experiments: keep the shadow maps (`512x512`, `256x256`, `128x128`) at 1x through `NOVA_SCALE_NATIVE`.

**Default 2x (2026-12-18).** With async scenes (§32) the 2x cost no longer caps the frame rate, so `NOVA_SCALE` now defaults to 2; `NOVA_SCALE=1` starts at native resolution.

**Runtime switch: F2 (2026-12-18).** F2 switches the internal resolution between 1x and the starting scale (`NOVA_SCALE`, or 2x when started at 1x), from the next scene on. The `NOVA_INPUT` step `<vb>:scale` does the same from a script. How it works:
- `scale_cfg()` reads an atomic, and `gxm_vk_toggle_scale` sets it. Each scene picks its S at BeginScene, so in-flight scenes keep theirs.
- The surface-cache key includes S. A switch therefore makes a new image, which loads from guest memory: that always holds the native write-back. The old image is invalidated by the overlap rule as soon as the new one renders over the same memory. Depth and scratch images were already keyed by S. Old-scale images are not freed; at most one set per scale exists.
- So that the switch works from a 1x start, the presenter now always shares the backend's device (`gxm_vk_init_shared`), and the backend's first scene always waits for it (unless `NOVA_HEADLESS`). At 1x the presenter still copies from guest memory as before; the GPU surface copy is used only above 1x.
- Line 3 of the F1 overlay shows the current scale. The presenter logs every change of the shown image size.

Checked windowed (title/intro, `NOVA_INPUT=600:scale,1000:scale,1400:scale`): new x2 surfaces appear at the switch, the presenter goes from the leftover 960×544 image to the 1920×1088 one within about 0.4 s, and switching back to 1x and up again gives no Vulkan errors. The user has not yet checked it by eye.

**Not done / open:** UI texture upscaling (§27 step 4: not needed so far, the HUD and text are rendered geometry over textures that stay 1x); `gl_FragCoord`-based texel fetches of surfaces other than through `surface_lod`; point sizes and line widths (not seen); presenter frame pacing at 2x; FSR or other filters for the final blit (it stays a linear blit to the window).

## 32. Async scenes (2026-12-18)

The "Next" item of §27/§31. Files: `gxm_vk.cpp` (`struct Slot`, `WriteBack`, `retire_front`, `sync_range`, `gxm_backend_sync`), `hle_gxm.c`, `gxm.h`. `NOVA_GXM_ASYNC=0` (or 1) gives the old synchronous path; 2–4 sets the number of slots (default 3).

**How it works.**
- A ring of 3 **slots**. Each slot has its own command buffers, fence, 256 MiB stream buffer, descriptor pool, readback buffer and list of replaced textures. EndScene records the readback, submits the slot and returns without waiting.
- A slot is **retired** in submission order: its fence is waited, the textures replaced during its scene are destroyed, and its colour surface is written to guest memory (`V.written` is updated then). This happens when the ring comes back to that slot at BeginScene, or earlier when its bytes are needed:
  - `gxm_backend_sync()` retires everything in flight. It is called by the display-queue thread before the game's flip callback (so the presenter, `NOVA_FBDUMP` and the 1x path read finished frames), by `sceGxmFinish`, and before `sceGxmTransferCopy`/`Downscale`.
  - `sync_range(addr, size)` retires up to the last in-flight scene whose write-back overlaps a range the backend is about to read: a colour-surface upload at BeginScene, or a texture's re-check or decode (for a texture not decoded yet, a generous size bound).
- Locks: `ret_m` serialises retirers and is held while a fence is waited; `rm` guards the in-flight list and `V.written` and is only held briefly. GPU-side ordering (cached surfaces, depth, render-to-texture, the presenter's copy at 2x) needs nothing new: everything goes through one queue with full barriers.
- `NOVA_GXM_VB` dumps are decided at EndScene (`WriteBack::dump`/`vb`) and written at retirement. **Not working right:** a 2x headless run with `NOVA_GXM_VB=4870-4874` dumped only one scene (the 512×512 shadow map), with no `_x2` files. **Explained (§34):** the window is in host vblanks, and the first scene in it also writes every texture it binds (`tex_*.pam`, several MB each). That I/O outlasts a 3–5 vblank window. Use a window of about 100 vblanks.

**`sceGxmNotificationWait` does not sync.** In a first version it did, and `Aska::Render` calls it about 7 times per frame (~380/s). Each call drained the GPU, and the scene thread then queued behind it in BeginScene (begin went from 2 to ~280 ms per s), so the gain was halved. Notifications are still written at EndScene. That is safe for what they guard, buffer reuse, because deferred draws copy every input of a scene at EndScene. **Assumption:** the game never reads a render target on the CPU after a notification wait (nothing seen does). If one does, the symptom would be a CPU-side copy that is one scene stale.

**Measured** (M1, base, CONTINUE recipe, `NOVA_PERF=1`, 60 fps target):

| | before (sync) | async |
|---|---|---|
| headless 1x | 35–42 fps, submit+wait ~350–370 ms/s | 57–60 fps, scene-thread GPU wait 150–215 ms/s |
| windowed 1x | 42–52 fps (§31) | 58–60 fps |
| windowed 2x | ~30 fps (§31) | 56–59 fps |
| `NOVA_GXM_ASYNC=0` (same binary) | — | 45–49 fps headless (with a second instance running) |

The display-queue syncs wait ~2–16 ms per second in total. Frames at the movie, title and base points look right (bloom, shadows, UI, movie). The windowed runs had no Vulkan errors; their window was not inspected visually. RSS was ~210 MB headless: the per-slot host-visible buffers only become resident where they are touched.

**Not checked:** fights, the field, character creation and movies at 2x, and the `NOVA_GXM_ASYNC=0` frames against a pre-change binary.

**Next.** The scene thread is now bound by recording (begin + draws ≈ 450–500 ms per s, including the remaining GPU wait when the 3 slots are full). Two options: ~~skip the write-back of surfaces nothing reads on the CPU~~ (tried in §37: slower, dropped), or record draws off the game thread.

**Shadow glitch (user report, 2026-12-18):** see §35 (shadow-map border lines at 2x).


## 33. Colour: the "haze" was the swapchain colour space (2026-12-18, fixed)

**Symptom (user):** in the window, every scene looked hazy: lifted blacks, washed-out colours, much less vivid than footage of the real game. It was there from the start. Frames from `NOVA_FBDUMP` / headless runs did not show it.

**Cause:** `present.c` picked the swapchain format with "the last `B8G8R8A8_UNORM` wins" over the first 32 surface formats. MoltenVK (this host, SDL3 instance extensions only) lists 60 entries: 5 formats × 12 colour spaces. Index 30 is `B8G8R8A8_UNORM` + `VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT` (1000104002), so macOS took the guest's gamma-encoded bytes as *linear* light and encoded them again for the display. **Fix:** prefer `SRGB_NONLINEAR` (B8G8R8A8_UNORM, else R8G8B8A8_UNORM). The log says `presenter: swapchain format 44, colour space 0 (of 60 surface formats)` once. Checked with a probe that lists the surface formats; a windowed launch now logs colour space 0. **The user has not yet confirmed it in game.**

**Ruled out along the way (base, Delta Valiant, save `lily_Lv5`):**
- Texture gamma (§22): `NOVA_GXM_SRGB=0` gives a white sky and a pink outfit, clearly worse; the sRGB textures stay on.
- The post chain per frame: shadow map `91e50040` → scene `90ce0080` (960×544 ARGB, stored dark, mean ≈ 0.08) → `90ee0040` 240×136 (fs `68ad1870…`: 4-tap average, then an exp curve `min(c·exp(k·x+b) − d, w)` with ub `1, e⁻¹, 3.16, 1000`; no hard threshold, output ≈ 1.3× the scene) → 120×68 → 240×136 (4 draws, fs `4ad21e84…`) → 120×68 → composite (fs `11f4f66e…`, scene + blur, mapping from ≈ 7× in the shadows to a shoulder at about 0.3 → 0.9). The glow covers the whole image by design. Nothing there is obviously wrong, but it has not been checked against real hardware output.
- Softness in the window: the presenter blits 960×544 to the window size with linear filtering. `NOVA_SCALE=2` renders at 1920×1088.

**Tooling:** `build/vita3k/gxp2spv -d` now writes the USSE disassembly (`<name>.dsm`) next to the `.spvasm`. The `fs`/`vs` hashes in `NOVA_GXM_DEBUG` draw logs are `fnv()` from `gxm_vk.cpp` (with the `h ^= h >> 29` step), not the FNV-1a used for `out/shaders/<hash>.gxp` file names: hash the files with that `fnv()` to find a draw's shader.

## 34. VFX in the wrong place: a 4X MSAA render target over a full-size surface (2026-12-18, fixed)

**Symptom (user):** some effects are not drawn where they should be on screen, for example the dust when walking, and others.

**What the game does.** Each frame has 3 scenes on the 960×544 scene surface `90ce0080` (shadow map first, bloom and composite after):
1. the opaque scene, with render target 960×544 and no MSAA;
2. **particles**: render target **480×272 with `SCE_GXM_MULTISAMPLE_4X`**, colour surface `90ce0080` (960×544, scale mode NONE), the same depth surface (loaded). The walking dust is one instanced draw: a 4-vertex strip with 3 instances (per-instance stream 0, stride 56: F32 position + F16 parameters; per-vertex stream 1: F16 corner), 128×128 texture, blended, depth tested without writes, viewport `(240 240 136 −136)`;
3. box-shaped volumes (36 indices, 8 vertices, blended); in the walk checked they change no pixel.

With 4X MSAA and a colour surface that is not downscaled, GXM stores the **samples** as pixels: the 960×544 surface is the 480×272 target's 2×2 sample grid. Viewport, region clip and fragment coordinates are in target pixels. The particles are shaded at a quarter of the cost and depth-tested against the full-resolution depth.

**Bug.** The backend sized everything from the colour surface and used the 480×272 viewport as is, so every particle in that scene was drawn at half its coordinates, in the top-left quarter: smaller, and offset towards the screen centre or the top left.

**Fix (`gxm_vk.cpp`).** At BeginScene, a render target with MSAA and a colour surface without `SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE` gets per-axis factors `V.mx`/`V.my` = surface ÷ target (2×2 here). They scale the viewport, the disabled-viewport size, the region clip, the gl_FragCoord multiplier and the depth-bias slope, on top of `NOVA_SCALE`. Rendering stays single-sampled at the full surface size, so particles come out sharper than on hardware, not blurrier. The log says once: `480x272 render target with 4X MSAA over a 960x544 surface: samples stored as pixels`. `NOVA_GXM_MSAA=0` restores the old mapping for A/B. `NOVA_GXM_DEBUG` scene lines now also print the render target (size, scenes, MSAA), the colour scale mode and the valid region.

**Checked** (headless, CONTINUE then walking, `NOVA_GXM_VB=3870-3990`): the pixels changed by the particle scene (scene k+1 minus scene k):

| | changed pixels | bounding box |
|---|---|---|
| fixed | 2793 | x 432–503, y 484–543 (at the character's feet) |
| `NOVA_GXM_MSAA=0` | 765 | x 215–252, y 242–271 (exactly half) |
| fixed, `NOVA_SCALE=2` | 1304 | x 450–491, y 478–523 |

In the fixed frames the dust puff sits behind the sword as it should. Every effect in that particle scene goes through the same path (other walking effects, and probably the fight effects), but only the walk was checked. Fights are not checked.

**Left open.**
- The first box draw of scene 3 inherits the particle scene's 480×272 viewport (it is drawn before the game sets the full one), so it maps to the top-left quarter. It changes no pixel here. It is probably the same on hardware.
- Real MSAA (`ms` samples, resolve) is not modelled. A 2X target over a non-downscaled surface would get factors from the size ratio. The game has not been seen to use one.

## 35. Shadow streaks while walking: the shadow-map border lines at 2x (2026-12-18, fixed; confirmed in the plaza 2026-12-19)

**Symptom (user screen recording, 2x, central plaza):** while walking, long thin dark bands run from the player's feet shadow across the ground to the horizon (and sometimes towards the camera). They come and go from one frame to the next. They look like two parallel lines (the legs) and a wider band.

**Diagnosis.** This is the classic clamp-to-edge smear: shadow content on the edge texels of the shadow map is stretched across everything outside the map.
- The shadow map is `91e50040`: 512×512 U8_R, swizzled. It covers an area round the camera, and in the base the player sits near its bottom-left corner. The ground shader samples it as `U8_1RRR` with **addr 2/2 (CLAMP)** and linear filtering, so the Vita clamps to edge as well, and a border-mode mapping is not the cause.
- The game keeps the edges lit itself. The **last draw of the shadow scene is a `SCE_GXM_PRIMITIVE_LINES` draw** (8 indices, 5 vertices, depth always, white vertex colour: stream 0 starts `0.5 0.5 0 1`, colour `ffffffff`): a 1-texel white border drawn through the edge pixel centres.
- At `NOVA_SCALE=2`, Vulkan/Metal lines are 1 *image* pixel wide, which is half a guest texel. A guest centre `k+0.5` maps to an image pixel boundary, so on at least one side the line lands on the inner image row and the outer row keeps the caster. Level 0 (bound for render-to-texture) and the point-sampled native level both start at that outer row. When a leg or the weapon crosses the map edge, CLAMP then smears it into the streaks. At 1x the line covers the texel exactly, so this should not happen at 1x (not checked).

**Fix (`gxm_vk.cpp`, draw recording).** Metal has no wide lines (`wideLines` is unsupported in MoltenVK). So at S > 1 a LINE_LIST draw without blending or stencil test is recorded S×S times, with the viewport shifted by `i − (S−1)/2`, `j − (S−1)/2` image pixels, and covers the whole guest pixel. `NOVA_GXM_WIDE_LINES=0` turns this off. Lines are rare (this one draw per frame was the only one in the base window logged), so the cost is nil.

**Checked:** it builds, and a headless 2x run into the base shows no Vulkan errors with the scene and character shadows as before. **Confirmed by the user (2026-12-19):** walking in the central plaza no longer shows the streaks. Points (`POINT_LIST`) are not widened. A blended or stencilled line draw at S > 1 is still 1 image pixel wide.

## 36. SceJpeg, and no more stubs or lenient skips by default (2026-12-18)

**Defaults.** `start.sh` no longer exports `NOVA_HLE_STUB=1` or `NOVA_LENIENT=1`. A missing import or an indirect call to an address with no lifted function now stops the game with the full debug report (`rt_fatal`), instead of returning 0 and going on. Both are still available as opt-ins (`=1`).
- Why `NOVA_LENIENT` could go: the dead-object calls it worked round were the ARM jump-table bug, fixed in §24. None of the 20 most recent user logs (2026-12-17/18) has a `NOVA_LENIENT: skipped` line or an `SP MISMATCH`.
- Bug fixed along the way: `rt_hle_missing` only tested whether `NOVA_HLE_STUB` was *set*, so the documented `NOVA_HLE_STUB=0` stubbed as well. It now reads the value, like `NOVA_LENIENT`.
- How to list unimplemented imports: `thunks.c` has a weak `hle_<nid>` default for every import, so `nm -m build/full/nova | grep 'weak external _hle_'` shows those left. The count is **0**. (A grep for `HLE(` alone misses the GXM setters defined with `FB_SET`.)

**SceJpeg (`runtime/hle_jpeg.c`, 6 imports).** Its only user is a JPEG texture loader:
- `sub_81aa02f0` / `sub_81aa03f6` create textures and are called from `sub_81a526de`, an indirect target.
- `sub_81aad770` probes the size: `GetOutputInfo` with mode 3.
- `sub_81a9fee4` → `sub_81aad7ec` decodes. It tries `GetOutputInfo` with mode 0, then mode 3, then with a 1/2, 1/4 or 1/8 downscale bit (0x10/0x20/0x40) if the requested size matches. Then `DecodeMJpegYCbCr` writes planar YCbCr, and one of three colour conversions follows:
  - mode & 0xF == 3: `sceJpegCsc` with format 0 (R,G,B,A bytes), then a swizzle to ARGB by the game;
  - an image of 64–2032 × 64–1088 whose decoded size equals the image size: one `sceJpegMJpegCsc` with format 4 (B,G,R,A) straight into the texture, with the row pitch in pixels as argument 4;
  - otherwise 64-aligned tiles (Y padded with 0, Cb/Cr with 0x80; plane offsets from `info.pitch[0..1]`) and `sceJpegMJpegCsc` per tile.

Argument orders come from these call sites. The decode call differs from vita-headers: `DecodeMJpegYCbCr(jpeg, size, yuv, yuvSize, mode, coefBuf, coefSize)` returns `(w << 16) | h`. `SceJpegOutputInfo.colorSpace` carries the luma sampling `(H << 8) | V` in its low 16 bits, which the game uses for the chroma plane sizes.

The implementation decodes with libavcodec's mjpeg decoder, using `lowres` for the downscale modes. The output is planar and unpadded: Y w×h, then Cb and Cr at ceil(w/H)×ceil(h/V) each. Grayscale is reported as 4:4:4 with Cb = Cr = 0x80. The colour conversion is full-range BT.601 with chroma replicated and alpha 0xFF. Error codes are approximate; the game only tests `< 0`. `GetOutputInfo` decodes the image as well, which is acceptable because textures are rare.

**Test:** `recomp/tests/jpeg_test.sh` (no game data). It needs FFmpeg's CLI and `sips`, because FFmpeg's encoder writes "gray" as 4:4:4. It covers 4:4:4, 4:2:2, 4:2:0, grayscale (1 component), a size that is not a multiple of 16, and 1/2 and 1/8 downscales. It calls the HLE in the loader's order and checks:
- the **YCbCr planes are byte-identical** to FFmpeg's;
- the `MJpegCsc` format-4 and `Csc` format-0 outputs agree;
- RGB is within FFmpeg's conversion (mean error ≤ 0.16; swscale interpolates chroma).

PASS.

**Checked in game (headless, isolated save copy, new defaults):** CONTINUE → base → walking → ○ every 2 s for 230 s. No fatal, no missing import, no skip, no SP mismatch, and the base frame renders normally. **That path never calls SceJpeg**, so the HLE has only been tested offline. To find a JPEG texture in game, run with `NOVA_TRACE=1` and grep the log for `sceJpeg`.

## 37. Deferred write-back with page protection: tried, slower, dropped (2026-12-18)

The "Next" of §32: skip copying each retired colour surface into guest memory until something reads it (Project Nativ's guestwatch idea, §27). Built, measured, and **taken out again**. Eager write-back stays (it is also the simpler and more accurate path).

**What was built.** At retirement, a surface was not written; the slot's readback buffer went to a pending entry (the slot got a spare), the bytes on the partial 16 KiB host pages at both ends were written, and the whole pages in between were `mprotect(PROT_NONE)`. A SIGBUS/SIGSEGV handler landed an entry on the first CPU access, `sync_range` landed it for the backend's own reads, a hook before `read`/`write`/`send`/`recv`/savedata I/O avoided EFAULT, and an older entry landed before a newer write-back over the same bytes.

**What it showed** (base, `lily_Lv5`, headless):
- It worked as designed: all 417 write-backs/s were deferred and every one was overtaken by the next frame's unread. The game never reads its render targets on the CPU in the base. The only CPU accesses were `memmove`s over freed render-target memory on the Aska thread during NOW LOADING (6 surfaces, ~51 s), and `NOVA_FBDUMP`. Frames matched the eager path (0.0–0.5 % of pixels differ, from animation).
- The scene thread's write-back time fell from ~70–89 to ~6 ms per s.
- **But the game got slower**, in interleaved runs: 2x 48.3 fps vs 58.7 (scene-thread CPU 6.7 vs 5.9 ms per frame); 4x 31.9 vs 37.4. Draws and even the texture hash (unchanged code) got ~25–40 % slower. A `sample` profile showed no new hot spot (only `write_part` gone). Not caused by the extra 64 MiB readback buffers (eager with 8 extra: no change). The cause is not identified; the suspect is the protected ranges splitting the 4 GiB guest mapping (`MAP_PRIVATE|MAP_ANON`) and slowing guest memory access in general.
- **Noise:** wall-time phases and fps vary by ±3 fps (≈10 %) between identical runs on this host (`modelcatalogd`, WindowServer, clock scaling), and at the 60 fps cap a lighter scene thread just runs slower. Compare interleaved runs, and use the new `perf: scene thread CPU … ms per frame` line (`CLOCK_THREAD_CPUTIME_ID`, `NOVA_PERF=1`) rather than phase times.

**Kept:** the swizzled write-back now writes a byte range directly (`write_part`: guest offset = Morton index × bpp, power-of-two padding untouched) instead of unswizzling and re-swizzling a full temporary copy. It is byte-identical to the old code (standalone test over 512², 256×128, 100×60, 64×200, linear strides), but not measurably faster. And the scene-thread CPU line in `NOVA_PERF`.

**If revisited:** skip the GPU→buffer copy and the write-back only for surfaces known to be GPU-only (the bloom chain, shadow maps, the 960×544 scene surface: rendered and sampled, never read by the CPU), without page protection, falling back to eager on any `sync_range`/transfer hit; or move the write-back memcpy off the scene thread.

## 38. English text from the Project Nativ fork's localization, over the Arks-Layer copy (2026-12-18)

**Goal:** a better in-game English than the Arks-Layer fan translation this copy carries, without committing any game data.
Movies are out of scope (the user cares about in-game text).

**What this copy is.** The 1.05 eboot is official: `out/patch.elf` is `abb45e17…`, the hash the fork's `pack.toml` gives
for 1.05. `NOVA_FileList_Vita.cpk` (base) is the official one (`ad85c330…`). The fan translation lives only in
`NOVA_FileList_Vita_patch.cpk` (`50c733ec…`, official `ddd82122…`) and `NOVA_FileList_Vita_movie.cpk` (re-encoded with
two-line Japanese + English subtitles). The "English patch [DEBUG BUILD]" title text came from the patch CPK.

**The fork's localization** (`aggc01/phantasy-star-nova-recomp`, branch `psnova`, `packs/PCSG00351/english/`, GPL-2.0;
read at commit `19e4da4`). No game files: recipes keyed by the SHA-256 of the original entry they apply to. English text
for ~24,500 messages (`text/messages.json`, started from Arks-Layer's translation, revised and extended), drawing recipes
for the UI art (`text/textures.json`), name tables. Each English word is drawn as a glyph picture (Noto Sans
ExtraCondensed Medium, SIL OFL) into the game's RMD message format; a line wider than the original layout is drawn
smaller. Their runtime swaps files from `lang/<code>/` over app0 (`runtime/core/io.c`); English needs no code hooks
(their text hooks are for Arabic right-to-left).

**Used here, text only** (`tools/localize_en.sh <fork checkout>`, ~4.5 min on the M1):
1. `text/fan_restore.py` rebuilds an official-like 1.05 patch archive from the fan one plus the base game. On this copy:
   17,158 entries put back, 5,878 of 8,133 official entries byte-exact, 2,246 fan messages kept only as layout templates
   (the English rewrites them). **Losses from a fan copy:** 8 messages the English does not rewrite show the base game's
   older Japanese (`msg_50089 50131 50138 50194 820328–820331`), and `tex_nova_ui_common.aif` is gone (the fan patch
   deleted it; the fork warns some screens can show noise).
2. `build_text.py --allow-missing-textures` writes `out/lang/en/NOVA_FileList_Vita_patch.cpk` (881 MB: 27,864
   entries, 19,726 replaced, 4,831 added; 87 UI textures redrawn). Needs Pillow, NumPy and OpenCV (inpainting the
   Japanese lettering) in `venv/`. It wants Windows' Segoe UI Bold for one fallback glyph path: the script points
   `WINDIR` at a folder where Arial Bold stands in for it.
3. The movie step (`build_movies.py`: OpenCV erasing + x264 re-encode) is **not** run; the fan's movie CPK is used as is.

**Runtime** (`hle_io.c`): `out/lang/<code>/` is a third, topmost app0 layer, for files and merged directory listings.
`NOVA_LANG` picks the code; unset, `en` is used when `out/lang/en/` exists; `NOVA_LANG=original` plays the copy's own
files (the Arks-Layer text).

**Checked headless (isolated run, copy of the `lily_Lv5` save):** the overlay is logged at boot, the loading tip and
the base HUD (area name "Delta Valiant Exploration Base", "Storage", NPC names) are the fork's English in its font; the
save loads into the base (frame 3700). Not yet checked: dialogue boxes, menus deep in the game, and the screens the
missing UI texture affects.


## 39. Anisotropic filtering, on by default (2026-12-19)

`gxm_vk.cpp`: the device enables `samplerAnisotropy` when the GPU has it (MoltenVK on M1: max 16), and `sampler_for` sets `maxAnisotropy` on every sampler whose min filter is linear. Point-sampled textures (exact-texel lookups) are left alone; screen-aligned reads (bloom chain, composite, 2D/HUD) have an isotropic footprint, so it changes nothing there. `NOVA_ANISO=0` (or 1) turns it off, 2/4/8 cap it; the level is logged at boot (`gxm_vk: anisotropic filtering on (16x)`).

**Checked** (headless, 2x, save `lily_Lv5`, `NOVA_INPUT=2600:start,2700:start,3000:circle,3500:circle,3600:lup:300`, `NOVA_FBDUMP=3450,3800,4100`, off vs 16x, run one after the other):
- Picture: ground and stone stairs seen at a low angle in the base keep their texture detail into the distance instead of blurring; HUD, name labels, bloom and characters look the same. No Vulkan errors.
- Cost: none measurable. Base, 60 fps target, `NOVA_PERF=1`: off 58.6–59.4 fps, GPU wait 226–228 ms/s; 16x 56.1–58.3 fps, GPU wait 199–227 ms/s (run-to-run noise is of that order).
- At `NOVA_SCALE=4`, same walk: off 54.7–55.7 fps, GPU wait 264–275 ms/s; 16x 54.6–57.7 fps (one 46.4 window), GPU wait 239–312 ms/s. At most ~10% more GPU time, and the frame rate holds. (4x itself now runs at ~55 fps headless on the M1, against ~20 before async scenes, §31.)
- Not checked: the field, fights, character creation, movies (YUV textures use linear filtering but are screen-aligned).

## 40. Settings menu (F3, Dear ImGui) and the settings file (2026-12-19)

**What.** F3 opens a Dear ImGui window (`menu.cpp`; ImGui v1.93.1, MIT, fetched by `third_party/fetch_deps.sh`, built by `recomp/full.mk`) over the game picture. Save writes `out/settings.env` (`settings.c`): one `NOVA_*=value` per line, read at the top of `main()` before anything reads the environment, so every option the menu cannot change live still comes from the file at the next launch. A variable set in the environment at launch wins over the file (the menu marks it `(env)`). Save replaces its own keys in place and keeps any other line.

**Drawing.** The presenter clears and blits into the swapchain image as before; with the menu open, one render pass (load, store, `TRANSFER_DST` → `PRESENT_SRC`) then draws ImGui (`menu_record`, inside the presenter's queue lock, which also covers ImGui's font-atlas upload on the shared queue). Image views and framebuffers follow the swapchain (`menu_swapchain_release` / `menu_swapchain` in `create_swapchain`). ImGui is initialised on the first F3, so a run that never opens the menu does not touch it. While the pointer is over the menu, mouse buttons do not reach the game's touch panel; the keyboard and gamepad still drive the game.

**Live settings** (all take effect at once or from the next GXM scene):
- Internal resolution 1x/2x/4x (`gxm_vk_set_scale`; F2 then toggles between 1x and the last higher value). Needs the presenter on the backend's device.
- Frame rate 60/30: written straight into the timing object's target (`+0xCC`, §30), which the limiter reads every frame (`display_set_fps_target`).
- Overlay mode (F1), fullscreen (also Cmd+F, `NOVA_FULLSCREEN=1` at start), master volume (`SDL_SetAudioDeviceGain`, new `NOVA_VOLUME`), movies on/off (from the next `sceAvPlayerInit`).
- Anisotropic filtering off/2/4/8/16: the device now always enables `samplerAnisotropy` when it exists, and the level is part of the sampler cache key, so a change makes new samplers while scenes in flight keep the old ones.
- Deferred draws (latched at BeginScene, so a scene is never split), wide lines (§35), depth force-load (§28): `gxm_vk_get_option` / `gxm_vk_set_option`, atomics that start from their `NOVA_*` variable.

**After restart only** (written to the file): mipmaps, sRGB textures, surface cache, scenes in flight, text language. They shape the texture and surface caches, or files mounted at boot.

**Checked (windowed runs, scripted with the new `NOVA_INPUT` steps `<vb>:menu` and `<vb>:fullscreen`):** the menu opens and closes repeatedly, survives F2-style resolution switches and fullscreen on/off (swapchain recreated) while open, with no Vulkan error or crash. `settings.c` unit-tested on a hand-written file: `export`, spaces round `=`, quotes, a duplicate key (the later wins), the environment winning, in-place save keeping comments and other keys, a fresh file. A launch with `NOVA_ANISO=4` in the file logs `anisotropic filtering on (4x)`. **Not checked:** clicking each control in the menu, and how it looks; there is no screenshot path for the swapchain image (`screencapture` lacks permission here).

## 41. Performance at 4x: where the GPU time goes (2026-12-19)

User report: standing still in the plaza, 4x does not hold 60 fps, and 2x is not a locked 60 either. Measured headless in the base (save `lily_Lv5`, `NOVA_INPUT=2600:start,2700:start,3000:circle,3500:circle`, standing still), M1.

**New in `NOVA_PERF=1`:** GPU timestamps per scene (a query pool of 3 per slot: start of the upload buffer, end of the render pass, end of the scene; read at retirement). Lines `GPU busy … ms per frame` (union of the scenes' spans) and `GPU by target:` (per colour surface: GPU ms per scene, of which end-of-scene work, i.e. the mip-chain blits and readback, and draws per scene). The scene-thread line also prints the game's live frame-rate target.

**Findings.**
- 4x runs at exactly 30 fps with the game's target still 60: the GPU needs ~17 ms per frame, just over the 16.7 ms budget, and a late frame waits for the next vblank. 4 scenes in flight (`NOVA_GXM_ASYNC=4`) changes nothing: it is GPU throughput.
- Per frame at 4x, two 960×544 scenes are nearly all of it: the main 3D scene `90ce0080` (~177 draws) 9.2–9.5 ms, and the final composite into the rotating display buffer (`902a0100`/`9049e100`/`9069c100`, 72 draws: one full-screen post pass sampling the scene and the 120×68 bloom, then HUD sprites) 5.5–5.8 ms. Shadow map and bloom chain: ~1 ms together.
- GPU ms per scene by scale: main scene 5.3 (1x) / 7.5 (2x) / 9.5 (4x); composite 0.95 / 2.5 / 5.8. The composite scales with pixels (fill-bound). The main scene barely does, so its cost is mostly per draw or per vertex, or the GPU clock is lower at light load (Apple GPUs clock down; at 1x the GPU is only ~42% busy), which makes the 1x per-scene numbers unreliable.
- At every scale the scene thread waits ~300 ms per second on fences while the GPU is idle 40–60% of the time. Frames are a game-logic phase (GPU mostly idle) and then a render phase where CPU and GPU take turns; the ring of slots cannot fill the logic phase with GPU work.
- Draw sizes in the main scene are ordinary (a few hundred to ~10,000 indices, one instance); nothing in the per-draw recording would split the Metal render pass.

**Changes kept.**
- **Surfaces no longer lose Metal's lossless compression:** cached colour surfaces were created with `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` alone, which MoltenVK turns into Metal's pixel-format-view usage. They now pass a `VkImageFormatListCreateInfo` with only the format and its sRGB twin (the only reinterpretation `surface_view` makes). End-of-scene work at 4x: main scene 0.93 → 0.37 ms, composite 0.95 → 0.49 ms; GPU per frame 16.9 → 16.1 ms. `NOVA_GXM_MUTABLE=0` drops the flag entirely (gamma textures over a surface are then decoded from guest memory). Not enough alone to reach 60 at 4x.
- **Depth/stencil is stored only for surfaces some scene force-loads** (`depth_wanted`; `DONT_CARE` otherwise; nothing else reads depth, §28). The base never force-loads, so every depth store is skipped. No measurable change on the M1 (the GPU evidently handles those stores cheaply); kept as it is correct and saves bandwidth.

**Not a cause:** the display queue's `gxm_backend_sync` (other threads wait ~9 ms per second in total); the game's frame-rate target (stays 60).

**Next options for 4x at 60.** The GPU must come down to roughly 11–12 ms per frame at 4x, about 30% less, because the GPU cannot be kept busy through the game-logic phase. Candidates: (1) the translated shaders of the main scene and the composite's full-screen pass (investigated in §42: the f16 pack emulation was half the GPU time) (inspect the SPIR-V of the hottest ones for avoidable work: uniform reads through SSBOs, f16 pack/unpack emulation, the `surface_lod` path); (2) the composite's full-screen post pass at 4x; (3) frame structure: start the GPU earlier in the frame. 3x (between 2x and 4x, ~56% of 4x's pixels) needs a non-power-of-two mip chain and was set aside by the user.

## 42. Translated shader cost: the f16 pack emulation (2026-12-19)

Follow-up to §41, option (1). Same setup: base, save `lily_Lv5` (copied into a scratch run directory so the live save stays untouched), standing still, `NOVA_SCALE=4`, `NOVA_PERF=1`, headless, M1. Readings at ~100 s; run to run noise is about ±0.5 ms per scene.

**Tooling (new, env-gated):**
- `NOVA_GXM_SPV=<dir>` writes every shader module as the backend creates it, with that draw's hints: `<dir>/<gxp fnv>_<key>.spv`. The `<gxp fnv>` is the `vs`/`fs` hash printed by `NOVA_GXM_DEBUG`, so a draw log line leads straight to its SPIR-V (`spirv-dis`).
- `NOVA_GXM_FS_SPV=<file.spv>` replaces every fragment shader with that module (entry `main_fs`, `out_color` at location 0). It is an experiment for bounding cost: a constant-colour shader shows what all fragment work costs together.
- `NOVA_SHADER_FASTPACK=0|1|2` (`FeatureState::nova_f16_pack`, set by `gxm_vk.cpp` and `gxp2spv`; translator `usse_utilities.cpp`, PATCHES.md item 5): a lighter `pack2xF16`, see below. Default 2 since the user's in-game check.

**What the hot shaders contain.** In the main scene, 22 of ~117 draws use fs `07702cf0725b7fa3`, 17 use `fbe70cfa…` and 10 use `818748cc…`. The composite's full-screen pass uses fs `11f4f66e0bfe880c`. USSE keeps most fragment values in f16 registers, and the translator stores them as packed halves in f32 bit patterns. Every f16 instruction becomes unpack → op → `pack2xF16`: `07702cf…` makes 18 pack and 28 unpack calls for a handful of real multiplies and FMAs, and `11f4f66e…` makes 20 and 34. `pack2xF16` is not a plain conversion. It reproduces the Vita's edge cases on the integer bits (a finite overflow gives ±65504, a NaN gives 0x7FFF with its sign): about 15 integer ops and selects on a uvec2 per call. Other overheads seen but not measured on their own: the `surface_lod` path (an LOD query, derivatives and a 4-tap average for each sample of a scaled surface; the composite does this for both its textures), and skinned vertex shaders reading bone matrices through the byte-addressed `fetchMemory` emulation (71 calls per vertex in `8e7c51d4…`, each two SSBO loads plus division and shift work).

**Measurements (GPU ms per frame; main scene `90ce0080`, composite `902a0100`/…):**

| run | GPU/frame | main scene | composite | game fps |
|---|---|---|---|---|
| baseline | 16.3 | 8.6 | 6.2 | 30 |
| `NOVA_SCALE_SURFACE_LOD=0` | 15.7 | 8.7 | 5.5 | 30 |
| `NOVA_SHADER_FASTPACK=1` (plain `packHalf2x16`) | 8.8 | 3.9 | 3.3 | ~58 |
| `NOVA_SHADER_FASTPACK=2` (clamp to ±65504, then convert) | 9.4 | 4.4 | 3.4 | 56.5 |
| `NOVA_GXM_FS_SPV=` constant colour (bound only, wrong image) | 5.4 | 2.5 | 1.2 | – |

- Fragment work is about two thirds of the GPU time at 4x, and the pack fix-ups alone are about half of the GPU time. This also explains §41's puzzle that the main scene "barely scales with pixels": it was ALU-bound on the pack emulation.
- `surface_lod` is worth only ~0.6 ms on the composite.
- **Fidelity of mode 2:** frames at vblanks 5000 and 5200 against a baseline run: 94% of pixels within 2/255 (mean abs difference ~1/255). The larger differences are on the animated cube, the idle character and particles, which move between runs anyway. By eye the frames are the same. Mode 2 keeps the finite-overflow rule (±65504). It differs from the Vita only for NaN inputs (FClamp of a NaN is undefined) and for values in [65520, 65536), which give 65504 instead of infinity. Mode 1 gives infinity on any overflow.

**Status:** the user checked mode 2 in game (2026-12-19, "works fine") and it is now **the default**. `NOVA_SHADER_FASTPACK=0` restores the exact emulation. The F3 menu offers it as "Shader half floats" under "After restart" (shaders are translated once and cached for the run). At the same time **F1 and F2 were removed**: the overlay mode and the internal resolution are set from the F3 menu, and F3 is the only function key. The `NOVA_INPUT` `scale` step still toggles the resolution in scripted runs. Next: the remaining ~4 ms between mode 2 and the constant-colour bound: drop pack/unpack round trips between instructions altogether (keep f16 registers as f32 inside a shader and round only where a value leaves it, a translator change with precision consequences), then `surface_lod` and the vertex `fetchMemory` path.

**Depth stores revisited (2026-12-19).** The user saw an animation that looked changed and asked whether §41's selective depth store could be the cause, and whether depth matters for performance now. With the selective store, the *first* force-load of each depth surface found nothing stored and cleared, so an effect that force-loads rarely or on a new depth buffer would always be drawn wrong. The cost, measured at 4x with the fast pack, storing every scene's depth (`NOVA_GXM_DEPTH_STORE=1` then): 9.3 ms of GPU per frame against 9.2, which is noise. **Every scene stores depth again by default**; `NOVA_GXM_DEPTH_STORE=0` keeps the selective mode. The base still never force-loads (no trace line), so the animation is not explained yet: it depends on where it plays. The A/B switches are `NOVA_GXM_DEPTH_STORE=0` / `NOVA_GXM_DEPTH_LOAD=0`, `NOVA_SHADER_FASTPACK=0` and `NOVA_GXM_MUTABLE=0` (§41).

## 43. Input: L/R also moved the item cursor and used items; the PS TV buttons (2026-12-19, fixed)

User report: R uses an item but is also the special-attack modifier, and L recentres the camera but also browses the items. A handheld Vita does not do this.

**Cause.** Nova reads the pad twice per frame. `Pad_Read` (`0x81b1c958`, `sceCtrlPeekBufferPositive`) feeds the game's actions: L (`0x100`) is lock-on / camera, R (`0x200`) the attack modifier. `fn_815920de` calls `sceCtrlReadBufferPositive2(0, buf, 1)` and takes `0x100`, `0x200`, `2` and `4` from the word it loads at `0x81592122`. In the "2" reads those bits are a PS TV pad's **L2, R2, L3, R3**, and L1/R1 are `0x400`/`0x800`. That read is Nova's PS TV control: L2 shows the Subpalette's item cursor and steps it down the slots, R2 presses the slot under it (pressed: message 0x256, the slot lights; released: 0x257, the item is used; HUD task `fn_8192bed2`), L3 switches the radar between the area map and the close-up, R3 the Normal / over-the-shoulder view. On a handheld none of these bits are ever set, so the Subpalette is used only by touch. Our HLE answered both reads with the same word, L/R as `0x100`/`0x200`, so every L also stepped the cursor and every R also used an item.

Found by comparing with the aggc01 fork (`packs/PCSG00351/hooks.c`, its "issue 10" and "controls phase 1–2" notes). The fork patches the loaded word with an instruction hook and adds its own layouts on top (a shoulder-held layer that uses the ten slots directly through `r8` at `0x8192bf48`, keyboard slot keys, a separate item-cursor key). We fix the HLE instead, which needs no hook and plays like a PS TV:

- `InputState.ext` (`input.h`) holds the PS TV extras in the "2" read's bits. `ctrl_fill` in `hle_sys.c` gives `sceCtrlReadBufferPositive2` L/R as `0x400`/`0x800` plus `ext`. `sceCtrlPeekBufferPositive` is unchanged.
- `present.c`: gamepad triggers (pressed past half, released below a quarter) are L2/R2, the stick clicks L3/R3; keys E/R are L2/R2 and C/V are L3/R3. `NOVA_INPUT` takes `l2 r2 l3 r3`.

**Checked** (headless, save `lily_Lv5`, `NOVA_INPUT=2600:start,2700:start,3000:circle,3500:circle,3700:l:30,3900:l2,4000:l2,4300:l3`, `NOVA_FBDUMP=3690,3720,3960,4060,4280,4340`): with L held, no cursor on the Subpalette. The first L2 puts it on slot 1, the second moves it to slot 2. The save is unchanged and `poc.sh` passes. **Not checked:** R2 (using an item), L3 / R3 in a field (the base shows no radar), and play on a real gamepad.

**Possible next step:** direct slot buttons like the fork's layer (no cursor stepping), and rear touch: `Touch_Read` (`0x81a25044`) reads the rear panel when its device flag says so, and `sceTouchPeek` never reports rear touches.

