#pragma once

namespace utility {
    void screen(std::string&& str, ImU32 col = 0xFFEC4EFF);
    void screen_imgui_hook();
    void screen_imgui_flush();
}