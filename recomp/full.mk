# Whole-program build of the linked module set (see recomp/build_full.sh).
#   make -f recomp/full.mk -j6        compiles build/full/*.c (lifted chunks) + runtime into build/full/nova
B       := build/full
CC      := clang
CFLAGS  := -O1 -std=c11 -ffp-contract=off -w -Irecomp/runtime -g0
RTFLAGS := -O2 -std=c11 -ffp-contract=off -Wall -Wno-unused-function -Irecomp/runtime -g -pthread -Wno-nullability-completeness -I/opt/homebrew/include
LIBS    := -L/opt/homebrew/lib -Wl,-rpath,/opt/homebrew/lib -lSDL3 -lMoltenVK
# SceAvPlayer (hle_avplayer.c): Homebrew FFmpeg, H.264/AAC movie decoding
LIBS    += -lavformat -lavcodec -lswresample -lavutil
# NOVA_STREAM (stream.c): JPEG frames, static TurboJPEG from Homebrew jpeg-turbo
LIBS    += /opt/homebrew/opt/jpeg-turbo/lib/libturbojpeg.a
# GXM Vulkan backend (C++): links the vendored Vita3K shader translator (GPL-2.0-or-later, third_party/vita3k)
V3K     := build/vita3k/libvita3k_shader.a
SDK     := $(shell xcrun --show-sdk-path)
CXXRES  := $(shell clang++ -print-resource-dir)
CXXFLAGS := -std=c++23 -O2 -g -DNDEBUG -Wall -Wno-unused-function -Wno-missing-braces -Irecomp/runtime \
    -nostdinc -nostdinc++ -isystem $(SDK)/usr/include/c++/v1 -isystem $(CXXRES)/include -isystem $(SDK)/usr/include \
    -iframework $(SDK)/System/Library/Frameworks \
    -Ithird_party/vita3k/shim -Ithird_party/vita3k/shader/include -Ithird_party/vita3k/gxm/include \
    -Ithird_party/vita3k/features/include -Ithird_party/vita3k/util/include -Ithird_party/glslang -Ithird_party/fmt/include \
    -isystem /opt/homebrew/include -Ithird_party/imgui
CHUNKS  := $(sort $(wildcard $(B)/chunk_*.c))
OBJS    := $(CHUNKS:.c=.o) $(B)/thunks.o $(B)/boot.o
RT_SRC  := $(wildcard recomp/runtime/*.c)
RT_CXX  := $(wildcard recomp/runtime/*.cpp)
RT_OBJS := $(patsubst recomp/runtime/%.c,$(B)/rt/%.o,$(RT_SRC)) $(patsubst recomp/runtime/%.cpp,$(B)/rt/%.o,$(RT_CXX))
# ATRAC9 decoder (MIT, third_party/libatrac9) for the NGS ATRAC9 voices
LA9_SRC := $(wildcard third_party/libatrac9/*.c)
LA9_OBJS := $(patsubst third_party/libatrac9/%.c,$(B)/la9/%.o,$(LA9_SRC))
RT_HDRS := $(wildcard recomp/runtime/*.h)
# Dear ImGui (MIT, fetched into third_party/imgui by third_party/fetch_deps.sh) for the F3 settings menu (menu.cpp)
IMGUI   := third_party/imgui
IMGUI_SRC := imgui.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp backends/imgui_impl_sdl3.cpp backends/imgui_impl_vulkan.cpp
IMGUI_OBJS := $(patsubst %.cpp,$(B)/imgui/%.o,$(IMGUI_SRC))

$(B)/nova: $(OBJS) $(RT_OBJS) $(LA9_OBJS) $(IMGUI_OBJS) $(V3K)
	clang++ -o $@ $(OBJS) $(RT_OBJS) $(LA9_OBJS) $(IMGUI_OBJS) $(V3K) -pthread $(LIBS)

$(IMGUI)/imgui.h:
	sh third_party/fetch_deps.sh

$(B)/imgui/%.o: $(IMGUI)/%.cpp $(IMGUI)/imgui.h
	@mkdir -p $(dir $@)
	clang++ -std=c++17 -O2 -g -DNDEBUG -w -I$(IMGUI) -isystem /opt/homebrew/include -c -o $@ $<

$(V3K):
	$(MAKE) -f third_party/vita3k.mk

# the C++ runtime includes Vita3K headers that use fmt/glslang, which the $(V3K) build fetches first
$(B)/rt/%.o: recomp/runtime/%.cpp $(RT_HDRS) | $(B)/rt $(V3K) $(IMGUI)/imgui.h
	clang++ $(CXXFLAGS) -c -o $@ $<

$(B)/%.o: $(B)/%.c recomp/runtime/cpu.h recomp/runtime/neon.h
	$(CC) $(CFLAGS) -c -o $@ $<

$(B)/rt/%.o: recomp/runtime/%.c $(RT_HDRS) | $(B)/rt
	$(CC) $(RTFLAGS) -I$(B) -Ithird_party/libatrac9 -c -o $@ $<

$(B)/la9/%.o: third_party/libatrac9/%.c $(wildcard third_party/libatrac9/*.h) | $(B)/la9
	$(CC) -O2 -std=c99 -w -c -o $@ $<

$(B)/rt:
	mkdir -p $@

$(B)/la9:
	mkdir -p $@
