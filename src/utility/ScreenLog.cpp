#include "ScreenLog.hpp"

namespace utility {
namespace {
struct ScreenLog {
    std::string logstring;
    ImU32 color;
};
std::vector<ScreenLog> g_strings;
std::mutex g_mutex;
constexpr ImU32 kQuietColor   = 0xFFF6FF00;
constexpr ImU32 kDefaultColor = 0xFFEC4EFF;
} // namespace

void screen(std::string&& str, ImU32 col) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (col != kQuietColor) {
        // netplay_test::log(str);
    }
    g_strings.emplace_back(ScreenLog{str, col});
}

// should be called inside imgui new frame scope
void screen_imgui_hook() {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 pos     = ImVec2(16.0f, 16.0f);
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto& string : g_strings) {
        dl->AddText(g_framework->m_imfont_main, 28.0f, pos, string.color, string.logstring.c_str());
        pos.y += 32.0f;
#ifdef _DEBUG
        if (string.color != kQuietColor) {
            printf("screen: %s\n", string.logstring.c_str());
        }
#else
        // static FILE* file;
        // static bool once = false;
        // if (!once) {
        //     file = std::fopen(fmt::format("screenlog{}.txt", GetCurrentProcessId()).c_str(), "w");
        //     once = true;
        // }
        // if(string.color != kQuietColor) {
        //     if (file) {
        //         fprintf(file, "screen: %s\n", string.logstring.c_str());
        //     }
        // }
#endif // _DEBUG
    }
}
// call at the end of the present hook to clear all logged screen msgs
void screen_imgui_flush() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_strings.clear();
}
} // namespace utility
