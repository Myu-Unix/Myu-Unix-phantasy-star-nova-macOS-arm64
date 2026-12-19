/* Settings menu (F3): Dear ImGui (third_party/imgui, MIT) over the presenter's swapchain image (present.c).
 *
 * Runs on the presenter (process main) thread. Built only once the menu is first opened, so a run that never presses F3
 * pays nothing. Each presented frame with the menu open: menu_frame() builds the window, menu_record() draws it in a
 * render pass that loads the swapchain image after the presenter's blit and leaves it ready to present. menu_record runs
 * inside the presenter's queue lock, which also covers ImGui's own uploads (its font atlas submits on the queue).
 *
 * Live settings take effect at once or from the next GXM scene; "after restart" settings are only written to the file.
 * Save writes out/settings.env (settings.h); a variable set in the environment at launch still wins over the file.
 */
#include "settings.h"
#include "gxm_vk.h"
#include "menu.h"
#include <imgui.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_vulkan.h>
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" void rt_log(const char *fmt, ...);

namespace {
struct {
    MenuVk vk{};                        /* from the presenter (menu_attach / menu_swapchain) */
    bool attached = false, ready = false, open = false;
    VkRenderPass rp = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> fbs;
    std::string status;                 /* last Save result */
    double status_t = 0;
    /* "after restart" values, edited here and written by Save (read from the environment once) */
    bool r_mips = true, r_srgb = true, r_surfcache = true; int r_async = 3; int r_lang = 0; int r_pack = 2; bool r_read = false;
} M;

constexpr float kScale = 1.5f;          /* menu size: font, spacing and widths (1 = ImGui's 15 px base) */

void vk_check(VkResult r) { if (r != VK_SUCCESS) rt_log("menu: Vulkan error %d", r); }

bool env_on(const char *n) { const char *e = getenv(n); return !(e && *e == '0'); }

void destroy_targets() {
    for (auto f : M.fbs) vkDestroyFramebuffer(M.vk.dev, f, nullptr);
    for (auto v : M.views) vkDestroyImageView(M.vk.dev, v, nullptr);
    M.fbs.clear(); M.views.clear();
}

void create_targets() {
    destroy_targets();
    for (uint32_t i = 0; i < M.vk.nimg; i++) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = M.vk.img[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = M.vk.fmt;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView v; vk_check(vkCreateImageView(M.vk.dev, &vi, nullptr, &v));
        VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fi.renderPass = M.rp; fi.attachmentCount = 1; fi.pAttachments = &v;
        fi.width = M.vk.ext.width; fi.height = M.vk.ext.height; fi.layers = 1;
        VkFramebuffer f; vk_check(vkCreateFramebuffer(M.vk.dev, &fi, nullptr, &f));
        M.views.push_back(v); M.fbs.push_back(f);
    }
}

bool init() {
    if (M.ready) return true;
    if (!M.attached) return false;
    /* the presenter leaves the swapchain image in TRANSFER_DST after its blit; the pass loads it and hands it to present */
    VkAttachmentDescription a{};
    a.format = M.vk.fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT; dep.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rc{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rc.attachmentCount = 1; rc.pAttachments = &a; rc.subpassCount = 1; rc.pSubpasses = &sp; rc.dependencyCount = 1; rc.pDependencies = &dep;
    vk_check(vkCreateRenderPass(M.vk.dev, &rc, nullptr, &M.rp));
    create_targets();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;                       /* no imgui.ini: the window always opens in the same place */
    io.Fonts->AddFontDefaultVector();
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.FontSizeBase = 15.0f * kScale;
    st.WindowRounding = 6; st.FrameRounding = 4; st.GrabRounding = 4;
    st.ScaleAllSizes(kScale);
    st.Colors[ImGuiCol_WindowBg].w = 0.92f;
    ImGui_ImplSDL3_InitForVulkan((SDL_Window *)M.vk.win);
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_2;
    ii.Instance = M.vk.inst; ii.PhysicalDevice = M.vk.pd; ii.Device = M.vk.dev;
    ii.QueueFamily = M.vk.qf; ii.Queue = M.vk.q;
    ii.DescriptorPoolSize = 8;
    ii.MinImageCount = 2; ii.ImageCount = M.vk.nimg < 2 ? 2 : M.vk.nimg;
    ii.PipelineInfoMain.RenderPass = M.rp;
    ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.CheckVkResultFn = vk_check;
    if (!ImGui_ImplVulkan_Init(&ii)) { rt_log("menu: ImGui Vulkan init failed"); return false; }
    M.ready = true;
    rt_log("menu: Dear ImGui %s ready (F3)", IMGUI_VERSION);
    return true;
}

void read_restart_values() {
    if (M.r_read) return;
    M.r_read = true;
    M.r_mips = env_on("NOVA_GXM_MIPS"); M.r_srgb = env_on("NOVA_GXM_SRGB"); M.r_surfcache = env_on("NOVA_GXM_SURFCACHE");
    const char *e = getenv("NOVA_GXM_ASYNC"); int v = e && *e ? atoi(e) : 3; M.r_async = v < 0 ? 0 : v > 4 ? 4 : v;
    e = getenv("NOVA_LANG"); M.r_lang = e && !strcmp(e, "original") ? 1 : 0;
    e = getenv("NOVA_SHADER_FASTPACK"); v = e && *e ? atoi(e) : 2; M.r_pack = v < 0 || v > 2 ? 2 : v;
}

/* a "(env)" marker after a widget whose variable came from the environment at launch */
void env_note(const char *name) {
    if (!settings_from_env(name)) return;
    ImGui::SameLine(); ImGui::TextDisabled("(env)");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s is set in the environment at launch: it wins over the saved file.", name);
}
void help(const char *text) {
    ImGui::SameLine(); ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
}

void save() {
    char scale[8], fps[8], ov[8], aniso[8], vol[8], async_[8], pack[8];
    snprintf(scale, sizeof scale, "%u", gxm_vk_scale());
    snprintf(fps, sizeof fps, "%u", display_fps_target() == 30 ? 30u : 60u);
    snprintf(ov, sizeof ov, "%d", present_overlay_mode());
    snprintf(aniso, sizeof aniso, "%d", gxm_vk_get_option(GXM_OPT_ANISO));
    snprintf(vol, sizeof vol, "%d", (int)(audio_volume() * 100 + 0.5f));
    snprintf(async_, sizeof async_, "%d", M.r_async);
    snprintf(pack, sizeof pack, "%d", M.r_pack);
    auto b = [](bool v) { return v ? "1" : "0"; };
    const char *names[] = { "NOVA_FULLSCREEN", "NOVA_SCALE", "NOVA_FPS", "NOVA_OVERLAY", "NOVA_ANISO", "NOVA_VOLUME", "NOVA_MOVIES",
                            "NOVA_GXM_DEFER", "NOVA_GXM_WIDE_LINES", "NOVA_GXM_DEPTH_LOAD",
                            "NOVA_GXM_MIPS", "NOVA_GXM_SRGB", "NOVA_GXM_SURFCACHE", "NOVA_GXM_ASYNC", "NOVA_SHADER_FASTPACK", "NOVA_LANG" };
    const char *values[] = { b(present_fullscreen()), scale, fps, ov, aniso, vol, b(avplayer_movies_on()),
                             b(gxm_vk_get_option(GXM_OPT_DEFER)), b(gxm_vk_get_option(GXM_OPT_WIDE_LINES)), b(gxm_vk_get_option(GXM_OPT_DEPTH_LOAD)),
                             b(M.r_mips), b(M.r_srgb), b(M.r_surfcache), async_, pack, M.r_lang ? "original" : "en" };
    int n = (int)(sizeof names / sizeof *names);
    M.status = settings_save(names, values, n) == 0 ? "Saved to " SETTINGS_FILE : "Could not write " SETTINGS_FILE " (see the log)";
    M.status_t = ImGui::GetTime();
}

void build() {
    read_restart_values();
    ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(400 * kScale, 0), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Settings  (F3)", &M.open, ImGuiWindowFlags_AlwaysAutoResize)) { ImGui::End(); return; }

    if (ImGui::CollapsingHeader("Display", ImGuiTreeNodeFlags_DefaultOpen)) {
        bool fs = present_fullscreen();
        if (ImGui::Checkbox("Fullscreen", &fs)) present_set_fullscreen(fs);
        help("Also Cmd+F.");
        env_note("NOVA_FULLSCREEN");

        int sc = (int)gxm_vk_scale();
        ImGui::BeginDisabled(!present_shares_device());
        ImGui::TextUnformatted("Internal resolution"); ImGui::SameLine();
        ImGui::PushID("scale");                 /* its "2x"/"4x" labels are also used by the anisotropy buttons */
        for (int s : { 1, 2, 4 }) {
            char l[8]; snprintf(l, sizeof l, "%dx", s);
            if (ImGui::RadioButton(l, sc == s)) gxm_vk_set_scale((uint32_t)s);
            ImGui::SameLine();
        }
        ImGui::PopID();
        ImGui::NewLine();
        ImGui::EndDisabled();
        help("960x544 times this. From the next frame on.");
        env_note("NOVA_SCALE");

        int fps = display_fps_target() == 30 ? 30 : 60;
        ImGui::BeginDisabled(display_fps_target() == 0);
        ImGui::TextUnformatted("Frame rate"); ImGui::SameLine();
        if (ImGui::RadioButton("60 fps", fps == 60)) display_set_fps_target(60);
        ImGui::SameLine();
        if (ImGui::RadioButton("30 fps (the game's own)", fps == 30)) display_set_fps_target(30);
        ImGui::EndDisabled();
        env_note("NOVA_FPS");

        int ov = present_overlay_mode();
        const char *ovn[] = { "Hidden", "FPS line", "Detailed" };
        ImGui::SetNextItemWidth(140 * kScale);
        if (ImGui::Combo("Overlay", &ov, ovn, 3)) present_set_overlay(ov);
        env_note("NOVA_OVERLAY");

        float amax = gxm_vk_aniso_max();
        int an = gxm_vk_get_option(GXM_OPT_ANISO);
        ImGui::BeginDisabled(amax <= 1);
        ImGui::TextUnformatted("Anisotropic filtering"); ImGui::SameLine();
        ImGui::PushID("aniso");
        for (int v : { 1, 2, 4, 8, 16 }) {
            if (v > 1 && v > amax) break;
            char l[8]; snprintf(l, sizeof l, v == 1 ? "Off" : "%dx", v);
            if (ImGui::RadioButton(l, an == v)) gxm_vk_set_option(GXM_OPT_ANISO, v);
            ImGui::SameLine();
        }
        ImGui::PopID();
        ImGui::NewLine();
        ImGui::EndDisabled();
        env_note("NOVA_ANISO");
    }

    if (ImGui::CollapsingHeader("Audio and movies", ImGuiTreeNodeFlags_DefaultOpen)) {
        int vol = (int)(audio_volume() * 100 + 0.5f);
        ImGui::SetNextItemWidth(200 * kScale);
        if (ImGui::SliderInt("Volume", &vol, 0, 100, "%d%%")) audio_set_volume(vol / 100.0f);
        env_note("NOVA_VOLUME");
        bool mv = avplayer_movies_on();
        if (ImGui::Checkbox("Play movies", &mv)) avplayer_set_movies(mv);
        help("Applies from the next movie the game starts.");
        env_note("NOVA_MOVIES");
    }

    if (ImGui::CollapsingHeader("Rendering (advanced)")) {
        bool d = gxm_vk_get_option(GXM_OPT_DEFER);
        if (ImGui::Checkbox("Deferred draws", &d)) gxm_vk_set_option(GXM_OPT_DEFER, d);
        help("Draws held to the end of the scene (RESEARCH.md §22). From the next scene on.");
        env_note("NOVA_GXM_DEFER");
        bool w = gxm_vk_get_option(GXM_OPT_WIDE_LINES);
        if (ImGui::Checkbox("Wide lines above 1x", &w)) gxm_vk_set_option(GXM_OPT_WIDE_LINES, w);
        help("Fixes the shadow-map border at 2x/4x (RESEARCH.md §35). Off brings back the shadow streaks.");
        env_note("NOVA_GXM_WIDE_LINES");
        bool dl = gxm_vk_get_option(GXM_OPT_DEPTH_LOAD);
        if (ImGui::Checkbox("Depth force-load", &dl)) gxm_vk_set_option(GXM_OPT_DEPTH_LOAD, dl);
        help("Scenes that ask for it start from the previous depth/stencil (RESEARCH.md §28).");
        env_note("NOVA_GXM_DEPTH_LOAD");
    }

    if (ImGui::CollapsingHeader("After restart")) {
        ImGui::TextDisabled("Saved to the file only: used from the next launch.");
        ImGui::Checkbox("Mipmaps", &M.r_mips); env_note("NOVA_GXM_MIPS");
        ImGui::Checkbox("sRGB textures", &M.r_srgb); env_note("NOVA_GXM_SRGB");
        ImGui::Checkbox("Surface cache", &M.r_surfcache); env_note("NOVA_GXM_SURFCACHE");
        ImGui::SetNextItemWidth(120 * kScale);
        ImGui::SliderInt("Scenes in flight", &M.r_async, 0, 4); help("0 = synchronous scenes (RESEARCH.md §32). Default 3.");
        env_note("NOVA_GXM_ASYNC");
        const char *packs[] = { "Exact (Vita emulation)", "Plain conversion", "Fast (clamp)" };
        ImGui::SetNextItemWidth(200 * kScale);
        ImGui::Combo("Shader half floats", &M.r_pack, packs, 3);
        help("How translated shaders round values to 16-bit floats. Fast (default) roughly halves the GPU time at 4x;\n"
             "Exact reproduces the Vita's overflow and NaN bit patterns (RESEARCH.md §42). Shaders are translated once per run.");
        env_note("NOVA_SHADER_FASTPACK");
        const char *langs[] = { "English (out/lang/en)", "Original files" };
        ImGui::SetNextItemWidth(200 * kScale);
        ImGui::Combo("Text", &M.r_lang, langs, 2); env_note("NOVA_LANG");
    }

    ImGui::Separator();
    if (ImGui::Button("Save")) save();
    help("Writes " SETTINGS_FILE ", used at every launch (start.sh and Nova.app).");
    ImGui::SameLine();
    if (ImGui::Button("Close")) M.open = false;
    if (!M.status.empty() && ImGui::GetTime() - M.status_t < 4) { ImGui::SameLine(); ImGui::TextDisabled("%s", M.status.c_str()); }
    ImGui::End();
}
} // namespace

extern "C" {
void menu_attach(const MenuVk *vk) { M.vk = *vk; M.attached = true; }

void menu_swapchain_release(void) { if (M.ready) destroy_targets(); }
void menu_swapchain(VkImage const *img, uint32_t n, VkExtent2D ext, VkFormat fmt) {
    if (n > 8) n = 8;
    memcpy(M.vk.img, img, n * sizeof *img); M.vk.nimg = n; M.vk.ext = ext;
    if (fmt != M.vk.fmt && M.ready) rt_log("menu: swapchain format changed (%d -> %d)", M.vk.fmt, fmt);
    M.vk.fmt = fmt;
    if (M.ready) create_targets();
}

int menu_visible(void) { return M.open && M.ready; }
void menu_toggle(void) {
    if (!M.open && !init()) { rt_log("menu: not available (no presenter device)"); return; }
    M.open = !M.open;
}
int menu_event(const SDL_Event *e) {
    if (!M.ready) return 0;
    ImGui_ImplSDL3_ProcessEvent(e);
    return 0;
}
int menu_wants_mouse(void) { return M.open && M.ready && ImGui::GetIO().WantCaptureMouse; }
int menu_wants_keyboard(void) { return M.open && M.ready && ImGui::GetIO().WantTextInput; }

void menu_frame(void) {
    if (!M.ready) return;
    if (!M.open) return;
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    build();
    ImGui::Render();
}

int menu_record(VkCommandBuffer cb, uint32_t idx) {
    if (!M.ready || !M.open || idx >= M.fbs.size()) return 0;
    ImDrawData *dd = ImGui::GetDrawData();
    if (!dd) return 0;
    VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rb.renderPass = M.rp; rb.framebuffer = M.fbs[idx];
    rb.renderArea.extent = M.vk.ext;
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    ImGui_ImplVulkan_RenderDrawData(dd, cb);
    vkCmdEndRenderPass(cb);
    return 1;
}
}
