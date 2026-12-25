// Panels, overlays and layout handles.
#include "kit_internal.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace kit {

// ── Panels ───────────────────────────────────────────────────────────────────

void group_label(const char* label) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return;
    std::string_view s(label, (size_t)(ImGui::FindRenderedTextEnd(label) - label));
    float w = ImGui::GetContentRegionAvail().x;
    ImVec2 p = win->DC.CursorPos;
    ImGui::ItemSize(ImVec2(w, 22.f), 0.f);
    draw_text(win->DrawList, Text::Label, p, {p.x + w, p.y + 22.f}, color::text_3, s);
}

bool section(const char* title, bool open_by_default, bool* on) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    // Keyed by title, not window: "Layout" stays closed across clip kinds.
    static std::unordered_map<ImGuiID, bool> s_open;
    bool& open = s_open.try_emplace(ImHashStr(title), open_by_default).first->second;

    std::string_view text(title, (size_t)(ImGui::FindRenderedTextEnd(title) - title));
    ImVec2 p = win->DC.CursorPos;
    float w = ImGui::GetContentRegionAvail().x;
    const float h = 34.f;
    ImRect bb(p, {p.x + w, p.y + h});
    ImGuiID id = win->GetID(title);
    ImGui::ItemSize(bb.GetSize(), 0.f);
    if (!ImGui::ItemAdd(bb, id)) return open;
    ImRect sw({bb.Max.x - 34.f, bb.Min.y}, bb.Max);
    bool over_switch = on && sw.Contains(GImGui->IO.MousePos);
    bool hov, held;
    if (ImGui::ButtonBehavior(bb, id, &hov, &held)) {
        if (over_switch) {
            *on = !*on;
            if (*on) open = true;
            ImGui::MarkItemEdited(id);
        } else open = !open;
    }
    ImDrawList* dl = win->DrawList;
    hline(dl, bb.Min.x, bb.Max.x, bb.Min.y);
    float cy = bb.GetCenter().y + 1.f, a = anim(id, hov);
    draw_icon(dl, open ? ico::caret_down : ico::caret_right, {bb.Min.x + 6.f, cy}, 12.f, mix(color::text_3, color::text, a));
    draw_text(dl, Text::Strong, {bb.Min.x + 18.f, bb.Min.y + 1.f}, {bb.Max.x - (on ? 40.f : 0.f), bb.Max.y + 1.f},
              mix(color::text, IM_COL32_WHITE, a), text);
    if (on) {
        float t = anim(id + 1, *on, motion::normal);
        ImVec2 m{bb.Max.x - 30.f, snap(cy - 9.f)};
        dl->AddRectFilled(m, {m.x + 30.f, m.y + 18.f}, ImGui::GetColorU32(mix(color::active, color::accent, t)), 9.f);
        dl->AddCircleFilled({m.x + 9.f + t * 12.f, m.y + 9.f}, 6.5f, ImGui::GetColorU32(mix(color::text_2, color::on_accent, t)));
    }
    return open;
}

bool empty_state(Icon ic, const char* title, const char* hint, const char* action) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float w = std::min(avail.x - 16.f, 260.f);
    float x0 = ImGui::GetCursorPosX() + (avail.x - w) * 0.5f;
    float hint_h = 0.f;
    if (hint) {
        TextStyle st = text_style(Text::Caption);
        hint_h = st.font->CalcTextSizeA(st.size, FLT_MAX, w, hint).y;
    }
    float need = 44.f + 24.f + hint_h + (action ? 16.f + metric::row : 0.f);
    gap(std::max(space::xl, (avail.y - need) * 0.42f));
    ImVec2 p = ImGui::GetCursorScreenPos();
    float cx = p.x + avail.x * 0.5f;
    draw_icon(win->DrawList, ic, {cx, p.y + 14.f}, 28.f, color::text_3);
    draw_text(win->DrawList, Text::Label, {cx - w * 0.5f, p.y + 40.f}, {cx + w * 0.5f, p.y + 60.f}, color::text, title, Align::Center);
    gap(64.f);
    if (hint) {
        // Wrapped and centred line by line.
        TextStyle st = text_style(Text::Caption);
        const char *s = hint, *end = hint + strlen(hint);
        ImVec2 q = ImGui::GetCursorScreenPos();
        while (s < end) {
            const char* e = st.font->CalcWordWrapPosition(st.size, s, end, w);
            if (e == s) ++e;
            draw_text(win->DrawList, Text::Caption, {cx - w * 0.5f, q.y}, {cx + w * 0.5f, q.y + st.size}, color::text_3,
                      std::string_view(s, (size_t)(e - s)), Align::Center);
            q.y += st.size + 2.f;
            s = e;
            while (s < end && (*s == ' ' || *s == '\n')) ++s;
        }
        gap(q.y - ImGui::GetCursorScreenPos().y);
    }
    if (!action) return false;
    gap(14.f);
    float bw = text_width(Text::Label, action) + 28.f;
    ImGui::SetCursorPosX(x0 + (w - bw) * 0.5f);
    return button(action, {.width = bw});
}

static Icon note_icon(Note k) {
    return k == Note::Ok ? ico::check_circle : k == Note::Warn ? ico::warning : k == Note::Error ? ico::warning_circle : ico::info;
}
static ImU32 note_color(Note k) {
    return k == Note::Ok ? color::ok : k == Note::Warn ? color::warn : k == Note::Error ? color::danger : color::text_2;
}

bool notice(Note kind, const char* message, const char* action) {
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    if (win->SkipItems) return false;
    float w = ImGui::GetContentRegionAvail().x, bw = action ? text_width(Text::Label, action) + 24.f : 0.f;
    TextStyle st = text_style(Text::Caption);
    bool below = action && w < 300.f;
    float tw = w - 44.f - (action && !below ? bw + 8.f : 0.f);
    float th = st.font->CalcTextSizeA(st.size, FLT_MAX, tw, message).y;
    float h = std::max(th, 18.f) + 16.f + (below ? metric::row + 8.f : 0.f);
    ImVec2 p = win->DC.CursorPos;
    ImU32 c = note_color(kind);
    win->DrawList->AddRectFilled(p, {p.x + w, p.y + h}, ImGui::GetColorU32(kind == Note::Info ? color::raised : fade(c, 0.10f)), radius::m);
    draw_icon(win->DrawList, note_icon(kind), {p.x + 18.f, p.y + 17.f}, 16.f, c);
    win->DrawList->AddText(st.font, st.size, {p.x + 34.f, p.y + 9.f}, ImGui::GetColorU32(color::text), message, nullptr, tw);
    bool hit = false;
    if (action) {
        ImGui::SetCursorScreenPos(below ? ImVec2(p.x + 34.f, p.y + h - metric::row - 8.f)
                                        : ImVec2(p.x + w - bw - 6.f, p.y + (h - metric::row) * 0.5f));
        ImGui::PushID(message);
        hit = button(action, {.width = bw});
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(p);
    ImGui::ItemSize(ImVec2(w, h), 0.f);
    return hit;
}

// ── Tooltips ─────────────────────────────────────────────────────────────────

void tip(const char* text, const char* shortcut) {
    if (!text || !*text || GImGui->ActiveId != 0) return;
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary | ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.f, 5.f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, radius::m);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, radius::m);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, hex(0x2A2A30));
    if (ImGui::BeginTooltip()) {
        {
            FontScope f(Text::Caption);
            ImGui::PushTextWrapPos(280.f);
            ImGui::TextUnformatted(text);
            ImGui::PopTextWrapPos();
            if (shortcut && *shortcut) {
                ImGui::SameLine(0.f, 10.f);
                ImGui::PushStyleColor(ImGuiCol_Text, color::text_3);
                ImGui::TextUnformatted(shortcut);
                ImGui::PopStyleColor();
            }
        }
        ImGui::EndTooltip();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// ── Sheets ───────────────────────────────────────────────────────────────────

bool sheet_begin(const char* id, const char* title, bool* open, const SheetOpts& o) {
    if (*open && !ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float w = std::min(o.width, ds.x - 48.f), max_h = ds.y - 48.f;
    ImGui::SetNextWindowPos({snap(ds.x * 0.5f), snap(ds.y * 0.46f)}, ImGuiCond_Always, {0.5f, 0.46f});
    if (o.height > 0.f) ImGui::SetNextWindowSize({w, std::min(o.height, max_h)});
    else {
        ImGui::SetNextWindowSize({w, 0.f});
        ImGui::SetNextWindowSizeConstraints({w, 0.f}, {w, max_h});
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.f, 18.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 12.f);
    bool shown = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    if (!shown) return false;
    if (!*open) { ImGui::CloseCurrentPopup(); ImGui::EndPopup(); return false; }

    ImVec2 p = ImGui::GetCursorScreenPos();
    float iw = ImGui::GetContentRegionAvail().x;
    draw_text(ImGui::GetWindowDrawList(), Text::Title, {p.x, p.y - 2.f}, {p.x + iw - 36.f, p.y + 26.f}, color::text, title);
    if (o.closable) {
        ImGui::SetCursorScreenPos({p.x + iw - metric::row + 6.f, p.y - 4.f});
        bool esc = GImGui->OpenPopupStack.Size == GImGui->BeginPopupStack.Size && ImGui::GetActiveID() == 0 &&
                   ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (icon_button("##close", ico::x, "Close", {.shortcut = "Esc", .icon_size = 16.f}) || esc) *open = false;
    }
    ImGui::SetCursorScreenPos({p.x, p.y + 30.f});
    if (o.subtitle) text_wrapped(Text::Body, o.subtitle, color::text_2);
    else gap(space::m);
    return true;
}
void sheet_footer(float buttons_w) {
    gap(space::l);
    if (buttons_w > 0.f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttons_w);
}
void sheet_end() { ImGui::EndPopup(); }

// ── Toasts ───────────────────────────────────────────────────────────────────

struct Toast { Note kind; std::string message, action; std::function<void()> fn; double born; float ttl; };
static std::deque<Toast> s_toasts;

void toast(Note kind, std::string message, const char* action, std::function<void()> fn) {
    // The same message again restarts the one on screen.
    for (Toast& t : s_toasts)
        if (t.message == message) { t.born = ImGui::GetTime() - 0.2; return; }
    if (s_toasts.size() >= 3) s_toasts.pop_front();
    s_toasts.push_back({kind, std::move(message), action ? action : "", std::move(fn), ImGui::GetTime(),
                        kind == Note::Error || action ? 7.f : 3.5f});
}

void toasts_draw() {
    if (s_toasts.empty()) return;
    keep_awake();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    double now = ImGui::GetTime();
    float y = ds.y - 28.f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.f, 6.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, radius::l);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, hex(0x26262B));
    int drop = -1;
    std::function<void()> run;
    for (int i = (int)s_toasts.size() - 1; i >= 0; --i) {
        Toast& t = s_toasts[(size_t)i];
        float age = (float)(now - t.born);
        float a = std::min(ImSaturate(age / 0.12f), ImSaturate((t.ttl - age) / 0.15f));
        if (age >= t.ttl) { drop = i; continue; }
        float tw = std::min(text_width(Text::Label, t.message), ds.x * 0.6f);
        float aw = t.action.empty() ? 0.f : text_width(Text::Label, t.action) + 28.f;
        float w = 12.f + 24.f + tw + 1.f + aw + 28.f + 12.f, h = 40.f;
        y -= h;
        char name[32];
        ImFormatString(name, sizeof name, "##toast%d", i);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
        ImGui::SetNextWindowPos({snap((ds.x - w) * 0.5f), snap(y + (1.f - a) * 6.f)});
        ImGui::SetNextWindowSize({w, h});
        ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoMove);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        draw_icon(dl, note_icon(t.kind), {p.x + 9.f, p.y + 14.f}, 18.f, note_color(t.kind), true);
        draw_text(dl, Text::Label, {p.x + 26.f, p.y}, {p.x + 27.f + tw, p.y + 28.f}, color::text, t.message);
        float x = p.x + 27.f + tw;
        if (!t.action.empty()) {
            ImGui::SetCursorScreenPos({x + 6.f, p.y});
            if (button(t.action.c_str(), {.kind = Kind::Ghost, .width = aw - 6.f})) { run = t.fn; drop = i; }
            x += aw;
        }
        ImGui::SetCursorScreenPos({x + 2.f, p.y + 2.f});
        if (icon_button("##x", ico::x, nullptr, {.size = 24.f, .icon_size = 14.f})) drop = i;
        // Reading it, or about to press its button, keeps it up.
        if (ImGui::IsWindowHovered()) t.born = std::max(t.born, now - (double)t.ttl + 1.5);
        ImGui::End();
        ImGui::PopStyleVar();
        y -= 8.f;
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    if (drop >= 0) s_toasts.erase(s_toasts.begin() + drop);
    if (run) run();
}

// ── Splitter ─────────────────────────────────────────────────────────────────

static ImGuiID s_split_hot = 0;
static int s_split_frame = -1;

bool splitter_active() { return s_split_hot != 0 && s_split_frame >= ImGui::GetFrameCount() - 1; }

bool splitter(const char* name, ImVec2 min, ImVec2 max, float* size, float lo, float hi, float def, int grow) {
    ImGuiContext& g = *GImGui;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    ImGuiID id = win->GetID(name);
    const bool vertical = max.y - min.y > max.x - min.x;   // a vertical line, dragged sideways
    ImRect bb(min, max);
    bb.Expand(vertical ? ImVec2(4.f, 0.f) : ImVec2(0.f, 4.f));
    static float s_grab = 0.f;
    float m = vertical ? g.IO.MousePos.x : g.IO.MousePos.y;

    bool active = g.ActiveId == id;
    bool hot = !active && g.ActiveId == 0 && bb.Contains(g.IO.MousePos) && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
               ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
    // Submitted before the panels it separates: taking the hover and active
    // ids here keeps their widgets from reacting to the same press.
    if (hot) ImGui::SetHoveredID(id);
    if (hot && g.IO.MouseClicked[0]) {
        if (g.IO.MouseClickedCount[0] == 2) *size = def;
        else {
            ImGui::SetActiveID(id, win);
            s_grab = m - (float)grow * *size;
            active = true;
        }
    }
    if (active) {
        ImGui::KeepAliveID(id);
        if (!g.IO.MouseDown[0]) { ImGui::ClearActiveID(); active = false; }
        else *size = (float)grow * (m - s_grab);
    }
    *size = ImClamp(*size, lo, std::max(lo, hi));
    if (hot || active) {
        ImGui::SetMouseCursor(vertical ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
        s_split_hot = id;
        s_split_frame = g.FrameCount;
    } else if (s_split_hot == id) s_split_hot = 0;
    float a = anim(id, hot || active);
    if (a > 0.f) {
        ImVec2 c = {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImU32 col = ImGui::GetColorU32(fade(active ? color::accent : color::accent_line, a));
        if (vertical) dl->AddRectFilled({c.x - 1.f, min.y}, {c.x + 1.f, max.y}, col);
        else          dl->AddRectFilled({min.x, c.y - 1.f}, {max.x, c.y + 1.f}, col);
    }
    return active;
}

}  // namespace kit
