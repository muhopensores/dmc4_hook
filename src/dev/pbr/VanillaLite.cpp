#include "VanillaLite.hpp"
#include "PsSwap.hpp"
#include "sdk/TestSwitch.hpp"
#include "../../mod.hpp"
#include "../shader_file.hpp"
#include "../postfx/PostFX.hpp"
#include <spdlog/spdlog.h>
#include <d3d9.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace pbr_lite {

bool   enabled = false;
int    view = 0;
Tuning tuning;

namespace {

constexpr UINT kTuneRegister = 221;                 // material_lite.inc gLiteTune0 / gLiteTune1 / gLiteTune2
constexpr UINT kTuneCount = 3;
constexpr char kSourcePath[] = "nativePC\\shader\\pbr\\material_lite.hlsl";

const char kEmbedded[] =
#include "material_lite.inc"
    ;

// Lit, specular STANDARD, normal map NONE / STANDARD, lightmap NONE / STANDARD / SHADOW / VCOLOR, multitexture NONE: the
// permutations material_lite.inc copies (Vibed\PBR\check_lite.py compares it with every one of their 28 pixel shaders).
// The skin function is the vertex shader's alone.
int classify(const uint8_t sel[6]) {
    const uint8_t lighting = sel[1], normal = sel[2], specular = sel[3], lightmap = sel[4], multi = sel[5];
    if (lighting == 0 || specular != 1 || normal > 1 || multi != 0) return -1;
    if (!(lightmap == 0 || lightmap == 1 || lightmap == 2 || lightmap == 5)) return -1;
    return lighting + 8 * normal + 64 * lightmap;
}

void variant_defines(const uint8_t sel[6], ps_swap::Defines& out) {
    out.emplace_back("LIGHTING", std::to_string(sel[1]));
    out.emplace_back("NORMALMAP", std::to_string(sel[2]));
    out.emplace_back("LIGHTMAP", std::to_string(sel[4]));
}

int  g_view_compiled = 0;
bool g_stock_compiled = false;

// the stock specular: the "stock" debug view, or only the reflections asked for (PostFX's screen-space reflections on the
// game's cube-reflecting materials, with "Modern highlights" off: the game's look but for the cube)
bool stock_build() { return view == 3 || !enabled; }

void setting_defines(ps_swap::Defines& out) {
    g_view_compiled = view;
    g_stock_compiled = stock_build();
    out.emplace_back("LITE_STOCK", g_stock_compiled ? "1" : "0");
    out.emplace_back("LITE_DEBUG", view == 1 ? "1" : view == 2 ? "2" : "0");
}

ps_swap::Set g_set({ "PbrLite", kSourcePath, kEmbedded, "nativePC\\shader\\pbr\\cache", "lite1 ps_3_0 O3", &classify,
                     &variant_defines, &setting_defines });

float g_bind_tune[4 * kTuneCount] = {};     // read on sRender's thread; a stale frame is harmless

// A material without a cube of its own gets the game's DefaultCube_CM in its cube slot (cMaterialStandard::beginDraw
// 0xA63368: sShader::mpSysTexture[3]). c188.x = 1 while it is bound there (material_lite.inc gLiteCube).
constexpr UINT kCubeRegister = 188;
constexpr uintptr_t kShaderInstance = 0xE55700, kSysCube = 0x6874, kTexTrans = 0xCC, kTransD3D = 0x10;
void* volatile g_default_cube = nullptr;    // its D3D texture, refreshed by update()
int   g_cube_stage = -1;                    // sRender's thread: the sampler DefaultCube_CM was last bound to
float g_cube_flag = -1.0f;                  // what c188.x holds (-1: not written yet)

void* default_cube_texture() {
    const uintptr_t shader = *reinterpret_cast<const uintptr_t*>(kShaderInstance);
    const uintptr_t texture = shader ? *reinterpret_cast<const uintptr_t*>(shader + kSysCube) : 0;
    const uintptr_t trans = texture ? *reinterpret_cast<const uintptr_t*>(texture + kTexTrans) : 0;
    return trans ? *reinterpret_cast<void* const*>(trans + kTransD3D) : nullptr;
}

void write_cube_flag(IDirect3DDevice9* device, float flag) {
    g_cube_flag = flag;
    const float value[4] = { flag, 0.0f, 0.0f, 0.0f };
    device->SetPixelShaderConstantF(kCubeRegister, value, 1);
}
bool  g_cfg_enabled = false;    // what the cfg says, kept when a test switch turns the mode on

} // namespace

void request_compile() { g_set.request_compile(); }

// Graphics tab > Shader files
const bool g_source_listed = shader_file::add({ "Vanilla materials (PBR-lite)", kSourcePath, kEmbedded, &request_compile, 6 });

void update(IDirect3DDevice9* device) {
    static bool said = false;
    if (!said) {
        said = true;    // for test runs through the debug server: these can be written live
        spdlog::info("[PbrLite] enabled (bool) at {:p}, view (int) at {:p}, tuning (8 floats) at {:p}", (void*)&enabled,
                     (void*)&view, (void*)&tuning);
    }
    if (view != g_view_compiled || stock_build() != g_stock_compiled) g_set.request_compile();   // (changed elsewhere)
    g_default_cube = default_cube_texture();
    if (enabled && device) {
        const float tune[4 * kTuneCount] = {
            tuning.gain, std::clamp(tuning.fresnel, 0.0f, 1.0f), tuning.ambient, tuning.point,
            std::clamp(tuning.rough, 0.25f, 4.0f), std::max(tuning.base, 0.0f), std::clamp(tuning.base_rough, 0.2f, 1.0f),
            2.0f,                                   // written: all three registers
            std::max(tuning.ambient_max, 0.0f), 0.0f, 0.0f, 0.0f };
        device->SetPixelShaderConstantF(kTuneRegister, tune, kTuneCount);
        std::memcpy(g_bind_tune, tune, sizeof(tune));
    }
    g_set.update(device, enabled || post_fx::settings.ssr);   // (reflections alone: the stock build)
}

// Constants written once a frame don't reach the game's draws (PbrMaterials, 2026-11-14): set them where ours is bound
void on_bind(IDirect3DDevice9* device, IDirect3DPixelShader9* ps) {
    if (g_set.is_ours(ps)) {
        device->SetPixelShaderConstantF(kTuneRegister, g_bind_tune, kTuneCount);
        if (g_cube_flag >= 0.0f) write_cube_flag(device, g_cube_flag);     // (in case something else wrote c188)
        post_fx::ssr::on_bind(device);      // screen-space reflections: depth, last frame's picture, c190-c199
    }
}

void __stdcall on_set_texture(IDirect3DDevice9* device, unsigned stage, void* texture) {
    void* const cube = g_default_cube;
    if (!cube || !device) return;
    float flag;
    if (texture == cube) {
        g_cube_stage = static_cast<int>(stage);
        flag = 1.0f;
    } else if (static_cast<int>(stage) == g_cube_stage) {
        flag = 0.0f;
    } else {
        return;
    }
    if (flag != g_cube_flag) write_cube_flag(device, flag);
}

void draw_gui() {
    ImGui::PushID("PbrLite");
    ImGui::Checkbox(_("Modern highlights on the game's own materials"), &enabled);
    ImGui::SameLine();
    Mod::help_marker(_("\"PBR-lite\": the game's materials keep their textures, colours and lighting, and get a physically "
                       "based shine on top. In the game only metal bits such as buttons and buckles shine; with this, cloth, "
                       "leather, skin, hair and wood reflect a little too (a soft sheen from the sky and the room's light, "
                       "stronger at glancing angles), highlights from lights get a natural shape, and effect lights such as "
                       "muzzle flashes make highlights. No game files change; off = the game's own shaders. Materials the "
                       "game draws without its shine function (about a third) stay as they are."));
    if (enabled) {
        ImGui::Indent(Mod::lineIndent);
        const ps_swap::Status st = g_set.status();
        if (!st.found) {
            ImGui::TextUnformatted(_("Waiting for the game's material shaders."));
            if (!st.waiting.empty()) ImGui::TextDisabled("(%s)", st.waiting.c_str());
        }
        else if (st.compiling) ImGui::Text(_("Compiling %d shaders..."), st.targets);
        else ImGui::Text(_("%d of %d shaders replaced"), st.replaced, st.targets);
        ImGui::PushItemWidth(180.0f);
        ImGui::SliderFloat(_("Highlight strength"), &tuning.gain, 0.0f, 3.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("Scales the highlights lights make. 1 = as bright as the game's own highlight where the light "
                           "and the camera face the surface."));
        ImGui::SliderFloat(_("Glancing-angle boost"), &tuning.fresnel, 0.0f, 1.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("How much brighter highlights and reflections get on surfaces seen edge on (Fresnel). 0 = none, "
                           "1 = the full physical amount: lower it if rims sparkle."));
        ImGui::SliderFloat(_("Ambient reflection"), &tuning.ambient, 0.0f, 3.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("How strongly surfaces reflect the room's ambient light (the sky, bounced light). 0 = none, as "
                           "the game. Lower it if characters look glossy in dim places."));
        ImGui::SliderFloat(_("Sheen limit"), &tuning.ambient_max, 0.0f, 1.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("The most that reflection may brighten a surface. The game's dark materials are nearly black to "
                           "a physical reflection, so under a bright sky an unlimited one turns dark cloth grey (Nero's "
                           "coat on the castle roof). Lower = a fainter sheen everywhere; 0 = no limit."));
        ImGui::SliderFloat(_("Base shine"), &tuning.base, 0.0f, 3.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("The reflection every surface has at least, whatever its textures say: 1 = 4 percent, what "
                           "cloth, skin, wood or plastic reflect in reality. 0 = only what already shines in the game "
                           "(metal bits), which changes very little."));
        ImGui::SliderFloat(_("Base roughness"), &tuning.base_rough, 0.3f, 1.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("How soft that base shine is on surfaces with no shine of their own. Low = tight, wet-looking "
                           "highlights; high = a broad, matte sheen."));
        ImGui::SliderFloat(_("Effect light highlights"), &tuning.point, 0.0f, 3.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("Highlights from the game's point lights (muzzle flashes, Devil Trigger, effects), which only "
                           "light surfaces flatly in the game. 0 = none, as the game."));
        ImGui::SliderFloat(_("Roughness"), &tuning.rough, 0.25f, 4.0f, "%.2f");
        ImGui::SameLine();
        Mod::help_marker(_("Scales every material's roughness, which comes from its own shininess value. Below 1 = "
                           "tighter, sharper highlights; above 1 = broader, softer ones."));
        const char* views[] = { _("Off"), _("Shine only"), _("Roughness"), _("Game's own highlight") };
        if (ImGui::Combo(_("View"), &view, views, IM_ARRAYSIZE(views))) request_compile();
        ImGui::PopItemWidth();
        ImGui::SameLine();
        Mod::help_marker(_("Shine only: just the highlights and reflections, on black. Roughness: each material's roughness "
                           "as a colour (blue smooth .. red rough). Game's own highlight: these shaders with the game's "
                           "highlight formula, for checking that nothing else differs from the game."));
        if (ImGui::Button(_("Defaults"))) tuning = Tuning{};
        if (!st.error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), _("%d failed:"), st.failed);
            ImGui::BeginChild("errors", ImVec2(0.0f, 100.0f), true);
            ImGui::TextWrapped("%s", st.error.c_str());
            ImGui::EndChild();
        }
        ImGui::Unindent(Mod::lineIndent);
    }
    ImGui::PopID();
}

void config_load(const utility::Config& cfg) {
    enabled = g_cfg_enabled = cfg.get<bool>("pbr_lite").value_or(false);
    const Tuning d{};
    tuning.gain = cfg.get<float>("pbr_lite_gain").value_or(d.gain);
    tuning.fresnel = cfg.get<float>("pbr_lite_fresnel").value_or(d.fresnel);
    tuning.ambient = cfg.get<float>("pbr_lite_ambient").value_or(d.ambient);
    tuning.point = cfg.get<float>("pbr_lite_point").value_or(d.point);
    tuning.rough = cfg.get<float>("pbr_lite_rough").value_or(d.rough);
    tuning.base = cfg.get<float>("pbr_lite_base").value_or(d.base);
    tuning.base_rough = cfg.get<float>("pbr_lite_base_rough").value_or(d.base_rough);
    tuning.ambient_max = cfg.get<float>("pbr_lite_ambient_max").value_or(d.ambient_max);
    // not saved: for the debug server's `mods set` (test runs)
    view = std::clamp(cfg.get<int>("pbr_lite_view").value_or(view), 0, 3);
    // test runs: DMC4_PBR_LITE=1 turns it on (0 off) and DMC4_PBR_LITE_VIEW picks the view; the cfg keeps its values
    if (const char* v = test_switch("DMC4_PBR_LITE")) enabled = std::atoi(v) != 0;
    if (const char* v = test_switch("DMC4_PBR_LITE_VIEW")) view = std::clamp(std::atoi(v), 0, 3);
    if (test_switch("DMC4_NO_GFX")) enabled = false;
}

void config_save(utility::Config& cfg) {
    const bool forced = test_switch("DMC4_PBR_LITE") || test_switch("DMC4_NO_GFX");
    cfg.set<bool>("pbr_lite", forced ? g_cfg_enabled : enabled);
    cfg.set<float>("pbr_lite_gain", tuning.gain);
    cfg.set<float>("pbr_lite_fresnel", tuning.fresnel);
    cfg.set<float>("pbr_lite_ambient", tuning.ambient);
    cfg.set<float>("pbr_lite_point", tuning.point);
    cfg.set<float>("pbr_lite_rough", tuning.rough);
    cfg.set<float>("pbr_lite_base", tuning.base);
    cfg.set<float>("pbr_lite_base_rough", tuning.base_rough);
    cfg.set<float>("pbr_lite_ambient_max", tuning.ambient_max);
}

} // namespace pbr_lite
