#pragma once

#include <cstdint>

// The game's sword blur (uPlSwordBlur: Rebellion's, Red Queen's and Caliburn's trail; DX9 IDB types uPlSwordBlur::kParam,
// uEfctBlurHandler::kBaseParam) on any model. A uPlSwordBlur unit (line 0x14) makes one uEfctBlurHandler per level
// (line 0x15) at its setup: an effect (the .efl's generator GeneratorNo) drawn as a ribbon between two points of the
// parent model's joint JntBtm (JntTop -1: from Offset to Offset + Length along AxleType 0-5 = +Z -Z +Y -Y +X -X of
// it), remembering PosNum of them, DivNum segments between. Rebellion: ec005_99v0, joint 1, -30 .. 92.5 cm along +Z.
// It draws while the owner's motion has the second event table's bit 31 on, the flag uPlWpRevellion::update 0x839340
// reads (kMotSeqParam 0xC77838): on = the handlers start (state 1), off = they fade out (state 3).
namespace sword_blur {

// uEfctBlurHandler::kBaseParam, 0x8C bytes (the plugin API's dmc4_sword_blur)
struct Level {
    uint32_t generator;
    int32_t  joint_bottom, joint_top;   // joint NUMBERS of the parent model; top -1 = offset / length along the axis
    float    offset, length;            // cm
    int32_t  ot_offset;                 // draw-order offset (-1 in Rebellion's)
    uint32_t divisions, points;         // segments between two remembered points (2-30), points remembered
    uint32_t texture_type;              // 0-7
    uint32_t axis;                      // 0-5: +Z -Z +Y -Y +X -X of joint_bottom
    uint8_t  shrink, perge, pad[2];
    float    on_top[6];                 // alpha while on, top: start / add / end of colour 0, then of colour 1
    float    on_bottom[6];
    float    off_top[6];                // while fading out
    float    off_bottom[6];
};
static_assert(sizeof(Level) == 0x8C);

// A blur on `model` (an attachment of model_attach) for `owner` (a player): `efl` = game path without extension, 1-2
// levels. The blur unit, 0 when it couldn't be made. ModelAttach drives it (update) and kills it with the model.
uintptr_t create(uintptr_t model, uintptr_t owner, const char* efl, const Level* levels, int level_count);
// once a frame, after the owner's move: the flag on / off -> the handlers on / fading. `was_on` is the blur's state
// kept by the caller. Also keeps the owner's own sword blurs (Rebellion, Red Queen, Caliburn) hidden: this one replaces
// them (a class whose sword slot is a stand-in drew its hidden weapon's trail with the same flag).
void update(uintptr_t blur, uintptr_t owner, uint32_t& was_on);
// its handlers and itself die (uPlSwordBlur::kill, vtable slot 12)
void kill(uintptr_t blur);

} // namespace sword_blur
