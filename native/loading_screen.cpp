// Default picture for the fight loading screen (vi_runtime.cpp run_loading_screen): a ring of dots and a percentage.
// Weak: a port can replace it by defining the same function in another file.
// Called inside an ImGui frame on a black screen; must not touch game state or GX. Time-based animation
// (loading frames come about every 80 ms).
#include <imgui.h>
#include <cmath>
#include <cstdio>

extern "C" __attribute__((weak)) void MeleeNativeDrawLoading(float progress, double seconds) {
    auto* list = ImGui::GetForegroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float scale = display.y / 480.0f;
    const ImVec2 centre(display.x * 0.5f, display.y * 0.5f - 12.0f * scale);
    const float radius = 22.0f * scale;
    const int dots = 8;
    const int lead = static_cast<int>(seconds * 10.0) % dots;
    for (int i = 0; i < dots; ++i) {
        const float a = 6.2831853f * static_cast<float>(i) / dots - 1.5707963f;
        const int age = (lead - i + dots) % dots;
        const int alpha = 255 - age * 28;
        list->AddCircleFilled(ImVec2(centre.x + std::cos(a) * radius, centre.y + std::sin(a) * radius), 4.0f * scale,
                              IM_COL32(230, 230, 230, alpha < 40 ? 40 : alpha));
    }
    char text[48];
    std::snprintf(text, sizeof text, "Preparing fight  %d%%", static_cast<int>(progress * 100.0f + 0.5f));
    ImFont* font = ImGui::GetFont();
    const float size = 16.0f * scale;
    const ImVec2 extent = font->CalcTextSizeA(size, 1e9f, 0.0f, text);
    list->AddText(font, size, ImVec2(centre.x - extent.x * 0.5f, centre.y + radius + 14.0f * scale), IM_COL32(230, 230, 230, 255), text);
}
