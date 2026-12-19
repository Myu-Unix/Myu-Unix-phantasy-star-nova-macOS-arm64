# phantasy-star-nova-macOS-arm64

![img](screenie.png) 

A research project that statically recompiles the PS Vita game *Phantasy Star Nova* (PCSG00351, v1.05)
into a native **arm64 macOS** executable rendering through **Vulkan** (MoltenVK).

Each guest ARMv7 function (Thumb-2/ARM, VFP/NEON) is lifted ahead of time to C and compiled by clang;
system imports are reimplemented as HLE functions; SceGxm rendering and GXP shaders are translated to
Vulkan and SPIR-V. Input, window and audio go through SDL3.

**Status:** the game boots, reaches the title screen with music and plays in game, with every import
implemented. It is research code: expect bugs, crashes and missing pieces.
[`RESEARCH.md`](RESEARCH.md) is the detailed log of findings and current state.

> **No game data is included.** You need your own legally dumped copy of the game
> (base game v1.00 and the v1.05 patch). This project is not affiliated with SEGA or Sony.
>
> **There are no prebuilt binaries.** The executable contains the recompiled game, so it is built on
> your machine from your own copy and must not be shared.

## Requirements

- macOS on Apple silicon, Xcode command-line tools (clang)
- Homebrew: `brew install sdl3 molten-vk vulkan-headers ffmpeg`
- Python 3 with a venv in `venv/`:
  ```sh
  python3 -m venv venv && venv/bin/pip install capstone pyelftools pyyaml unicorn
  ```

## Game data

Place your decrypted (fake-signed / NoNpDrm-style) dump in `rom/`:

```
rom/app/PCSG00351/     base game v1.00 (eboot.bin, sce_module/, *.cpk, ...)
rom/patch/PCSG00351/   v1.05 patch (its eboot.bin is the recompilation target)
```

`rom/` is git-ignored and only read, never modified.

## Build and run

```sh
./start.sh            # builds build/full/nova on first run (~5 min on 8 cores), then runs it
./start.sh --build    # re-lift and recompile changed parts, then run
```

The first build extracts the ELFs into `out/`, fetches the shader translator's dependencies
(glslang, fmt) and lifts the whole game into `build/full/`. Saves are kept in `out/vfs/savedata0/`,
logs in `out/logs/`.

**Controls:** arrows = d-pad, Z cross, X circle, A square, S triangle, Q/W = L/R, Enter start,
Backspace select, mouse = front touch panel; gamepads work through SDL3.
The PS TV's extra buttons are E/R = L2/R2 and C/V = L3/R3 (on a gamepad: the triggers and the stick clicks).
In the game, L2 moves the item cursor down the Subpalette, R2 uses the item under it, L3 switches the radar
and R3 the view.
F3 opens the settings menu (FPS overlay, internal resolution, frame rate, filtering, volume, fullscreen and more;
Save keeps them in `out/settings.env`),
Cmd+F toggles fullscreen.
`start.sh` lists the `NOVA_*` environment switches (resolution, frame cap, debugging aids).

## Better English text (optional)

The English localization of [aggc01/phantasy-star-nova-recomp](https://github.com/aggc01/phantasy-star-nova-recomp)
(revised and extended from Arks-Layer's fan translation, with redrawn UI art) can be built from your own copy, from either
an unmodified Japanese 1.05 update or one that already carries the Arks-Layer patch:

```sh
venv/bin/pip install pillow numpy opencv-python-headless
git clone --depth 1 -b psnova https://github.com/aggc01/phantasy-star-nova-recomp ../psnova-fork
tools/localize_en.sh ../psnova-fork      # ~5 min; writes out/lang/en/NOVA_FileList_Vita_patch.cpk
```

The game then uses it automatically; `NOVA_LANG=original ./start.sh` plays your copy's own text. Only the in-game text
and UI art are rebuilt: movies keep your copy's subtitles. From a fan-patched copy, 8 lines show Japanese and one UI
texture the fan patch deleted cannot be restored.

## Repository layout

| Path | Contents |
|---|---|
| `recomp/` | the static recompiler (`lift.py`, `link.py`) and the runtime (`runtime/`: loader, HLE, Vulkan GXM backend, presenter) |
| `recomp/tests/`, `recomp/poc.sh` | differential tests of the lifter against Unicorn |
| `tools/` | Python analysis tools (SELF/ELF extraction, disassembly, cross-references, vtables) |
| `analysis/` | label database and hand-lifted boot path |
| `docs/` | recompiler design, decompilation method, resolved import list |
| `third_party/` | vendored Vita3K shader translator (GPL-2.0-or-later, see its `PATCHES.md`) and LibAtrac9 (MIT) |

## License

Copyright (C) 2026 Myu-Unix

This project is free software: you can redistribute it and/or modify it under the terms of the
**GNU General Public License as published by the Free Software Foundation, either version 2 of the
License, or (at your option) any later version** (GPL-2.0-or-later). The license text is in [`LICENSE`](LICENSE).

**The built `nova` binary is distributed under GPLv3.** It links components that are not compatible with
GPLv2-only: Homebrew's FFmpeg (GPL-3.0-or-later) and MoltenVK and two glslang headers (Apache-2.0).
GPL-2.0-or-later allows that combination under version 3.
The GPLv3 text is in [`COPYING.GPLv3`](COPYING.GPLv3). A distributed `nova` binary must come with that text
and with access to the corresponding source (for example a link to the tagged commit it was built from).

Third-party components keep their own licenses:

| Component | License |
|---|---|
| Vita3K shader translator (`third_party/vita3k/`) | GPL-2.0-or-later (`COPYING.txt`) |
| LibAtrac9 (`third_party/libatrac9/`) | MIT (`LICENSE`) |
| HEVAG table (`recomp/runtime/hevag_coefs.h`, from vgmstream) | ISC (notice in the file) |
| glslang SPIR-V builder, fmt (fetched at build time) | BSD-3-Clause / Apache-2.0, MIT |
| Dear ImGui (fetched at build time, F3 settings menu) | MIT |
| SDL3, MoltenVK, FFmpeg (Homebrew, linked dynamically) | zlib, Apache-2.0, GPL-3.0-or-later |

The game itself is not covered: no game data is distributed, and the recompiled output in `build/`
is derived from your own copy.
