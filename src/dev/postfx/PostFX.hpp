#pragma once

#include "../../mod.hpp"
#include <cstdint>
#include <future>
#include <string>

struct IDirect3DDevice9;

// PostFX: screen passes the DX9 game doesn't have (SE's engine has them as filters: Vibed\RE\filters_se.md). Plan
// Vibed\PostFX\README.md. Step 1, ambient occlusion: drawn with the device directly, from a hook at the head of
// sRender::dispatchCommands' tag loop (0x8F4460), before the first main-scene tag of pass 6 (TRANSPARENT) or later, i.e.
// after the opaque scene and before effects and transparent meshes. It reads the frame's depth texture (sRender +0x1700C,
// Vibed\RE\depth_texture.md), writes occlusion into a target of its own, blurs it and multiplies it onto the scene's
// render target. The device's state is put back with a state block (render target and depth surface by hand: a state
// block doesn't hold them), so the game's own state cache stays right.
// Anti-aliasing: FXAA from a copy of the scene (StretchRect, which also resolves MSAA) back onto it, last in the pass.
// Step 5, contact shadows: in the same pass before the outlines, a short march toward the sun (the stage's uShadow light).
// Step 3, outlines: in the same pass after AO, ink lines from the depth (silhouettes and creases), multiplied onto the scene.
namespace post_fx {

struct Settings {
    bool  ao = false;
    float ao_strength = 4.0f;     // how dark a fully occluded corner gets
    float ao_radius = 120.0f;     // cm: how far occluders count
    bool  ao_temporal = true;     // steady over time: blended with last frame's at the same world point (reprojected)
    int   ao_view = 0;            // debug: 0 the picture, 1 the occlusion alone, 2 the depth (distance)
    bool  outline = true;         // part of the cel look: drawn only while cel shading is on (cel::settings.on)
    float outline_width = 1.5f;   // px at 1080 lines (scaled with the screen height)
    float outline_detail = 0.5f;  // 0 silhouettes only .. 1 every crease
    float outline_opacity = 1.0f;
    float outline_color[3] = { 0.0f, 0.0f, 0.0f };
    float outline_distance = 40.0f;   // m: lines fade out toward it
    bool  contact = false;        // contact shadows
    float contact_length = 40.0f; // cm: how far toward the sun the march looks
    float contact_darkness = 0.45f;   // 0.6 until 2026-11-23: "quite harsh" on top of the stage shadow
    bool  aa = false;             // FXAA, last in the pass (after the outlines)
    float aa_softness = 0.75f;    // FXAA's subpixel softening
    bool  highlight = true;       // outline the selected object (sdk/Selection)
    bool  ssr = true;             // screen-space reflections in the PBR materials (they trace; PostFX binds what they read)
    float ssr_strength = 1.0f;    // how much of the probe / SH reflection a found hit replaces
    bool  gi = false;             // bounce light: one bounce of last frame's picture, added before the AO
    float gi_strength = 1.0f;
    float gi_radius = 250.0f;     // cm: how far surfaces light each other
    bool  gi_view = false;        // debug: the bounce alone
    float highlight_color[3] = { 1.0f, 0.55f, 0.1f };
};
extern Settings settings;

struct Status {
    bool        hooked = false;
    bool        compiled = false;
    bool        from_file = false;
    std::string error;
    int         frames = 0;       // frames AO was drawn in (since start)
    int         width = 0, height = 0;
};
Status status();
// AfterImage's streak (its settings and gates are AfterImage's; PostFX draws it): a solid glowing streak of the players
// while their trail gates are open, from their models' object IDs in the frame's depth, carried with the camera, fading.
namespace streak {
// cycle: the Sandevistan look (each part of the streak the hue of when it was laid: hue now, 0-1) instead of rgb
void set(bool on, float opacity, float length_frames, const float rgb[3], bool cycle = false, float hue = 0.0f);
// the player's trail is open this tick, with the object IDs of his models (body, parts, ModelExtension attachments; at
// most kMaxIds), or closed (n = 0). Game thread.
constexpr int kMaxIds = 8;
// pos / prev_pos: his position this tick and the last (game cm): the streak fills what his silhouette swept over between
// joints: up to kMaxJoints world positions (xyz, game cm) on his models: a pixel is his only near one of them
constexpr int kMaxJoints = 24;
void emit(int player_index, const uint8_t* ids, int n, const float pos[3] = nullptr, const float prev_pos[3] = nullptr,
          const float* joints = nullptr, int joint_count = 0);
} // namespace streak

// The world point under a pixel, from the frame's depth texture (the object picker's first half; Vibed\PostFX\README.md
// "Object picker"). x, y are back-buffer pixels. The next frame's post pass (render thread) reads that one depth texel
// (a 1 x 1 StretchRect + GetRenderTargetData) and turns it into game world coordinates (cm) with that frame's camera.
// Blocks up to timeout_ms; not from the render thread. One request at a time (a second one gets "busy").
struct DepthSample {
    bool        ok = false;
    float       world[3] = {};
    float       distance = 0.0f;  // cm ahead of the camera
    int         texel[2] = {};    // the depth texel read
    int         id = 0;           // the object ID there (the depth texture's blue byte; 0 = none)
    uintptr_t   unit = 0;         // the model unit drawn with that ID
    std::string error;
};
DepthSample sample_world(int x, int y, int timeout_ms = 2000);
// The same without waiting (the in-game picker, which runs on the thread that draws): poll the future each frame. An
// invalid future when another sample is waiting.
std::shared_future<DepthSample> request_sample(int x, int y);
// What's selected is sdk/Selection's (shared with the picker, the debug server and the stage editor's lists): PostFX
// outlines it while settings.highlight.

// Screen-space reflections for the PBR materials: PbrMaterials calls this each time one of its shaders is bound (render
// thread). In the main scene's SOLID .. TRANSPARENT_NZ passes, with last frame's picture captured, it binds the frame's
// depth texture (s11) and that picture (s12, before the tone map, effects included) and sets c190-c199 (this frame's
// view-projection, the picture's, on / strength / thickness / reach, the projection's depth terms); otherwise c198.x = 0.
namespace ssr {
void on_bind(IDirect3DDevice9* dev);
}

// Other mods' drawing into the main scene once its opaque passes are done: called on the render thread at the first
// main-scene tag of pass 6 (TRANSPARENT) or later, whether PostFX's own passes are on or not (after its AO, contact
// shadows and GI, before its outlines and anti-aliasing), with the
// scene's render target and depth surface bound and the last opaque draw's vertex constants still set (gXfViewProj in
// c0-c3). The callback puts back whatever device state it changes. At most 4 (Grass).
using OpaqueCallback = void (*)(IDirect3DDevice9* dev);
void add_opaque_callback(OpaqueCallback fn);

} // namespace post_fx

class PostFX : public Mod {
public:
    PostFX() = default;
    std::string get_mod_name() override { return "PostFX"; };

    std::optional<std::string> on_initialize() override;
    void on_frame(fmilliseconds& dt) override;
    void on_gui_frame(int display) override;
    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;
    void on_reset() override;

    std::unique_ptr<FunctionHook> hook_tag;
    std::unique_ptr<FunctionHook> hook_tex;   // RTX Remix bridge: the albedo onto stage 0
};
