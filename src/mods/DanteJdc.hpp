#pragma once

#include "../mod.hpp"

class DanteJdc : public Mod {
public:
    DanteJdc() = default;

    static bool mod_enabled;
    static bool alt_input_enabled;
    static bool inertia_enabled;
    static bool hit_stop_enabled;
    static uintptr_t jmp_ret1;
    static uintptr_t jmp_ret2;
    static uintptr_t jmp_ret4;
    static uintptr_t jmp_ret5;
    static uintptr_t jmp_ret6;
    static uintptr_t jmp_ret7;
    static uintptr_t jmp_ret8;
    static uintptr_t jmp_ret9;
    static uintptr_t jmp_ret10;
    static uintptr_t jmp_ret11;
    static uintptr_t jmp_ret12;
    static uintptr_t jmp_ret13;
    static uintptr_t jmp_ret14;

    void toggle(bool enable);

    std::string get_mod_name() override { return "DanteJdc"; };
    std::vector<std::string> get_search_terms() override {
        return {"judgement cut", "jdc"};
    }
    std::optional<std::string> on_initialize() override;

    void on_config_load(const utility::Config& cfg) override;
    void on_config_save(utility::Config& cfg) override;

    void on_gui_frame(int display) override;

private:
    std::unique_ptr<Patch> patch1, patch2, patch_effect;
    std::unique_ptr<FunctionHook> hook1, hook2, hook4, hook5, hook6,
                                  hook7, hook8, hook9, hook10, hook11, hook12, hook13, hook14, hook_ext_setup, hook_ext_dtor;
};
