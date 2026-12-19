// gxp2spv: translate GXP shader binaries to SPIR-V with the vendored Vita3K translator.
//   build/vita3k/gxp2spv [-d] out_dir file.gxp...   -> out_dir/<name>.spv (+ .spvasm and the USSE disassembly .dsm with -d)
// Used to check the translator on every shader the game registers (NOVA_DUMP_GXP=1 -> out/shaders).
#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <SPIRV/disassemble.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <vector>

int main(int argc, char **argv) {
    bool disasm = false;
    int i = 1;
    if (i < argc && !std::strcmp(argv[i], "-d")) { disasm = true; i++; }
    if (argc - i < 2) { std::fprintf(stderr, "usage: gxp2spv [-d] out_dir file.gxp...\n"); return 2; }
    std::filesystem::path out = argv[i++];
    std::filesystem::create_directories(out);

    FeatureState features{};
    features.spirv_shader = true;
    features.support_unknown_format = true;  // Vulkan: storage images of unknown format
    { const char *e = getenv("NOVA_SHADER_FASTPACK"); features.nova_f16_pack = e && *e ? atoi(e) : 2; }   // as the runtime

    int ok = 0, bad = 0;
    for (; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(f)), {});
        if (data.size() < sizeof(SceGxmProgram)) { std::fprintf(stderr, "%s: too small\n", argv[i]); bad++; continue; }
        const auto &prog = *reinterpret_cast<const SceGxmProgram *>(data.data());
        const std::string name = std::filesystem::path(argv[i]).stem().string();

        shader::Hints hints{};
        std::vector<SceGxmVertexAttribute> attrs;
        hints.attributes = &attrs;
        hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
        for (auto &t : hints.vertex_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        for (auto &t : hints.fragment_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;

        std::string usse;   // -d: the USSE disassembly as well (.dsm)
        auto dumper = [&](const std::string &ext, const std::string &dump) { if (ext == "dsm") usse = dump; return true; };
        auto gen = shader::convert_gxp(prog, name, features, shader::Target::SpirVVulkan, hints, false, false,
                                       disasm ? std::function<bool(const std::string &, const std::string &)>(dumper) : nullptr);
        if (gen.spirv.empty()) { std::fprintf(stderr, "%s: translation failed\n", name.c_str()); bad++; continue; }
        std::ofstream o(out / (name + ".spv"), std::ios::binary);
        o.write(reinterpret_cast<const char *>(gen.spirv.data()), gen.spirv.size() * 4);
        if (disasm) {
            std::ostringstream s;
            spv::Disassemble(s, gen.spirv);
            std::ofstream(out / (name + ".spvasm")) << s.str();
            std::ofstream(out / (name + ".dsm")) << usse;
        }
        std::printf("%s %s %zu words\n", name.c_str(), prog.is_fragment() ? "frag" : "vert", gen.spirv.size());
        ok++;
    }
    std::fprintf(stderr, "gxp2spv: %d translated, %d failed\n", ok, bad);
    return bad ? 1 : 0;
}
