#pragma once

#include "../mod.hpp"

// VibrationFix: the pad rumble's fade (0x486190, sDevil4Pad's motor fades: a start and an end strength over a time)
// turns the time into milliseconds (time x 1000 / the frame rate) and divides the strength change by it, so a request
// whose time comes out under a millisecond (0, a NaN, a kind past the end of a player's pl_vibration table) crashed the
// game with an integer divide by zero at 0x4861E8 (the user, 2026-12-19, Ryu's shurikens on Mephistos). Always on: the
// time is held at 1 ms or more.
class VibrationFix : public Mod {
public:
    VibrationFix() = default;

    static uintptr_t jmp_ret;

    std::string get_mod_name() override { return "VibrationFix"; };
    std::optional<std::string> on_initialize() override;

private:
    std::unique_ptr<FunctionHook> hook;
};
