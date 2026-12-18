# Builds the vendored Vita3K USSE -> SPIR-V shader translator (GPL-2.0-or-later, see third_party/vita3k/COPYING.txt)
# into build/vita3k/libvita3k_shader.a. Sources: third_party/vita3k (patched, see PATCHES.md),
# glslang SPIRV builder and fmt fetched by third_party/fetch_deps.sh at Vita3K's pinned commits.
#   make -f third_party/vita3k.mk -j8
TP   := third_party
OUT  := build/vita3k
CXX  := clang++
# This host has /usr/local/include symlinks to the SDK C headers (2022), and the Darwin clang driver
# searches /usr/local/include before libc++, so the C headers shadow libc++'s wrappers. Spell out the
# system include list instead (-nostdinc): libc++, clang builtins, SDK.
SDK  := $(shell xcrun --show-sdk-path)
RES  := $(shell $(CXX) -print-resource-dir)
SYSINC := -nostdinc -nostdinc++ -isystem $(SDK)/usr/include/c++/v1 -isystem $(RES)/include \
    -isystem $(SDK)/usr/include -iframework $(SDK)/System/Library/Frameworks
# -DNDEBUG as in Vita3K release builds (its analyzer asserts on some branch shapes it then handles)
CXXFLAGS := -std=c++23 $(SYSINC) -O2 -g -fPIC -DNDEBUG -DNOVA_NO_SPIRV_CROSS \
    -I$(TP)/vita3k/shim -I$(TP)/vita3k/shader/include -I$(TP)/vita3k/gxm/include \
    -I$(TP)/vita3k/features/include -I$(TP)/vita3k/util/include \
    -I$(TP)/glslang -I$(TP)/fmt/include -Wno-everything

# Fetch glslang and fmt while the makefile is read (idempotent): their sources must exist before make
# matches the pattern rule below, or a first build stops with "No rule to make target".
ifneq ($(shell $(TP)/fetch_deps.sh >&2 && echo ok),ok)
$(error $(TP)/fetch_deps.sh failed (it needs curl and network access))
endif

SRC := $(wildcard $(TP)/vita3k/shader/src/*.cpp $(TP)/vita3k/shader/src/translator/*.cpp) \
       $(wildcard $(TP)/vita3k/gxm/src/*.cpp) $(TP)/vita3k/shim/log.cpp \
       $(addprefix $(TP)/glslang/SPIRV/,SpvBuilder.cpp SpvPostProcess.cpp InReadableOrder.cpp Logger.cpp disassemble.cpp doc.cpp) \
       $(TP)/fmt/src/format.cc
OBJ := $(patsubst $(TP)/%,$(OUT)/%.o,$(SRC))

$(OUT)/libvita3k_shader.a: $(OBJ)
	@rm -f $@
	ar rcs $@ $^

$(OUT)/%.o: $(TP)/%
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -c $< -o $@

-include $(OBJ:.o=.d)

# Command-line checker: GXP -> SPIR-V over dumped shaders
$(OUT)/gxp2spv: recomp/tools/gxp2spv.cpp $(OUT)/libvita3k_shader.a
	$(CXX) $(CXXFLAGS) $< $(OUT)/libvita3k_shader.a -o $@
