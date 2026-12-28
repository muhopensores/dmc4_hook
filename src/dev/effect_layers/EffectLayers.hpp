#pragma once

#include "../../mod.hpp"

// EffectLayers: the layered particle shader (format, maths and addresses: Vibed\RE\efl_layered_shader.md "Format v1").
//
// A .efl may end with an XLYR block (inside contentSize, found from its footer) that gives some of its records layer
// settings: a mask with its own scroll, a second colour layer, a noise warp, a dissolve with a burning edge. Albam writes
// it; stock files have none and draw exactly as before.
//
// How a listed record reaches its shader:
//   rEffectList::create_resource_infos 0xA3DD10 (right after load copies the content): the block is read and each entry
//     gets a settings slot (1-4095).
//   uEffectVFR::initGeneratorParam 0x96B655 (after the attribute bits are set): a generator of a listed record gets its
//     slot in bits 20-31 of its attribute word (Generator +0xDC). calcPrimMaterial copies the word into every prim, and
//     sPrim::drawTags hands it to setPrimitiveTechnique (no other code reads those bits).
//   sPrim::setPrimitiveTechnique 0xA35670 (wrapped): after the game picks XfPrim's permutation, a layered prim's is moved
//     to an index past XfPrim's table, whose entry names the stock vertex shader and a pixel shader record of ours: a copy
//     of the stock record (same parameter list, so the same textures and constants are bound) with our bytecode, one per
//     (slot, stock pixel shader). cTrans::newMaterial reads the table without a bound check on the permutation.
//   The record's D3D shader is created by the game on first use; when it is bound (PbrMaterials' bind hook, ps_bind) the
//     slot's constants go to c176-c187.
// Always on (the user, 2026-12-28: no toggle, no config key). The environment variable DMC4_EFFECT_LAYERS_OFF=1 turns it
// off for debugging (records with HIDE_STOCK then draw nothing, the rest stock).
class EffectLayers : public Mod {
public:
    EffectLayers() = default;
    std::string get_mod_name() override { return "EffectLayers"; };
    std::vector<std::string> get_search_terms() override { return {"effect", "particle", "mask", "dissolve", "layer", "shader"}; }

    static bool mod_enabled;

    std::optional<std::string> on_initialize() override;
    void on_frame(fmilliseconds& dt) override;
    void on_gui_frame(int display) override;

private:
    std::unique_ptr<FunctionHook> hook_load, hook_generator, hook_technique;
};
