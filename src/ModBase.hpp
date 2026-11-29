#pragma once
#include "imgui/imgui.h"
#include "utility/Patch.hpp"
#include "utility/FunctionHook.hpp"
#include "utility/Input.hpp"
#include "utility/Config.hpp"

#include "utility/MoFile.hpp"
#include "sdk/ReClass.hpp"

#include "ModFramework.hpp"
#include "Mutators.hpp"

class Mod {
public:

    Mod() = default;
    virtual ~Mod() = default;

    enum class ModType : std::uint8_t {
        REGULAR,
        SLOW
    };
    
    static constexpr float sameLineWidth     = 300.0f;
    static constexpr float sameLineItemWidth = sameLineWidth / 2;
    static constexpr float lineIndent        = 20.0f;

    //std::unique_ptr<utility::Hotkey> m_hotkey;
    std::vector<std::unique_ptr<utility::Hotkey>> m_hotkeys;

    virtual Mod::ModType get_mod_type() { return ModType::REGULAR; };

    virtual std::string get_mod_name() { return "UnknownMod"; };
    // can be used for ModValues, like Mod_ValueName
    virtual std::string generate_name(std::string_view name) { return std::string{ get_mod_name() } + "_" + name.data(); }

    static void help_marker(const char* desc) {
        ImGui::TextDisabled("(?)");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
            ImGui::TextUnformatted(desc);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    bool PendingCheckbox(const char* label, bool& pending, bool& enabled) {
        bool pending_style = (enabled != pending);

        if (pending_style) {
            const ImVec4& c = ImGui::GetStyle().Colors[ImGuiCol_HeaderHovered];
            ImGui::PushStyleColor(ImGuiCol_FrameBg, c);
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, c);
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, c);
        }

        bool changed = ImGui::Checkbox(label, &pending);

        if (pending_style)
            ImGui::PopStyleColor(3);

        return changed;
    }

    void install_patch_absolute(uintptr_t location, std::unique_ptr<Patch>& patch, const char* patch_bytes, uint8_t length) {
        spdlog::info("{}: Installing patch at {:x}.\n", get_mod_name().c_str(), location);
        patch.reset(nullptr);
        std::vector<int16_t> bytes;
        while (length > 0) {
            bytes.push_back((short)(*patch_bytes) & 0x00FF);
            patch_bytes++;
            length--;
        }
        patch = Patch::create(location, bytes, true);
        //patch.reset(Patch::create_raw(location, bytes, true));
    }

	void install_patch_offset(ptrdiff_t offset, std::unique_ptr<Patch>& patch, const char* patch_bytes, uint8_t length) {
        auto base = ModFramework::get_module().as<uintptr_t>();
        uintptr_t location = base + offset;
		spdlog::info("{}: Installing patch at {:x}.\n", get_mod_name().c_str(), location);
        patch.reset(nullptr);
        std::vector<int16_t> bytes;
        while (length > 0) {
            bytes.push_back((uint16_t)(*patch_bytes) & 0x00FFu); patch_bytes++;
            length--;
        }
        patch = Patch::create(location, bytes, true);
        //patch.reset(Patch::create_raw(location, bytes, true));
	}
    
     bool install_hook_offset(ptrdiff_t offset, std::unique_ptr<FunctionHook>& hook, void* detour, uintptr_t* ret, ptrdiff_t next_instruction_offset = 0) {
        auto base = ModFramework::get_module().as<uintptr_t>();
        uintptr_t location = base + offset;

	spdlog::info("{}: Installing hook at {:x}.\n", get_mod_name().c_str(), location);
        assert(!hook);
        
        hook = std::make_unique<FunctionHook>(location, detour);
        if (!hook->create()) {
            spdlog::error("Failed to create hook!");
            return false;
        }

        if (next_instruction_offset) {
            if (ret) {
                *ret = location + next_instruction_offset;
            }
        }
        else {
            if (ret) {
                *ret = hook->get_original();
            }
        }
        return true;
    }
    
    bool install_hook_absolute(uintptr_t location, std::unique_ptr<FunctionHook>& hook, void* detour, uintptr_t* ret, ptrdiff_t next_instruction_offset = 0) {
        assert(!hook);
		spdlog::info("{}: Installing hook at {:x}.\n", get_mod_name().c_str(), location);
        hook = std::make_unique<FunctionHook>(location, detour);
        if (!hook->create()) {
            spdlog::error("Failed to create hook!");
            return false;
        }

        if (next_instruction_offset) {
            if (ret) {
                *ret = location + next_instruction_offset;
            }
        }
        else {
            if (ret) {
                *ret = hook->get_original();
            }
        }
        return true;
    }

    virtual std::vector<std::string> get_search_terms() { return {get_mod_name()}; }

    virtual std::optional<std::string> on_initialize() { return std::nullopt; }
    // should be called from d3d hook
    virtual void on_frame(fmilliseconds& dt) {}
    // called only when imgui window displays
    virtual void on_gui_frame(int display = 0) {}

    virtual void on_config_load(const utility::Config& cfg) {}
    virtual void on_config_save(utility::Config& cfg) {}
    virtual void on_update_input(utility::Input& input) {}

    //game specific callbacks
    virtual void on_game_pause(bool toggle) {};
    virtual void on_stage_start() {};
    virtual void on_stage_end() {};
    virtual bool on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) { return true; };

    // texture stuff
    virtual void on_reset() {};
    virtual void after_reset() {};
    // twitch
    //virtual void on_twitch_command(std::size_t hash) {};
};
