#!/bin/sh
# Run the recompiled game (build/full/nova) from the repository root.
#
#   ./start.sh                 run (builds first if build/full/nova does not exist)
#   ./start.sh --build         rebuild (relift + recompile changed chunks), then run
#   ./start.sh --trace         any other arguments are passed to nova (--trace = HLE log)
#
# Settings: F3 opens the settings menu; its Save writes out/settings.env (NOVA_*=value lines, read at every launch,
# also by build/Nova.app). A variable set in the environment wins over the file.
#
# Environment (all optional):
#   NOVA_HEADLESS=1     no window (vblank clock and guest still run)
#   NOVA_TRACE=N        1 HLE log, 2 + every import call, 3 + guest call chain per import
#   NOVA_HLE_STUB=1     make an unimplemented import return 0 and go on (default: stop with a report;
#                       every import the game uses is implemented since SceJpeg, RESEARCH.md §36)
#   NOVA_LENIENT=1      skip a call through a dead object (an indirect call to an address with no lifted
#                       function), log "NOVA_LENIENT: skipped ..." and go on. Only to play on to a save: the
#                       state after a skip is suspect. Default: stop with the debug report (RESEARCH.md §20, §24)
#   NOVA_AUDIO=0        no audio device (the NGS/SceAudio graph still runs, paced by the host clock)
#   NOVA_WAV=out.wav    record the main audio port (s16 stereo 48 kHz)
#   NOVA_WATCH=addr,..  log every change of those guest u32s (debug)
#   NOVA_WPROT=addr:len log the thread/function of writes to that guest range (debug, sampled)
#   NOVA_NET_ADDR=ip    ad hoc address reported to the game (default: first non-loopback IPv4)
#   NOVA_NET_P2P_BASE=n UDP port = n + Vita vport for P2P sockets (default 0)
#   NOVA_FBDUMP=600,..  write the displayed framebuffer at those vblanks to build/fb_<n>.ppm
#   NOVA_STREAM=port    serve the presented frames (960x544 RGBA, header per frame) on http://127.0.0.1:port/ (stream.c);
#                       read back from the GPU only while a client is connected
#   NOVA_INPUT=2600:start,2800:circle,...  scripted input by vblank (RESEARCH.md §18 has the recipe
#                       for the character creation); NOVA_SAVE_SLOT=n forces the savedata dialog's slot
#   saves live in out/vfs/savedata0/ (delete it for a fresh start)
#   NOVA_DUMP_GXP=1     write every registered shader to out/shaders/<hash>.gxp
#   NOVA_GXM_BACKEND=0  no rendering (null GXM backend); default is the Vulkan backend (gxm_vk.cpp)
#   NOVA_GXM_DEBUG=1    log every GXM scene and draw seen by the Vulkan backend
#   NOVA_GXM_DUMP=n     write the colour surface of the first n scenes to build/scene_<k>.ppm
#   NOVA_GXM_DEFER=0    draw at sceGxmDraw instead of at the end of the scene (default: held, RESEARCH.md §22)
#   NOVA_GXM_SURFCACHE=0  no surface cache (upload/decode render targets from guest memory every scene, RESEARCH.md §27)
#   NOVA_SCALE=1        native internal resolution; default 2 (rendered at 1920x1088, shown from the GPU), or 4 (RESEARCH.md §31);
#                       NOVA_SCALE_NATIVE=240x136,... keeps those surface sizes at 1x; NOVA_SCALE_SURFACE_LOD=0 plain sampling;
#                       the F3 menu changes it while running
#   NOVA_GXM_MSAA=0     map a 4X MSAA render target 1:1 onto its sample-sized surface (the old, wrong particle placement; RESEARCH.md §34)
#   NOVA_GXM_ASYNC=0    synchronous scenes (wait for the GPU at every EndScene); default 3 scenes in flight (RESEARCH.md §32)
#   NOVA_PERF=1         log the game FPS and where the GXM scene thread's time goes, every 5 s
#   NOVA_SHADER_FASTPACK=0  exact Vita f16 packing in translated shaders (about twice the GPU time at 4x); =1 plain
#                       conversion; default 2: clamp to +-65504, then convert (RESEARCH.md §42; also in the F3 menu)
#   NOVA_GXM_DEPTH_STORE=0  store depth only for surfaces already force-loaded (default: every scene, RESEARCH.md §42)
#   NOVA_GXM_SPV=dir    write each shader module as created (<gxp fnv>_<key>.spv); NOVA_GXM_FS_SPV=f.spv replaces all
#                       fragment shaders (cost experiment)
#   NOVA_ANISO=0        no anisotropic filtering (default 16x; 2/4/8 cap it; RESEARCH.md §39)
#   NOVA_FPS=30         the game's own 30 fps cap (default here: 60, RESEARCH.md §30)
#   NOVA_VOLUME=0..100  master volume (default 100)
#   NOVA_FULLSCREEN=1   start in fullscreen (Cmd+F toggles it)
#   NOVA_MOVIES=0       skip the game's movies
#   NOVA_OVERLAY=0|2    start with the overlay hidden / detailed (also in the F3 menu)
#   NOVA_GXM_WIDE_LINES=0 / NOVA_GXM_DEPTH_LOAD=0 / NOVA_GXM_MIPS=0  rendering fixes off (RESEARCH.md §35, §28)
#   NOVA_LANG=original  the copy's own text; default: the English overlay in out/lang/en/ when built (tools/localize_en.sh, RESEARCH.md §38)
#   NOVA_GXM_SRGB=0     ignore the textures' gamma (sRGB) modes (default: sampled as sRGB, RESEARCH.md §22)
#   NOVA_HEAPLOG=1      record the game heap's allocations/frees with call chains; the report at a bad call then
#                       says who allocated and who freed each pointer (RESEARCH.md §23)
#   NOVA_DEBUG=1        the crash-hunting set in one switch: NOVA_HEAPLOG=1 (more can be added here)
#
# Every run's output (stderr) is also saved to out/logs/nova-<date>-<time>.log (the last 20 are kept).
#
# Controls: arrows = d-pad, Z cross, X circle, A square, S triangle, Q/W = L/R, Enter start,
#           Backspace select, mouse = front touch panel; gamepads work through SDL3.
#           PS TV extras: E/R = L2/R2, C/V = L3/R3 (gamepad: triggers, stick clicks). L2 item cursor, R2 use item,
#           L3 radar, R3 view.
#           F3 settings menu (overlay, internal resolution and the rest), Cmd+F fullscreen.
#           While the game's keyboard (SceIme) is open, keys type text instead: Enter = OK, Esc = close.
set -e
cd "$(dirname "$0")"

build=0
if [ "$1" = "--build" ]; then build=1; shift; fi

if [ ! -d rom/app/PCSG00351 ] || [ ! -d rom/patch/PCSG00351 ]; then
    echo "start.sh: game data missing: expected rom/app/PCSG00351 and rom/patch/PCSG00351" >&2
    exit 1
fi

if [ $build = 1 ] || [ ! -x build/full/nova ]; then
    if [ ! -x venv/bin/python ]; then
        echo "start.sh: venv/bin/python not found (need capstone, pyelftools, pyyaml; see README.md)" >&2
        exit 1
    fi
    recomp/build_full.sh
fi

if [ "${NOVA_DEBUG:-0}" != 0 ]; then
    export NOVA_HEAPLOG="${NOVA_HEAPLOG:-1}"
fi
mkdir -p out/logs
log="out/logs/nova-$(date +%Y%m%d-%H%M%S).log"
ls -1t out/logs/nova-*.log 2>/dev/null | tail -n +20 | while read -r old; do rm -f "$old"; done
echo "start.sh: logging to $log" >&2
# stderr goes to the terminal and to the log
set +e
{ build/full/nova "$@" 2>&1 1>&3 3>&- | tee "$log" >&2; } 3>&1

