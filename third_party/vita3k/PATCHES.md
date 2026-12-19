# Vendored Vita3K shader translator

Source: https://github.com/Vita3K/Vita3K at commit `e59932a919c0ef7b792cca783336acf54e64aed0`
(2026-12-16). License: GPL-2.0-or-later (`COPYING.txt` and the file headers). Any binary linking this code is under the GPL.

Copied subset (unchanged unless listed below):
- `shader/`: the whole module (USSE decoder, analyzer, USSE -> SPIR-V translator). CMakeLists removed.
- `gxm/`: `include/` + `src/` (GXM types, GXP parameter helpers, texture/format tables).
- `features/include/`: `FeatureState`.
- `util/include/util/`: only `align.h float_to_half.h function_info.h overloaded.h types.h warning.h`.
- `renderer/src/texture/astc_formats.inc`: included by `gxm/src/textures.cpp`.

Nova additions (not from Vita3K):
- `shim/util/log.h`, `shim/log.cpp`: replace Vita3K's spdlog/boost logger (fmt to stderr,
  level from `NOVA_SHADER_LOG`, 0 trace .. 5 critical, default 3). They also provide `<cassert>`
  which Vita3K's `log.h` pulled in transitively.
- `shim/util/fs.h`: `std::filesystem` + the `fs_utils::utf8_to_path/read_data` the module uses.

Patches to Vita3K files (each marked `[nova]` in the source):
1. `shader/src/spirv_recompiler.cpp`: `spirv_glsl.hpp` include and the body of
   `convert_spirv_to_glsl` under `#ifndef NOVA_NO_SPIRV_CROSS` (SPIRV-Cross is only needed for
   the OpenGL GLSL target; we use `Target::SpirVVulkan`).
2. `shader/src/spirv_recompiler.cpp`: explicit `#include <SPIRV/GLSL.std.450.h>` (Vita3K got it
   through `spirv_glsl.hpp`).
3. `shader/src/translator/data.cpp` (texture-buffer loads): the texture unit of a texture-buffer slot comes from
   the program's `texture_buffer_dependent_sampler` table (`resource_index_layout_offset` = unit × 4, `sa_offset` =
   the buffer word), not slot k = unit k. The game's CAST body pass samples eight textures in table order
   0 7 5 1 8 - 9 6 2 (found by the Project Nativ port). Slot = unit remains the fallback. (2026-12-16, not yet
   checked on a dumped CAST shader.)
4. `shader/src/translator/texture.cpp` (`smp`, texture-buffer loads): accept every lod mode, not only mode 2 (explicit
   LOD), and pass the ddy operand for mode 3. The game's gameplay shaders sample through the texture buffer with implicit
   LOD (mode 0); Vita3K logged "Unhandled load using texture buffer with sb mode 0 and lod mode 0" and skipped the sample,
   leaving the destination at 0 (black surfaces with stray lit pixels). (2026-12-16, confirmed in game.)
5. `shader/src/usse_utilities.cpp` (`make_f16_pack_func`) and `features/include/features/state.h` (new field
   `nova_f16_pack`): 0 is Vita3K's exact bit-level emulation; 1 packs with a plain `packHalf2x16`; 2 clamps to ±65504
   first (keeps the Vita's finite-overflow rule, not its NaN pattern). The runtime and `gxp2spv` set it from
   `NOVA_SHADER_FASTPACK`, default 2: it halves the GPU time at 4x (RESEARCH.md §42). (2026-12-19.)

Dependencies, fetched by `third_party/fetch_deps.sh` at Vita3K's submodule pins:
glslang `fc9889c8` (SPIRV builder + disassembler only) and fmt `1be298e1`.

Used by the runtime's Vulkan GXM backend (`recomp/runtime/gxm_vk.cpp`), which `recomp/full.mk` links into
`build/full/nova`: that binary is therefore under the GPL as well (GPLv3 as built, see the top-level README.md).

Build: `make -f third_party/vita3k.mk -j8` -> `build/vita3k/libvita3k_shader.a` and the checker
`build/vita3k/gxp2spv [-d] out_dir file.gxp...` (source `recomp/tools/gxp2spv.cpp`).
Built with `-std=c++23 -DNDEBUG` (as Vita3K release builds; two of the game's shaders trip a debug
assert in `usse_program_analyzer.cpp` that release builds skip).

To update: re-extract the same paths from a newer Vita3K commit, re-apply the patches above
(`grep -rn "\[nova\]" third_party/vita3k`), update the pins in `fetch_deps.sh`.
