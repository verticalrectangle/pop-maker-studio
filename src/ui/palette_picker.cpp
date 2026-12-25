// Ready-made color palettes, in a popover beside the colors they fill.
#include "inspector.h"
#include "palette_presets.h"
#include <algorithm>
#include <cstring>

using namespace kit;

static ImU32 swatch(const float* c) { return ImGui::ColorConvertFloat4ToU32({c[0], c[1], c[2], 1.f}); }

bool palette_button(const char* id, std::span<float* const> slots, std::span<const char* const> slot_names) {
    static std::string s_query;
    static int s_tag = 0, s_slot = 0;
    static std::vector<int> s_shown;

    ImGui::PushID(id);
    if (button("Palettes", {.kind = Kind::Ghost, .icon = ico::palette, .tip = "Ready-made colors that go together"})) {
        s_slot = 0;
        ImGui::OpenPopup("palettes");
    }
    ImGui::SetNextWindowSize({312.f, 440.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.f, 12.f));
    const bool open = ImGui::BeginPopup("palettes");
    ImGui::PopStyleVar();
    if (!open) { ImGui::PopID(); return false; }

    bool changed = false;
    if (slots.size() > 1) {
        // Where a single color goes. A click on a palette's name fills all.
        std::vector<Seg> segs;
        for (size_t i = 0; i < slots.size(); ++i) segs.push_back({slot_names.empty() ? "" : slot_names[i]});
        s_slot = std::min(s_slot, (int)slots.size() - 1);
        segmented("slot", &s_slot, segs);
    }
    search("q", &s_query, "Search palettes");
    prop_label("Mood");
    select("tag", &s_tag, std::span<const char* const>(g_palette_tags, (size_t)g_n_palette_tags));

    s_shown.clear();
    for (int i = 0; i < g_n_palettes; ++i)
        if ((s_tag == 0 || !std::strcmp(g_palettes[i].tag, g_palette_tags[s_tag])) && lib_search_match(s_query, g_palettes[i].name)) s_shown.push_back(i);

    ImGui::BeginChild("list", {0.f, 0.f});
    if (s_shown.empty()) empty_state(ico::magnifying_glass, "Nothing found", "Try another word or mood.");
    constexpr float strip = 28.f, h = strip + 22.f;
    Grid grid(120.f);
    for (int i : s_shown) {
        const auto& p = g_palettes[i];
        grid.next();
        if (!ImGui::IsRectVisible({grid.cell_w(), h})) { ImGui::Dummy({grid.cell_w(), h}); continue; }
        ImGui::PushID(i);
        const bool hit = ImGui::InvisibleButton("palette", {grid.cell_w(), h}), hov = ImGui::IsItemHovered();
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax(), m = ImGui::GetIO().MousePos;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cw = (b.x - a.x) / (float)p.n;
        const int over = hov && m.y < a.y + strip ? std::clamp((int)((m.x - a.x) / cw), 0, p.n - 1) : -1;
        for (int k = 0; k < p.n; ++k) {
            const ImDrawFlags corners = (k == 0 ? ImDrawFlags_RoundCornersLeft : 0) | (k == p.n - 1 ? ImDrawFlags_RoundCornersRight : 0);
            const ImVec2 q0{a.x + cw * (float)k, a.y}, q1{a.x + cw * (float)(k + 1), a.y + strip};
            const float px[3] = {p.c[k][0] / 255.f, p.c[k][1] / 255.f, p.c[k][2] / 255.f};
            dl->AddRectFilled(q0, q1, swatch(px), radius::s, corners ? corners : ImDrawFlags_RoundCornersNone);
            if (k == over) dl->AddRect(q0, q1, hex(0xFFFFFF, 0.95f), radius::s, corners ? corners : ImDrawFlags_RoundCornersNone, 2.f);
        }
        draw_text(dl, Text::Caption, {a.x + 1.f, a.y + strip}, {b.x, b.y}, hov && over < 0 ? color::text : color::text_2, p.name);
        if (hit) {
            auto fill = [&](float* to, int k) { for (int j = 0; j < 3; ++j) to[j] = p.c[k][j] / 255.f; };
            if (over >= 0) {
                fill(slots[(size_t)s_slot], over);
                s_slot = (s_slot + 1) % (int)slots.size();   // next click fills the next one
            } else for (size_t k = 0; k < slots.size(); ++k) fill(slots[k], std::min((int)k, p.n - 1));
            changed = true;
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    ImGui::PopID();
    return changed;
}
