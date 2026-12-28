#pragma once

#include <string>

struct IDirect3DDevice9;
struct IDirect3DPixelShader9;
namespace utility { class Config; }

// pbr_lite: "PBR-lite" for the game's own materials (Vibed\PBR\README.md "Vanilla PBR-lite"). No file changes: the pixel
// shaders of tXfMaterialStandard's lit SPECULAR_STANDARD permutations (28 shaders, about two thirds of the game's lit
// materials) are replaced by material_lite.inc, which is the stock shader term for term except the specular: the lights'
// Blinn-Phong highlights become GGX ones (roughness from SpecularPow, the stock peak kept), the 4 point lights get
// highlights, every surface gets a base reflectance (the game's masks leave cloth, skin, hair and wood without any), the
// ambient light is reflected, and all of it is added in linear light (in the game's gamma-space sum a few percent can't
// be seen). Off by default. Seen in the game 2026-11-30 (room 6: Vibed\PBR\lite_shots).
// Part of the PbrMaterials mod (its frame, bind hook, panel and config call these); the replacing is ps_swap's.
namespace pbr_lite {

extern bool enabled;
extern int  view;           // 0 off, 1 the specular alone, 2 roughness, 3 the stock specular (must look like the game's)

// Live, through pixel shader registers c221 - c223 (c222.w = 2 = written); the defaults are the shader's own defines.
struct Tuning {
    float gain = 1.0f;      // the lights' highlights
    float fresnel = 1.0f;   // how much highlights and the ambient reflection grow toward grazing angles (0 none .. 1 Schlick)
    float ambient = 1.0f;   // the reflection of the ambient light
    float point = 1.0f;     // the point lights' highlights (0 = none, as the game)
    float rough = 1.0f;     // scales the roughness taken from SpecularPow
    float base = 1.0f;      // the reflectance every surface has at least, in units of 4 % (0 = the game's own shine only)
    float base_rough = 0.65f;   // the roughness of that base where a material has no shine of its own
    float ambient_max = 0.08f;  // the most the ambient reflection adds to a pixel, in scene values (0 = no limit)
};
extern Tuning tuning;

void request_compile();                                     // any thread
void update(IDirect3DDevice9* device);                      // render thread, every frame
void on_bind(IDirect3DDevice9* device, IDirect3DPixelShader9* ps);   // sRender's thread: a pixel shader is being bound
// sRender's thread: a pixel-shader texture is being bound (PbrMaterials' hook at 0x8F5493); keeps c188.x = 1 while the cube
// slot holds the game's DefaultCube_CM, so the lite shader leaves screen-space reflections off for that material
void __stdcall on_set_texture(IDirect3DDevice9* device, unsigned stage, void* texture);
void draw_gui();                                            // Graphics tab > Materials
void config_load(const utility::Config& cfg);
void config_save(utility::Config& cfg);

} // namespace pbr_lite
