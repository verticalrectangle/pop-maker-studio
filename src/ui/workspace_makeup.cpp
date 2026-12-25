#include "workspace_makeup.h"
#include "shell.h"
#include "makeup/levers.h"
#include "makeup/ui.h"
#include "prefs.h"
#include <imgui_internal.h>
#include <algorithm>
#include <chrono>
#include <filesystem>

using namespace kit;
using studio::Session;

namespace studio {
Ui& ui() { static Ui u; return u; }
}

// Runs whether or not the workspace shows its picture this frame.
static void update(Session& s) {
    auto& u = studio::ui();
    const ImGuiIO& io = ImGui::GetIO();
    u.bare_key = ImGui::IsKeyDown(ImGuiKey_B) && !io.WantTextInput && !io.KeyCtrl && !ImGui::GetTopMostPopupModal();
    s.bare = u.bare_key || u.bare_button || u.bare_lever;
    s.solo = u.solo_hover.empty() ? u.solo : u.solo_hover;
    s.tick(io.DeltaTime);
    const auto t0 = std::chrono::steady_clock::now();
    u.stage.update(s);
    u.stage_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static bool pane(const char* id, ImVec2 min, ImVec2 max, ImU32 bg) {
    ImGui::SetCursorScreenPos(min);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
    const bool shown = ImGui::BeginChild(id, {max.x - min.x, max.y - min.y}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    return shown;
}

void workspace_makeup_open(const std::string& look) {
    Session& s = Session::get();
    s.open();
    s.select(look);
    shell_show(Workspace::Makeup);
}

void workspace_makeup(AppState&, ImVec2 o, ImVec2 size) {
    Session& s = Session::get();
    auto& u = studio::ui();
    s.open();
    Prefs& p = prefs();
    const bool wide = size.x >= 1700.f;
    const float looks_def = wide ? 316.f : 244.f, controls_def = wide ? 372.f : 308.f, stage_min = 420.f;
    float looks = std::clamp(p.makeup_looks_w > 0.f ? p.makeup_looks_w : looks_def, 200.f, 520.f);
    float controls = std::clamp(p.makeup_controls_w > 0.f ? p.makeup_controls_w : controls_def, 280.f, 560.f);
    float over = looks + controls + stage_min - size.x;
    if (over > 0.f) { const float d = std::min(over, looks - 128.f); looks -= d; controls = std::max(260.f, controls - (over - d)); }
    const ImVec2 e{o.x + size.x, o.y + size.y};
    const float x0 = o.x + looks, x1 = e.x - controls, bar = s.source() == studio::Source::None ? 0.f : 48.f;
    if (splitter("makeup_looks", {x0, o.y}, {x0, e.y}, &looks, 200.f, 520.f, looks_def, +1)) p.makeup_looks_w = looks;
    if (splitter("makeup_controls", {x1, o.y}, {x1, e.y}, &controls, 280.f, 560.f, controls_def, -1)) p.makeup_controls_w = controls;

    u.cards.begin(s, ImGui::IsMouseDown(0) && ImGui::IsAnyItemActive());
    if (pane("##looks", o, {x0, e.y}, color::panel)) studio::looks_panel(s, {looks, size.y});
    ImGui::EndChild();
    if (pane("##controls", {x1, o.y}, e, color::panel)) studio::controls_panel(s, {controls, size.y});
    ImGui::EndChild();
    update(s);
    if (pane("##stage", {x0 + 1.f, o.y}, {x1 - 1.f, e.y - bar}, color::floor)) studio::stage_panel(s, {x1 - x0 - 2.f, size.y - bar});
    ImGui::EndChild();
    if (bar > 0.f) {
        if (pane("##transport", {x0 + 1.f, e.y - bar}, {x1 - 1.f, e.y}, color::floor)) studio::transport_panel(s, {x1 - x0 - 2.f, bar});
        ImGui::EndChild();
    }
    studio::sheets(s);
    u.cards.draw_pending();
    u.capture_pictures.draw_pending();
}

// ── Top bar ──────────────────────────────────────────────────────────────────

void workspace_makeup_title(float x0, float x1, float y) {
    Session& s = Session::get();
    s.open();
    const auto l = s.current();
    if (l.id.empty()) return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const char* state = l.dirty ? "Not saved" : l.builtin ? "Included look" : "Saved";
    const float sw = text_width(Text::Caption, state) + 26.f, w = std::min(text_width(Text::Strong, l.name) + 34.f, std::max(60.f, x1 - x0 - sw - 8.f));
    ImGui::SetCursorScreenPos({x0, y});
    if (ImGui::InvisibleButton("##look", {w, metric::row})) ImGui::OpenPopup("look_menu");
    const float h = anim(ImGui::GetItemID(), ImGui::IsItemHovered() || ImGui::IsPopupOpen("look_menu"));
    if (h > 0.f) dl->AddRectFilled({x0, y}, {x0 + w, y + metric::row}, fade(color::hover, h), radius::m);
    draw_text(dl, Text::Strong, {x0 + 8.f, y}, {x0 + w - 24.f, y + metric::row}, color::text, l.name);
    draw_icon(dl, ico::caret_down, {x0 + w - 14.f, y + metric::row * 0.5f + 1.f}, 11.f, color::text_3);
    ImGui::SetNextWindowPos({x0, y + metric::row + 6.f}, ImGuiCond_Appearing);
    if (menu_begin("look_menu")) { studio::look_menu(s, l.id); menu_end(); }
    const float x = x0 + w + 6.f, cy = y + metric::row * 0.5f;
    if (x + sw > x1) return;
    if (l.dirty) dl->AddCircleFilled({x + 10.f, cy}, 3.5f, color::warn, 16);
    else draw_icon(dl, l.builtin ? ico::package : ico::check, {x + 10.f, cy}, 14.f, color::text_3);
    draw_text(dl, Text::Caption, {x + 21.f, y}, {x + sw, y + metric::row}, l.dirty ? color::text_2 : color::text_3, state);
}

float workspace_makeup_actions(float r, float cy) {
    Session& s = Session::get();
    const auto l = s.current();
    r -= 104.f;
    ImGui::SetCursorScreenPos({r, cy - metric::row * 0.5f});
    if (button("Save look", {.kind = Kind::Primary, .icon = ico::floppy_disk, .width = 104.f, .tip = l.builtin ? "Save as a look of your own" : "Save this look", .shortcut = "Ctrl+S", .disabled = !l.dirty}))
        studio::save_action(s);
    r -= 8.f + 32.f;
    ImGui::SetCursorScreenPos({r, cy - 16.f});
    studio::phone_button(s);
    return r - 6.f;
}

// ── App ──────────────────────────────────────────────────────────────────────

void workspace_makeup_init() { studio::register_levers(); }

void workspace_makeup_shutdown() {
    Session::get().shutdown();
    auto& u = studio::ui();
    u.stage.release();
    u.cards.release();
    u.capture_pictures.release();
    makeup::gl_shutdown();
}

bool workspace_makeup_busy() {
    const auto& u = studio::ui();
    return Session::get().busy() || u.cards.pending() || u.capture_pictures.pending() || u.view.gliding();
}

void workspace_makeup_drop(const std::string& path) {
    Session& s = Session::get();
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) s.open_capture(path);
    else if (std::filesystem::path(path).filename() == "frames.jsonl") s.open_capture(std::filesystem::path(path).parent_path().string());
    else if (std::filesystem::path(path).extension() == ".json") s.import_file(path);
    else toast(Note::Warn, "Drop a look file or a face recording here");
}

bool makeup_can_undo() { return Session::get().history().can_undo(); }
bool makeup_can_redo() { return Session::get().history().can_redo(); }
void makeup_undo() { Session::get().undo(); }
void makeup_redo() { Session::get().redo(); }
void makeup_save(bool as_new) {
    if (as_new) studio::ui().name_sheet = true;
    else studio::save_action(Session::get());
}
void makeup_new() { Session::get().create(); }
void makeup_duplicate() { Session::get().duplicate(Session::get().look()); }
void makeup_play() {
    Session& s = Session::get();
    s.play(s.source() == studio::Source::Live ? s.frozen() : !s.playing());
}
void makeup_step(int n) { Session::get().step(n); }
void makeup_compare() {
    Session& s = Session::get();
    s.compare = s.compare == studio::Compare::Off ? studio::Compare::Bare : studio::Compare::Off;
}
void makeup_zoom(const char* part) { studio::ui().view.show(part); }
void makeup_phone() {
    Session& s = Session::get();
    if (!s.link_on()) s.link_start();
    studio::ui().phone_sheet = true;
}
