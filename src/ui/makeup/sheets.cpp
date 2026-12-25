// Sheets and dialogs: pairing the phone, naming looks, files.
#include "ui.h"
#include "../project_actions.h"
#include "../../filepicker.h"
#include "stb_image_write.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;

namespace studio {

using namespace kit;
using makeup::LinkState;

// ── Phone ────────────────────────────────────────────────────────────────────

void phone_button(Session& s) {
    const auto& l = s.link();
    const bool live = l.state == LinkState::Connected;
    const char* tip = live ? "The phone shows the same look" : l.state == LinkState::Waiting ? "Waiting for the phone" : "Work on your live face";
    if (icon_button("##phone", live ? ico::device_mobile_camera : ico::device_mobile, tip, {.size = 32.f, .fill = live, .col = live ? color::ok : 0})) {
        if (!live) s.link_start();
        ui().phone_sheet = true;
    }
    if (l.state == LinkState::Waiting) {
        const ImVec2 m = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddCircleFilled({m.x - 7.f, m.y - 8.f}, 3.f, color::warn, 12);
    }
}

static void qr(const makeup::LinkPairing& p, float side) {
    const ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, {a.x + side, a.y + side}, IM_COL32_WHITE, radius::l);
    const int n = p.size + 8;                      // four modules of quiet zone all round
    const float m = std::max(px(), std::floor(side / (float)n / px()) * px());   // whole pixels: sharp edges scan
    const float o = snap((side - m * (float)n) * 0.5f) + 4.f * m;
    const ImDrawListFlags flags = dl->Flags;
    dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
    for (int y = 0; y < p.size; ++y)
        for (int x = 0; x < p.size;) {
            if (!p.modules[(size_t)(y * p.size + x)]) { ++x; continue; }
            int e = x;
            while (e < p.size && p.modules[(size_t)(y * p.size + e)]) ++e;
            dl->AddRectFilled({a.x + o + (float)x * m, a.y + o + (float)y * m}, {a.x + o + (float)e * m, a.y + o + (float)(y + 1) * m}, IM_COL32_BLACK);
            x = e;
        }
    dl->Flags = flags;
    ImGui::Dummy({side, side});
}

static void fact(const char* name, const std::string& value) {
    prop_label(name);
    text(Text::Num, value);
}

static void phone_sheet(Session& s) {
    Ui& u = ui();
    static LinkState s_was = LinkState::Off;
    const auto& l = s.link();
    // The face on the stage says it worked; the sheet is in the way.
    if (u.phone_sheet && s_was == LinkState::Waiting && l.state == LinkState::Connected) u.phone_sheet = false;
    s_was = l.state;
    const bool live = l.state == LinkState::Connected;
    if (!sheet_begin("##phone", live ? l.device.c_str() : "Link your iPhone", &u.phone_sheet, {.width = 440.f})) return;
    if (live) {
        text_wrapped(Text::Body, "Both screens show the same look on the same face. Change it on either one.");
        gap(space::s);
        fact("Pictures", std::to_string((int)(l.fps + 0.5)) + " a second");
        fact("Delay", std::to_string((int)(l.latency_ms + 0.5)) + " ms");
    } else if (l.state == LinkState::Off) {
        text_wrapped(Text::Body, l.message.empty() ? "The link is off." : l.message);
        gap(space::s);
        if (button("Turn on", {.kind = Kind::Primary, .icon = ico::link})) s.link_start();
    } else {
        text_wrapped(Text::Body, "On your iPhone open the makeup studio, tap the computer button and point the camera at this code.");
        gap(space::s);
        const auto p = s.pairing();
        const float side = 320.f, w = ImGui::GetContentRegionAvail().x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (w - side) * 0.5f);
        if (p && p->size > 0) qr(*p, side);
        else {
            const ImVec2 a = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(a, {a.x + side, a.y + side}, color::raised, radius::l);
            draw_text(ImGui::GetWindowDrawList(), Text::Label, a, {a.x + side, a.y + side}, color::text_2, "This computer is not on a network", Align::Center);
            ImGui::Dummy({side, side});
        }
        gap(space::s);
        const ImVec2 c = ImGui::GetCursorScreenPos();
        spinner(ImGui::GetWindowDrawList(), {c.x + 8.f, c.y + 10.f}, 6.f);
        draw_text(ImGui::GetWindowDrawList(), Text::Label, {c.x + 24.f, c.y}, {c.x + w, c.y + 20.f}, color::text_2, "Waiting. Both need to be on the same Wi-Fi.");
        ImGui::Dummy({w, 20.f});
        if (!l.hint.empty()) {
            gap(space::xs);
            if (notice(Note::Warn, l.hint.c_str(), l.hint_command.empty() ? nullptr : "Copy command")) {
                ImGui::SetClipboardText(l.hint_command.c_str());
                toast(Note::Ok, "Copied. Paste it in a terminal.");
            }
            if (!l.hint_command.empty()) {
                const ImVec2 q = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(q, {q.x + w, q.y + 28.f}, color::floor, radius::m);
                ImGui::PushFont(fonts.mono, 12.f);
                ImGui::GetWindowDrawList()->PushClipRect(q, {q.x + w - 8.f, q.y + 28.f}, true);
                ImGui::GetWindowDrawList()->AddText({q.x + 10.f, q.y + 7.f}, color::text_2, l.hint_command.c_str());
                ImGui::GetWindowDrawList()->PopClipRect();
                ImGui::PopFont();
                ImGui::Dummy({w, 28.f});
            }
        } else if (!l.message.empty()) {
            gap(space::xs);
            notice(Note::Info, l.message.c_str());
        }
    }
    static bool s_forget = false;
    if (l.state != LinkState::Off) {
        gap(space::m);
        if (!s_forget) {
            if (button("Turn off link", {.icon = ico::link_break})) { s.link_stop(); u.phone_sheet = false; }
            ImGui::SameLine(0.f, space::s);
            if (button("Forget phone…", {.kind = Kind::Ghost})) s_forget = true;
        } else {
            text_wrapped(Text::Body, "The phone will have to scan a new code to connect again.");
            if (button("Forget phone", {.kind = Kind::Danger})) { s.link_forget(); s_forget = false; }
            ImGui::SameLine(0.f, space::s);
            if (button("Keep", {.kind = Kind::Ghost})) s_forget = false;
        }
    }
    if (!u.phone_sheet) s_forget = false;
    sheet_end();
}

// ── Naming ───────────────────────────────────────────────────────────────────

void save_action(Session& s) {
    const auto& l = s.current();
    if (l.id.empty()) return;
    if (l.builtin) ui().name_sheet = true;
    else if (l.dirty) s.save();
}

static void name_sheet(Session& s) {
    Ui& u = ui();
    static std::string s_name;
    static bool s_open = false;
    if (u.name_sheet && !s_open) s_name = (s.current().builtin ? "My " + s.current().name : s.current().name + " 2").substr(0, 80);
    const bool fresh = u.name_sheet && !s_open;
    s_open = u.name_sheet;
    if (!sheet_begin("##name", "Save as a new look", &u.name_sheet, {.width = 400.f,
            .subtitle = s.current().builtin ? "The included look stays as it is." : "The look you started from stays as it was last saved."})) return;
    gap(space::s);
    if (fresh || ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    const bool enter = input_text("##n", &s_name, "Name", ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool ok = !s_name.empty() && s_name.size() <= 80;
    sheet_footer(80.f + 8.f + 100.f);
    if (button("Cancel", {.width = 80.f})) u.name_sheet = false;
    ImGui::SameLine(0.f, 8.f);
    if ((button("Save look", {.kind = Kind::Primary, .width = 100.f, .disabled = !ok}) || enter) && ok) {
        s.save_as(s_name);
        u.name_sheet = false;
    }
    sheet_end();
}

static void details_sheet(Session& s) {
    Ui& u = ui();
    static std::string s_id, s_name, s_tags;
    if (!u.details_look.empty() && u.details_look != s_id) {
        const auto* l = s.info(u.details_look);
        if (!l) { u.details_look.clear(); return; }
        s_id = l->id;
        s_name = l->name;
        s_tags.clear();
        for (const auto& t : l->tags) s_tags += (s_tags.empty() ? "" : ", ") + t;
    }
    bool open = !u.details_look.empty();
    if (!open) s_id.clear();
    if (sheet_begin("##details", "Name and tags", &open, {.width = 400.f})) {
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        input_text("##n", &s_name, "Name", ImGuiInputTextFlags_AutoSelectAll);
        gap(2.f);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        input_text("##t", &s_tags, "Tags, separated by commas");
        const bool ok = !s_name.empty() && s_name.size() <= 80;
        sheet_footer(80.f + 8.f + 80.f);
        if (button("Cancel", {.width = 80.f})) open = false;
        ImGui::SameLine(0.f, 8.f);
        if (button("Save", {.kind = Kind::Primary, .width = 80.f, .disabled = !ok})) {
            std::vector<std::string> tags;
            size_t a = 0;
            while (a <= s_tags.size() && tags.size() < 16) {
                size_t b = s_tags.find(',', a);
                if (b == std::string::npos) b = s_tags.size();
                std::string t = s_tags.substr(a, b - a);
                while (!t.empty() && t.front() == ' ') t.erase(t.begin());
                while (!t.empty() && t.back() == ' ') t.pop_back();
                if (!t.empty() && t.size() <= 40 && std::find(tags.begin(), tags.end(), t) == tags.end()) tags.push_back(t);
                a = b + 1;
            }
            s.set_details(s_id, s_name, tags);
            open = false;
        }
        sheet_end();
    }
    if (!open) u.details_look.clear();
}

void sheets(Session& s) {
    phone_sheet(s);
    name_sheet(s);
    details_sheet(s);
}

// ── Files ────────────────────────────────────────────────────────────────────

static std::string pictures_dir() {
    const char* home = std::getenv("HOME");
    const std::string dir = std::string(home ? home : ".") + "/Pictures";
    std::error_code ec;
    return fs::is_directory(dir, ec) ? dir : home ? home : ".";
}

void export_look(Session& s, const std::string& id) {
    const auto* l = s.info(id);
    if (!l) return;
    const std::string at = filepicker_save("Export look", "Makeup look", "*.json", (pictures_dir() + "/" + file_name(l->name, ".look.json")).c_str());
    if (!at.empty()) s.export_file(id, at);
}

void import_look_dialog(Session& s) {
    const std::string at = filepicker_open("Import look", "Makeup look", "*.json");
    if (!at.empty()) s.import_file(at);
}

void open_capture_dialog(Session& s) {
    const std::string at = filepicker_folder("Open face recording");
    if (!at.empty()) s.open_capture(at);
}

bool write_still(Session& s, const std::string& path, bool before_after, int& w, int& h, std::string* err) {
    std::vector<uint8_t> rgba;
    if (!ui().stage.still(s, before_after, rgba, w, h)) { if (err) *err = "there is no picture yet"; return false; }
    if (!stbi_write_png(path.c_str(), w, h, 4, rgba.data(), w * 4)) { if (err) *err = "cannot write " + path; return false; }
    return true;
}

void save_still(Session& s, bool before_after) {
    std::string at = filepicker_save("Save picture", "PNG picture", "*.png",
                                     (pictures_dir() + "/" + file_name(s.current().name, before_after ? " before and after.png" : ".png")).c_str());
    if (at.empty()) return;
    if (fs::path(at).extension() != ".png") at += ".png";
    int w = 0, h = 0;
    if (write_still(s, at, before_after, w, h, nullptr)) toast(Note::Ok, "Picture saved", "Show", [at] { reveal_in_files(at); });
    else toast(Note::Error, "The picture could not be saved.");
}

}  // namespace studio
