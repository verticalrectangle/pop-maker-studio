// The look library: every card is that look on the wearer's current face.
#include "ui.h"
#include <algorithm>
#include <cctype>

namespace studio {

using namespace kit;

static std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static bool matches(const makeup::LookInfo& l, const std::string& query, const std::string& tag) {
    if (tag == "mine" ? l.builtin : !tag.empty() && std::find(l.tags.begin(), l.tags.end(), tag) == l.tags.end()) return false;
    std::string text = lower(l.name);
    for (const auto& t : l.tags) text += " " + lower(t);
    // Every word has to be somewhere.
    size_t at = 0;
    const std::string q = lower(query);
    while (at < q.size()) {
        size_t end = q.find(' ', at);
        if (end == std::string::npos) end = q.size();
        if (end > at && text.find(q.substr(at, end - at)) == std::string::npos) return false;
        at = end + 1;
    }
    return true;
}

void look_menu(Session& s, const std::string& id) {
    const auto* l = s.info(id);
    if (!l) return;
    const bool here = id == s.look();
    if (here && menu_item(ico::floppy_disk, l->builtin ? "Save as new look…" : "Save", "Ctrl+S", l->dirty)) save_action(s);
    if (here && !l->builtin && menu_item(ico::floppy_disk_back, "Save as…", "Ctrl+Shift+S")) ui().name_sheet = true;
    if (here && menu_item(ico::arrow_counter_clockwise, "Undo all changes", nullptr, l->dirty)) s.revert();
    if (here) menu_line();
    if (menu_item(ico::copy, "Duplicate", here ? "Ctrl+D" : nullptr)) { s.duplicate(id); return; }
    if (menu_item(ico::pencil_simple, "Name and tags…", nullptr, !l->builtin)) ui().details_look = id;
    if (!here && menu_item(ico::square_split_horizontal, "Compare with this")) { s.compare = Compare::Look; s.compare_look = id; }
    menu_line();
    if (menu_item(ico::export_, "Export look…")) export_look(s, id);
    if (menu_item(ico::trash, "Delete", nullptr, !l->builtin, false, true)) s.remove(id);
}

bool look_choices(Session& s, const std::string& selected, std::string* picked, const std::function<bool(const std::string&)>& usable) {
    const auto looks = s.looks();
    const float row = metric::row_small + 2.f;
    picked->clear();
    ImGui::BeginChild("##looks", {200.f, std::min(row * (float)(looks.size() - 1) + 4.f, 312.f)}, 0, ImGuiWindowFlags_NoBackground);
    for (const auto& l : looks) {
        if (l.id == s.look()) continue;
        ImGui::PushID(l.id.c_str());
        const bool ok = !usable || usable(l.id);
        ImGui::BeginDisabled(!ok);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        if (ImGui::InvisibleButton("##look", {w, row})) *picked = l.id;
        const bool on = l.id == selected;
        if (ImGui::IsItemHovered()) ImGui::GetWindowDrawList()->AddRectFilled(p, {p.x + w, p.y + row}, color::hover, radius::s);
        if (on) draw_icon(ImGui::GetWindowDrawList(), ico::check, {p.x + 13.f, p.y + row * 0.5f}, 14.f, color::accent);
        draw_text(ImGui::GetWindowDrawList(), Text::Label, {p.x + 28.f, p.y}, {p.x + w - 4.f, p.y + row}, !ok ? color::text_off : on ? color::accent : color::text, l.name);
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (picked->empty()) return false;
    ImGui::CloseCurrentPopup();
    return true;
}

static void card_picture(ImDrawList* dl, const CardEvent& e, const makeup::LookInfo& l, unsigned tex) {
    const float w = e.pic_max.x - e.pic_min.x, h = e.pic_max.y - e.pic_min.y;
    if (tex) {
        // Cut the long side to the card.
        const float want = w / h, have = (float)Cards::kW / Cards::kH;
        ImVec2 u0{0.f, 0.f}, u1{1.f, 1.f};
        if (want > have) { const float k = have / want; u0.y = (1.f - k) * 0.5f; u1.y = u0.y + k; }
        else { const float k = want / have; u0.x = (1.f - k) * 0.5f; u1.x = u0.x + k; }
        dl->AddImageRounded((ImTextureID)tex, e.pic_min, e.pic_max, u0, u1, IM_COL32_WHITE, radius::m);
        return;
    }
    // No face yet: the look's own colours, nothing pretending to be a person.
    dl->AddRectFilled(e.pic_min, e.pic_max, color::raised, radius::m);
    const int n = (int)l.swatches.size();
    const float r = std::min(w * 0.11f, 14.f), step = r * 1.5f;
    for (int i = 0; i < n; ++i) {
        const ImVec2 c{e.pic_min.x + w * 0.5f + ((float)i - (float)(n - 1) * 0.5f) * step, e.pic_min.y + h * 0.5f};
        dl->AddCircleFilled(c, r + 1.5f, color::raised, 32);
        dl->AddCircleFilled(c, r, swatch(l.swatches[(size_t)i]), 32);
    }
}

void looks_panel(Session& s, ImVec2 size) {
    Ui& u = ui();
    const ImVec2 o = ImGui::GetWindowPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    draw_text(dl, Text::Heading, {o.x + metric::pad, o.y}, {o.x + size.x - 90.f, o.y + metric::header}, color::text, "Looks");
    ImGui::SetCursorPos({size.x - 40.f - 30.f, 6.f});
    if (icon_button("##import", ico::download_simple, "Import a look file, or drop it on the window")) import_look_dialog(s);
    ImGui::SetCursorPos({size.x - 40.f, 6.f});
    if (icon_button("##new", ico::plus, "New look from a bare face")) s.create();

    ImGui::SetCursorPos({metric::pad, metric::header + 2.f});
    search("##find", &u.search, "Search looks", size.x - 2.f * metric::pad);

    // Filters: only tags that some look has, the common ones first.
    std::map<std::string, int> count;
    bool mine = false;
    for (const auto& l : s.looks()) {
        mine |= !l.builtin;
        for (const auto& t : l.tags) if (!t.empty()) ++count[t];
    }
    std::vector<std::pair<int, std::string>> tags;
    for (const auto& [t, n] : count) tags.push_back({-n, t});
    std::sort(tags.begin(), tags.end());
    if (tags.size() > 6) tags.resize(6);
    if (!u.tag.empty() && u.tag != "mine" && !count.count(u.tag)) u.tag.clear();

    ImGui::SetCursorPos({metric::pad, metric::header + metric::row + 10.f});
    ImGui::BeginChild("##filters", {size.x - 2.f * metric::pad, metric::row_small + 4.f}, 0,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.f) ImGui::SetScrollX(ImGui::GetScrollX() - ImGui::GetIO().MouseWheel * 40.f);
    if (chip("All", u.tag.empty())) u.tag.clear();
    if (mine) { ImGui::SameLine(0.f, space::xs); if (chip("Mine", u.tag == "mine")) u.tag = u.tag == "mine" ? "" : "mine"; }
    for (const auto& [n, t] : tags) {
        ImGui::SameLine(0.f, space::xs);
        if (chip((sentence(t) + "##" + t).c_str(), u.tag == t)) u.tag = u.tag == t ? "" : t;
    }
    ImGui::EndChild();

    ImGui::SetCursorPos({0.f, metric::header + 2.f * metric::row + 14.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metric::pad, 2.f));
    ImGui::BeginChild("##cards", {size.x, size.y - ImGui::GetCursorPosY()}, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    int shown = 0;
    const std::vector<makeup::LookInfo> looks = s.looks();   // the menu below may change the library
    std::string selected, menu;
    auto group = [&](bool builtin) {
        Grid grid(92.f, space::s);
        for (const auto& l : looks) {
            if (l.builtin != builtin || !matches(l, u.search, u.tag)) continue;
            ++shown;
            grid.next();
            std::string tagline;
            for (const auto& t : l.tags) { if (tagline.size() > 18) break; tagline += (tagline.empty() ? "" : ", ") + t; }
            tagline = sentence(tagline);
            const float w = grid.cell_w();
            Card c{.w = w, .h = std::round(w * 1.22f) + 42.f, .title = l.name, .subtitle = tagline.empty() ? std::string_view(" ") : tagline,
                   .selected = l.id == s.look(), .picture_h = std::round(w * 1.22f)};
            ImGui::PushID(l.id.c_str());
            ImGui::SetNextItemAllowOverlap();
            const CardEvent e = card_begin("##card", c);
            const bool visible = ImGui::IsItemVisible(), over = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseHoveringRect(e.pic_min, e.pic_max),
                       hot = over || ImGui::IsPopupOpen("look");
            if (visible) card_picture(dl = ImGui::GetWindowDrawList(), e, l, u.cards.get(l.id));
            card_end(e, c);
            if (visible && l.dirty) {
                // Unsaved: a dot on the picture, explained on hover.
                const ImVec2 d{e.pic_min.x + 13.f, e.pic_min.y + 13.f};
                dl->AddCircleFilled(d, 7.f, hex(0x000000, 0.55f), 20);
                dl->AddCircleFilled(d, 4.f, color::warn, 16);
            }
            if (e.clicked) selected = l.id;
            if (e.context) menu = l.id;
            if (l.dirty) tip("Changed, not saved yet");
            if (hot) {
                dl->AddRectFilled({e.pic_max.x - 30.f, e.pic_min.y + 4.f}, {e.pic_max.x - 4.f, e.pic_min.y + 30.f}, hex(0x000000, 0.5f), radius::m);
                ImGui::SetCursorScreenPos({e.pic_max.x - 30.f, e.pic_min.y + 4.f});
                if (icon_button("##more", ico::dots_three, "More", {.size = 26.f, .icon_size = 18.f, .col = color::text})) menu = l.id;
                // The grid places the next card beside the last item: be the card again.
                ImGui::SetCursorScreenPos(e.pic_min);
                ImGui::Dummy({c.w, c.h});
            }
            if (menu == l.id) ImGui::OpenPopup("look");
            if (menu_begin("look")) { look_menu(s, l.id); menu_end(); }
            ImGui::PopID();
        }
    };
    const bool both = mine && u.tag != "mine";
    auto any = [&](bool builtin) {
        return std::any_of(looks.begin(), looks.end(), [&](const auto& l) { return l.builtin == builtin && matches(l, u.search, u.tag); });
    };
    if (mine && any(false)) {
        if (both) group_label("Yours");
        group(false);
        if (both && any(true)) { gap(space::s); group_label("Included"); }
    }
    if (any(true)) group(true);
    if (!shown && empty_state(ico::magnifying_glass, "No looks found", "Try another word or tag.", "Show all")) { u.search.clear(); u.tag.clear(); }
    gap(space::l);
    ImGui::EndChild();
    if (!selected.empty()) s.select(selected);
}

}  // namespace studio
