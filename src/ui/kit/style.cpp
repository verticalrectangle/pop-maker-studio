// Fonts, ImGui style and the text primitives.
#include "kit_internal.h"
#include "../../engine_seams.h"   // typo_font_register / typo_font_clear
#include <misc/freetype/imgui_freetype.h>
#include <algorithm>
#include <cmath>

#include "inter_font.h"
#include "mono_font.h"
#include "ui_fonts.h"        // generated: assets/fonts/ui
#include "display_fonts.h"   // generated: display typefaces for on-canvas text
#include "cjk_font.h"        // generated: Japanese subset

// On-canvas text faces. The text renderer (engine) owns the pointers.
extern ImFont* g_font_black;
extern ImFont* g_font_cjk;

namespace kit {

Fonts fonts{};

static constexpr float kBody = 16.f;   // line height in UI units; Inter's em is 13.2 at this size

static ImFont* add_font(const unsigned char* data, unsigned size, float px, const ImFontConfig& base) {
    ImFontConfig cfg = base;
    cfg.FontDataOwnedByAtlas = false;
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF((void*)data, (int)size, px, &cfg);
}

static void load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    // Inter carries alternates in the private use area where the icons live.
    static const ImWchar no_pua[] = {0xE000, 0xF8FF, 0};
    ImFontConfig ui, merge, plain;
    ui.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
    ui.GlyphExcludeRanges = no_pua;
    merge.MergeMode = true;

    // UI face = Latin + Japanese + icons, so icons can sit inside strings.
    auto ui_face = [&](const unsigned char* data, unsigned size) {
        ImFont* f = add_font(data, size, kBody, ui);
        add_font(cjk_font_ttf, cjk_font_ttf_size, kBody, merge);
        ImFontConfig ic = merge;
        ic.GlyphOffset.y = 2.f;   // centres the icon box on the text's cap height
        add_font(font_phosphor_ttf, font_phosphor_ttf_size, kBody, ic);
        return f;
    };
    fonts.regular  = ui_face(inter_regular_ttf, inter_regular_ttf_size);
    fonts.medium   = ui_face(font_inter_medium_ttf, font_inter_medium_ttf_size);
    fonts.semibold = ui_face(font_inter_semibold_ttf, font_inter_semibold_ttf_size);
    fonts.num      = add_font(font_inter_tabular_ttf, font_inter_tabular_ttf_size, kBody, ui);
    add_font(inter_regular_ttf, inter_regular_ttf_size, kBody, merge);
    fonts.mono     = add_font(jetbrains_mono_regular_ttf, jetbrains_mono_regular_ttf_size, 18.f, plain);
    add_font(cjk_font_ttf, cjk_font_ttf_size, 18.f, merge);
    fonts.icon      = add_font(font_phosphor_ttf, font_phosphor_ttf_size, 18.f, plain);
    fonts.icon_fill = add_font(font_phosphor_fill_ttf, font_phosphor_fill_ttf_size, 18.f, plain);

    // Canvas text must match the phone's renderer, so these keep their own
    // configuration and never pick up UI hinting.
    g_font_black = add_font(inter_black_ttf, inter_black_ttf_size, 16.f, plain);
    add_font(cjk_font_ttf, cjk_font_ttf_size, 16.f, merge);
    g_font_cjk = add_font(cjk_font_ttf, cjk_font_ttf_size, 44.f, plain);
    typo_font_clear();
    for (int i = 0; i < g_n_embedded_fonts; ++i)
        typo_font_register(g_embedded_fonts[i].name,
                           add_font(g_embedded_fonts[i].data, g_embedded_fonts[i].size, 44.f, plain));

    io.FontDefault = fonts.regular;
}

static void apply_style() {
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    s.FontSizeBase      = kBody;
    s.WindowPadding     = {metric::pad, metric::pad};
    s.FramePadding      = {10.f, (metric::row - kBody) * 0.5f};
    s.ItemSpacing       = {space::s, space::s};
    s.ItemInnerSpacing  = {6.f, 4.f};
    s.IndentSpacing     = space::l;
    s.ScrollbarSize     = 10.f;
    s.ScrollbarPadding  = 3.f;
    s.ScrollbarRounding = radius::full;
    s.GrabMinSize       = 28.f;
    s.WindowRounding    = 0.f;
    s.ChildRounding     = 0.f;
    s.FrameRounding     = radius::m;
    s.GrabRounding      = radius::m;
    s.PopupRounding     = radius::l;
    s.TabRounding       = radius::m;
    s.WindowBorderSize  = 0.f;
    s.ChildBorderSize   = 0.f;
    s.FrameBorderSize   = 0.f;
    s.PopupBorderSize   = 1.f;
    s.TabBorderSize     = 0.f;
    s.TabBarBorderSize  = 0.f;
    s.SeparatorTextBorderSize = 1.f;
    s.DisabledAlpha     = 0.38f;
    s.HoverStationaryDelay = 0.10f;
    s.HoverDelayShort   = 0.15f;
    s.HoverDelayNormal  = 0.45f;
    s.CurveTessellationTol = 0.8f;
    s.CircleTessellationMaxError = 0.15f;

    auto set = [&](ImGuiCol i, ImU32 c) { s.Colors[i] = ImGui::ColorConvertU32ToFloat4(c); };
    set(ImGuiCol_Text, color::text);
    set(ImGuiCol_TextDisabled, color::text_3);
    set(ImGuiCol_WindowBg, color::floor);
    set(ImGuiCol_ChildBg, color::none);
    set(ImGuiCol_PopupBg, color::overlay);
    set(ImGuiCol_Border, color::line_strong);
    set(ImGuiCol_BorderShadow, color::none);
    set(ImGuiCol_FrameBg, color::raised);
    set(ImGuiCol_FrameBgHovered, color::hover);
    set(ImGuiCol_FrameBgActive, color::hover);
    set(ImGuiCol_TitleBg, color::overlay);
    set(ImGuiCol_TitleBgActive, color::overlay);
    set(ImGuiCol_TitleBgCollapsed, color::overlay);
    set(ImGuiCol_MenuBarBg, color::panel);
    set(ImGuiCol_ScrollbarBg, color::none);
    set(ImGuiCol_ScrollbarGrab, hex(0xFFFFFF, 0.12f));
    set(ImGuiCol_ScrollbarGrabHovered, hex(0xFFFFFF, 0.22f));
    set(ImGuiCol_ScrollbarGrabActive, hex(0xFFFFFF, 0.32f));
    set(ImGuiCol_CheckMark, color::accent);
    set(ImGuiCol_SliderGrab, color::text_2);
    set(ImGuiCol_SliderGrabActive, color::text);
    set(ImGuiCol_Button, color::raised);
    set(ImGuiCol_ButtonHovered, color::hover);
    set(ImGuiCol_ButtonActive, color::active);
    set(ImGuiCol_Header, color::accent_soft);
    set(ImGuiCol_HeaderHovered, color::hover);
    set(ImGuiCol_HeaderActive, color::active);
    set(ImGuiCol_Separator, color::line);
    set(ImGuiCol_SeparatorHovered, color::accent_line);
    set(ImGuiCol_SeparatorActive, color::accent);
    set(ImGuiCol_ResizeGrip, color::none);
    set(ImGuiCol_ResizeGripHovered, color::line_strong);
    set(ImGuiCol_ResizeGripActive, color::accent);
    set(ImGuiCol_InputTextCursor, color::accent);
    set(ImGuiCol_Tab, color::none);
    set(ImGuiCol_TabHovered, color::hover);
    set(ImGuiCol_TabSelected, color::raised);
    set(ImGuiCol_TabSelectedOverline, color::none);
    set(ImGuiCol_TabDimmed, color::none);
    set(ImGuiCol_TabDimmedSelected, color::raised);
    set(ImGuiCol_PlotLines, color::text_2);
    set(ImGuiCol_PlotLinesHovered, color::accent);
    set(ImGuiCol_PlotHistogram, color::accent);
    set(ImGuiCol_PlotHistogramHovered, color::accent_hover);
    set(ImGuiCol_TextSelectedBg, hex(0xB5A8FF, 0.32f));
    set(ImGuiCol_DragDropTarget, color::accent);
    set(ImGuiCol_NavCursor, color::accent);
    set(ImGuiCol_ModalWindowDimBg, color::scrim);
}

void init() {
    load_fonts();
    apply_style();
}

// ── Text ─────────────────────────────────────────────────────────────────────

TextStyle text_style(Text t) {
    switch (t) {
        case Text::Display:  return {fonts.semibold, 34.f};
        case Text::Title:    return {fonts.semibold, 22.f};
        case Text::Heading:  return {fonts.semibold, 17.f};
        case Text::Body:     return {fonts.regular, 16.f};
        case Text::Strong:   return {fonts.semibold, 16.f};
        case Text::Label:    return {fonts.medium, 15.f};
        case Text::Caption:  return {fonts.regular, 14.f};
        case Text::Micro:    return {fonts.medium, 13.f};
        case Text::Num:      return {fonts.num, 15.f};
        case Text::NumSmall: return {fonts.num, 13.f};
    }
    return {fonts.regular, 16.f};
}

FontScope::FontScope(Text t) { TextStyle s = text_style(t); ImGui::PushFont(s.font, s.size); }
FontScope::~FontScope() { ImGui::PopFont(); }

float text_width(Text t, std::string_view s) {
    if (s.empty()) return 0.f;
    TextStyle st = text_style(t);
    return st.font->CalcTextSizeA(st.size, FLT_MAX, 0.f, s.data(), s.data() + s.size()).x;
}

float px() {
    float d = ImGui::GetIO().DisplayFramebufferScale.x;
    return d > 0.f ? 1.f / d : 1.f;
}
float snap(float v) { float p = px(); return std::floor(v / p + 0.5f) * p; }

bool draw_text(ImDrawList* dl, Text t, ImVec2 min, ImVec2 max, ImU32 col, std::string_view s, Align align) {
    float box = max.x - min.x;
    if (s.empty() || box <= 0.f) return false;
    // Labels carry ImGui ids after "##".
    if (size_t h = s.find("##"); h != s.npos) s = s.substr(0, h);
    TextStyle st = text_style(t);
    const char *b = s.data(), *e = b + s.size();
    col = ImGui::GetColorU32(col);
    float w = st.font->CalcTextSizeA(st.size, FLT_MAX, 0.f, b, e).x;
    float y = snap(min.y + (max.y - min.y - st.size) * 0.5f - 0.7f);
    if (w <= box + 0.5f) {
        float x = min.x;
        if (align == Align::Center) x += (box - w) * 0.5f;
        if (align == Align::Right)  x += box - w;
        dl->AddText(st.font, st.size, {snap(x), y}, col, b, e);
        return false;
    }
    static constexpr const char* kDots = "\xe2\x80\xa6";
    float dots = st.font->CalcTextSizeA(st.size, FLT_MAX, 0.f, kDots).x;
    const char* cut = b;
    float cw = st.font->CalcTextSizeA(st.size, std::max(box - dots, 0.f), 0.f, b, e, &cut).x;
    while (cut > b && cut[-1] == ' ') --cut;
    if (cut > b) dl->AddText(st.font, st.size, {snap(min.x), y}, col, b, cut);
    dl->AddText(st.font, st.size, {snap(min.x + (cut > b ? cw : 0.f)), y}, col, kDots);
    return true;
}

void text(Text t, std::string_view s, ImU32 col, float max_w) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return;
    TextStyle st = text_style(t);
    float avail = max_w > 0.f ? max_w : ImGui::GetContentRegionAvail().x;
    float w = std::min(text_width(t, s), std::max(avail, 1.f));
    ImVec2 p = win->DC.CursorPos;
    p.y += win->DC.CurrLineTextBaseOffset;
    ImRect bb(p, {p.x + w, p.y + st.size});
    ImGui::ItemSize(bb.GetSize(), 0.f);
    if (!ImGui::ItemAdd(bb, 0)) return;
    if (draw_text(win->DrawList, t, bb.Min, bb.Max, col, s))
        tip(std::string(s).c_str());
}

void text_wrapped(Text t, std::string_view s, ImU32 col, float max_w) {
    FontScope f(t);
    float w = max_w > 0.f ? max_w : ImGui::GetContentRegionAvail().x;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(col));
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 0.f);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
    ImGui::TextUnformatted(s.data(), s.data() + s.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    gap(ImGui::GetStyle().ItemSpacing.y);
}

// ── Icons ────────────────────────────────────────────────────────────────────

void draw_icon(ImDrawList* dl, Icon icon, ImVec2 c, float size, ImU32 col, bool fill) {
    if (!icon) return;
    char u[4] = {(char)(0xE0 | (icon >> 12)), (char)(0x80 | ((icon >> 6) & 0x3F)), (char)(0x80 | (icon & 0x3F)), 0};
    dl->AddText(fill ? fonts.icon_fill : fonts.icon, size,
                {snap(c.x - size * 0.5f), snap(c.y - size * 0.5f)}, ImGui::GetColorU32(col), u, u + 3);
}

void icon(Icon ic, float size, ImU32 col, bool fill) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return;
    ImRect bb(win->DC.CursorPos, {win->DC.CursorPos.x + size, win->DC.CursorPos.y + size});
    ImGui::ItemSize(bb.GetSize(), 0.f);
    if (ImGui::ItemAdd(bb, 0)) draw_icon(win->DrawList, ic, bb.GetCenter(), size, col, fill);
}

}  // namespace kit
