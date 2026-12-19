#include "InputDisplay.hpp"
#include "../sdk/Devil4.hpp"
bool InputDisplay::mod_enabled = false;
float InputDisplay::inputFontScale = 1.0f;
ImVec2 InputDisplay::windowPos{ 0.0f, 0.0f };
static constexpr int columnCount = 7;
static constexpr float buttWidthScale = 3.0f;
static constexpr float buttHeightScale = 1.0f;
static constexpr float boobRadiusScale = 0.6f;
static constexpr float boobStartRow = 5.0f;
static constexpr float thighGap = 20.0f;

struct ButtGrid {
    uint32_t inputs;
    ImVec2 origin;
    ImVec2 screenOrigin;
    float buttWidth;
    float buttHeight;
    float boobRadius;
    float scale;
};

static void draw_butt(const ButtGrid& grid, int col, int row, uint32_t input) {
    const char* buttChara = "-";
    if (grid.inputs & input) {
        buttChara = "x";
    }
    float width = ImGui::CalcTextSize(buttChara).x;
    ImGui::SetCursorPos(ImVec2(grid.origin.x + col * grid.buttWidth + (grid.buttWidth - width) * 0.5f, grid.origin.y + row * grid.buttHeight));
    ImGui::TextUnformatted(buttChara);
}

static void draw_boob(const ButtGrid& grid, int side, float magnitude, float direction) {
    constexpr float maxtitude = 127.0f;
    const float middleX = grid.screenOrigin.x + (columnCount * 0.5f) * grid.buttWidth;
    const ImVec2 centre(middleX + side * (grid.boobRadius + thighGap * grid.scale * 0.5f), grid.screenOrigin.y + boobStartRow * grid.buttHeight + grid.boobRadius);
    float distanceFromCentre = (std::min)(magnitude / maxtitude, 1.0f) * grid.boobRadius;
    ImVec2 dot(centre.x - std::sin(direction) * distanceFromCentre, centre.y - std::cos(direction) * distanceFromCentre); // ty gpt chan
    ImDrawList* drawl = ImGui::GetWindowDrawList();
    drawl->AddCircle(centre, grid.boobRadius, IM_COL32(255, 255, 255, 120), 24, 1.0f * grid.scale);
    drawl->AddCircleFilled(dot, 3.0f * grid.scale, IM_COL32(255, 255, 255, 255));
}

void InputDisplay::on_frame(fmilliseconds& dt) {
    if (!mod_enabled) { return; }
    uPlayer_old* player = devil4_sdk::get_local_player();
    if (!player) { return; }

    ImGui::SetNextWindowPos(windowPos, ImGuiCond_Once);
    ImGui::Begin("Input Display", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration);
    windowPos = ImGui::GetWindowPos();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * inputFontScale);
    const float lineHeight = ImGui::GetTextLineHeightWithSpacing();
    ButtGrid grid{
        *(uint32_t*)player->inputHold,
        ImGui::GetCursorPos(),
        ImGui::GetCursorScreenPos(),
        (std::max)(ImGui::CalcTextSize("x").x, ImGui::CalcTextSize("-").x) * buttWidthScale, // x isn't the same size as - thanks capcom
        lineHeight * buttHeightScale,
        lineHeight * boobRadiusScale,
        inputFontScale
    };
    // column, row, input
    draw_butt(grid, 1, 0, 0x100);  // L2
    draw_butt(grid, 1, 1, 0x40);   // L1
    draw_butt(grid, 1, 2, 0x1000); // ^
    draw_butt(grid, 0, 3, 0x4000); // <
    draw_butt(grid, 2, 3, 0x8000); // >
    draw_butt(grid, 1, 4, 0x2000); // v
    draw_butt(grid, 3, 2, 0x8);    // select SHARE LMAO
    draw_butt(grid, 5, 0, 0x80);   // R2
    draw_butt(grid, 5, 1, 0x10);   // R1
    draw_butt(grid, 5, 2, 0x1);    // mgs triangle
    draw_butt(grid, 4, 3, 0x2);    // []
    draw_butt(grid, 6, 3, 0x600);  // o
    draw_butt(grid, 5, 4, 0x4);    // x
    draw_boob(grid, -1, player->lStickMagnitude, player->lStickDirection);
    draw_boob(grid,  1, player->rStickMagnitude, player->rStickDirection);
    ImGui::SetCursorPos(grid.origin);
    ImGui::Dummy(ImVec2(columnCount * grid.buttWidth, boobStartRow * grid.buttHeight + grid.boobRadius * 2.0f));
    ImGui::PopFont();
    ImGui::End();
}

void InputDisplay::on_gui_frame(int display) {
    if (display == DISPLAY_SYSTEM_A) {
        ImGui::Checkbox(_("Input Display"), &mod_enabled);
        if (mod_enabled) {
            ImGui::Indent(lineIndent);
            ImGui::SetNextItemWidth(sameLineItemWidth);
            ImGui::SliderFloat(_("Display Scale"), &inputFontScale, 0.5f, 4.0f, "%.1f");
            ImGui::Unindent(lineIndent);
        }
    }
}

// void InputDisplay::on_game_pause(bool toggle) {}
// bool InputDisplay::on_message(HWND wnd, UINT message, WPARAM wParam, LPARAM lParam) {}

std::optional<std::string> InputDisplay::on_initialize() {
    return Mod::on_initialize();
}

void InputDisplay::on_config_load(const utility::Config& cfg){
    mod_enabled = cfg.get<bool>("InputDisplay").value_or(false);
    inputFontScale = cfg.get<float>("InputDisplay_inputFontScale").value_or(1.0f);
    windowPos.x = cfg.get<float>("InputDisplay_windowPosX").value_or(0.0f);
    windowPos.y = cfg.get<float>("InputDisplay_windowPosY").value_or(0.0f);
}

void InputDisplay::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("InputDisplay", mod_enabled);
    cfg.set<float>("InputDisplay_inputFontScale", inputFontScale);
    cfg.set<float>("InputDisplay_windowPosX", windowPos.x);
    cfg.set<float>("InputDisplay_windowPosY", windowPos.y);
}
