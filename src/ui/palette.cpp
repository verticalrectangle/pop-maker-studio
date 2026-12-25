#include "palette.h"
#include "commands.h"
#include "library.h"
#include "kit/kit.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

static bool s_open = false, s_focus = false;
static std::string s_query;
static int s_cursor = 0;
static std::vector<std::string> s_recent;       // titles, newest first

void palette_open() { s_open = true; s_focus = true; s_query.clear(); s_cursor = 0; }
bool palette_visible() { return s_open; }

namespace {

struct Hit {
    const Command* cmd = nullptr;
    const LibraryEntry* item = nullptr;
    int score = 0;
};

// Letters of `q` in order inside `s`; word starts and runs score higher.
// Returns -1 when it does not match.
int fuzzy(std::string_view q, std::string_view s) {
    int score = 0, run = 0;
    size_t i = 0;
    for (size_t k = 0; k < s.size() && i < q.size(); ++k) {
        if (std::tolower((unsigned char)s[k]) == std::tolower((unsigned char)q[i])) {
            bool start = k == 0 || s[k - 1] == ' ' || s[k - 1] == '-';
            score += 1 + (start ? 8 : 0) + run * 3;
            if (k == i) score += 2;
            ++run; ++i;
        } else run = 0;
    }
    return i == q.size() ? score * 4 - (int)s.size() / 4 : -1;
}

// Every word of the query must match the title, or a search term at a lower rank.
int rank(const std::string& q, std::string_view title, std::string_view words) {
    int total = 0;
    size_t b = 0;
    while (b < q.size()) {
        size_t e = q.find(' ', b);
        if (e == q.npos) e = q.size();
        std::string_view w(q.data() + b, e - b);
        if (!w.empty()) {
            int t = fuzzy(w, title), alt = -1;
            // Loose letters are only useful in titles; other terms need a real prefix.
            for (size_t p = 0; p < words.size();) {
                size_t n = words.find(' ', p);
                if (n == words.npos) n = words.size();
                std::string_view term = words.substr(p, n - p);
                if (term.size() >= w.size() &&
                    std::equal(w.begin(), w.end(), term.begin(), [](char a, char c) { return std::tolower((unsigned char)a) == std::tolower((unsigned char)c); }))
                    alt = 6;
                p = n + 1;
            }
            int best = std::max(t, alt);
            if (best < 0) return -1;
            total += best;
        }
        b = e + 1;
    }
    return total;
}

void remember(const std::string& name) {
    std::erase(s_recent, name);
    s_recent.insert(s_recent.begin(), name);
    if (s_recent.size() > 5) s_recent.resize(5);
}

}  // namespace

void palette_draw(AppState& state) {
    if (!s_open) return;
    using namespace kit;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float w = std::min(600.f, ds.x - 48.f), row = 34.f;
    const float list_h = std::min(row * 11.f, ds.y * 0.6f);

    std::vector<Hit> hits;
    const auto& lib = library_entries(state);
    if (s_query.empty()) {
        for (const std::string& r : s_recent) {
            for (const Command& c : commands()) if (r == c.title) hits.push_back({&c});
            for (const LibraryEntry& e : lib) if (r == e.name) { hits.push_back({nullptr, &e}); break; }
        }
        for (const Command& c : commands())
            if (std::none_of(hits.begin(), hits.end(), [&](const Hit& h) { return h.cmd == &c; })) hits.push_back({&c});
    } else {
        for (const Command& c : commands())
            if (int s = rank(s_query, c.title, c.words); s >= 0) hits.push_back({&c, nullptr, s + 3});
        for (const LibraryEntry& e : lib)
            if (int s = rank(s_query, e.name, e.words); s >= 0) hits.push_back({nullptr, &e, s});
        std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    }
    s_cursor = std::clamp(s_cursor, 0, std::max(0, (int)hits.size() - 1));

    ImGui::OpenPopup("##palette");
    ImGui::SetNextWindowPos({ds.x * 0.5f, std::max(60.f, ds.y * 0.14f)}, ImGuiCond_Always, {0.5f, 0.f});
    ImGui::SetNextWindowSize({w, 0.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 12.f);
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 0.f);
    bool begun = ImGui::BeginPopupModal("##palette", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    if (!begun) { ImGui::PopStyleVar(); return; }

    int step = (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : 0) - (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? 1 : 0);
    if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) step = 8;
    if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) step = -8;
    bool moved = step != 0;
    if (moved && !hits.empty()) s_cursor = std::clamp(s_cursor + step, 0, (int)hits.size() - 1);
    bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                 (ImGui::IsMouseClicked(0) && !ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    draw_icon(dl, ico::magnifying_glass, {p.x + 24.f, p.y + 25.f}, 18.f, color::text_3);
    ImGui::SetCursorScreenPos({p.x + 38.f, p.y + 9.f});
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, 0);
    ImGui::PushFont(fonts.regular, 18.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.f, 7.f));
    ImGui::SetNextItemWidth(w - 54.f);
    if (s_focus || !ImGui::IsAnyItemActive()) { ImGui::SetKeyboardFocusHere(); s_focus = false; }
    std::string before = s_query;
    char buf[96];
    snprintf(buf, sizeof buf, "%s", s_query.c_str());
    if (ImGui::InputTextWithHint("##q", "Search commands, effects and panels", buf, sizeof buf)) { s_query = buf; s_cursor = 0; moved = true; }
    ImGui::PopStyleVar();
    ImGui::PopFont();
    ImGui::PopStyleColor(3);
    hline(dl, p.x, p.x + w, p.y + 50.f, color::line_strong);
    ImGui::SetCursorScreenPos({p.x, p.y + 51.f});

    const Hit* run = nullptr;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.f, 6.f));
    ImGui::BeginChild("##list", {w, hits.empty() ? 120.f : std::min(list_h, row * (float)hits.size() + 12.f)}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    if (hits.empty()) empty_state(ico::magnifying_glass, "Nothing found", "Try a shorter word.");
    static ImVec2 s_mouse{};
    ImVec2 m = ImGui::GetIO().MousePos;
    bool mouse_moved = m.x != s_mouse.x || m.y != s_mouse.y;
    s_mouse = m;
    ImGuiListClipper clip;
    clip.Begin((int)hits.size(), row);
    if (moved && !hits.empty()) clip.IncludeItemByIndex(s_cursor);
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
            const Hit& h = hits[(size_t)i];
            bool on = !h.cmd || command_enabled(state, *h.cmd);
            ImGui::PushID(i);
            ImVec2 a = ImGui::GetCursorScreenPos();
            float rw = ImGui::GetContentRegionAvail().x;
            if (ImGui::InvisibleButton("##row", {rw, row}) && on) run = &h;
            if (ImGui::IsItemHovered() && mouse_moved) s_cursor = i;
            ImVec2 b{a.x + rw, a.y + row};
            ImDrawList* ldl = ImGui::GetWindowDrawList();
            if (i == s_cursor) {
                ldl->AddRectFilled(a, b, hex(0xFFFFFF, 0.08f), radius::m);
                if (moved) ImGui::SetScrollHereY(step > 0 ? 0.9f : step < 0 ? 0.1f : 0.f);
            }
            ImU32 fg = on ? color::text : color::text_off;
            draw_icon(ldl, h.cmd ? h.cmd->icon : h.item->icon, {a.x + 20.f, a.y + row * 0.5f}, 18.f, on ? color::text_2 : color::text_off);
            const char* right = h.cmd ? command_keys(*h.cmd) : h.item->group;
            float rt = right ? text_width(Text::Caption, right) + 16.f : 0.f;
            draw_text(ldl, Text::Body, {a.x + 40.f, a.y}, {b.x - rt - 8.f, b.y}, fg, h.cmd ? std::string_view(h.cmd->title) : std::string_view(h.item->name));
            if (right) draw_text(ldl, Text::Caption, {b.x - rt, a.y}, {b.x - 10.f, b.y}, color::text_3, right, Align::Right);
            ImGui::PopID();
        }
    ImGui::EndChild();
    if (enter && !hits.empty() && (!hits[(size_t)s_cursor].cmd || command_enabled(state, *hits[(size_t)s_cursor].cmd)))
        run = &hits[(size_t)s_cursor];
    if (run || close) { s_open = false; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
    ImGui::PopStyleVar();
    if (run) {
        remember(run->cmd ? run->cmd->title : run->item->name);
        if (run->cmd) run->cmd->run(state);
        else          run->item->add(state);
    }
}
