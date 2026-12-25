#include "settings.h"
#include "kit/kit.h"
#include "prefs.h"
#include "project_actions.h"
#include "screens.h"
#include "../agent_harness.h"
#include "../paths.h"
#include "../pexels_api.h"
#include <cstring>
#include <filesystem>

using namespace kit;

namespace {

struct Provider { const char* name; const char* url; const char* models[4]; };
const Provider kProviders[] = {
    {"Anthropic", "https://api.anthropic.com/v1/", {"claude-sonnet-4-5", "claude-opus-4-1", "claude-3-5-haiku-latest"}},
    {"OpenAI", "https://api.openai.com/v1", {"gpt-4o", "gpt-4o-mini", "o3-mini"}},
    {"DeepSeek", "https://api.deepseek.com", {"deepseek-chat", "deepseek-reasoner"}},
    {"Google Gemini", "https://generativelanguage.googleapis.com/v1beta/openai/", {"gemini-2.0-flash", "gemini-1.5-pro", "gemini-1.5-flash"}},
    {"Custom", "", {}},
};
constexpr int kCustom = IM_COUNTOF(kProviders) - 1;

int provider_of(const std::string& url) {
    for (int i = 0; i < kCustom; ++i) if (url == kProviders[i].url) return i;
    return kCustom;
}

// A secret kept in the system keyring: shows whether one is stored, takes a new one.
void key_row(const char* id, bool available, bool present, bool (*store)(const std::string&), bool (*clear)()) {
    if (!available) {
        notice(Note::Warn, "Install libsecret (secret-tool) to keep the key in the system keyring.");
        return;
    }
    static char s_buf[2][256];
    char* buf = s_buf[id[0] == 'a' ? 0 : 1];
    ImGui::PushID(id);
    prop_label("API key");
    float w = ImGui::GetContentRegionAvail().x;
    if (present && !buf[0]) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        draw_icon(ImGui::GetWindowDrawList(), ico::check_circle, {p.x + 9.f, p.y + 14.f}, 17.f, color::ok, true);
        draw_text(ImGui::GetWindowDrawList(), Text::Label, {p.x + 24.f, p.y}, {p.x + w - 80.f, p.y + metric::row}, color::text, "Stored in the keyring");
        ImGui::SetCursorScreenPos({p.x + w - 76.f, p.y});
        if (button("Remove", {.width = 76.f})) clear();
    } else {
        ImGui::SetNextItemWidth(w - 68.f);
        bool enter = input_text_hint("##key", "Paste the key", buf, 256, ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0.f, 8.f);
        if ((button("Save", {.width = 60.f, .disabled = !buf[0]}) || enter) && buf[0]) {
            if (store(buf)) std::memset(buf, 0, 256);
            else toast(Note::Error, "The keyring refused the key");
        }
    }
    ImGui::PopID();
}

void agent_page() {
    static AgentConfig cfg = agent_get_config();
    static int s_provider = provider_of(cfg.base_url);
    text_wrapped(Text::Body, "The agent edits the open project for you. It needs an account with a model provider.");
    gap(space::xs);
    prop_label("Provider");
    if (begin_select("##provider", kProviders[s_provider].name)) {
        for (int i = 0; i <= kCustom; ++i)
            if (option(kProviders[i].name, i == s_provider) && i != s_provider) {
                s_provider = i;
                if (kProviders[i].url[0]) cfg.base_url = kProviders[i].url;
                if (kProviders[i].models[0]) cfg.model = kProviders[i].models[0];
                agent_set_config(cfg);
            }
        end_select();
    }
    if (s_provider == kCustom) {
        prop_label("Address");
        if (input_text("##url", &cfg.base_url, "https://…/v1")) agent_set_config(cfg);
    }
    prop_label("Model");
    const Provider& p = kProviders[s_provider];
    float w = ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemWidth(p.models[0] ? w - metric::row - 6.f : w);
    if (input_text("##model", &cfg.model, "Model name")) agent_set_config(cfg);
    if (p.models[0]) {
        ImGui::SameLine(0.f, 6.f);
        if (icon_button("##models", ico::caret_down, "Suggested models", {.icon_size = 14.f})) ImGui::OpenPopup("models");
        if (menu_begin("models")) {
            for (const char* m : p.models)
                if (m && menu_item(0, m, nullptr, true, cfg.model == m)) { cfg.model = m; agent_set_config(cfg); }
            menu_end();
        }
    }
    key_row("agent", agent_key_available(), agent_key_present(), agent_key_store, agent_key_clear);
    if (toggle("Let it see the picture", &cfg.vision, "Sends snapshots of the canvas to the model")) agent_set_config(cfg);
    gap(space::s);
    std::string msg;
    int st = agent_test_state(msg);
    if (button("Test connection", {.icon = ico::plugs_connected, .busy = st == 1})) agent_test_begin(cfg);
    if (st >= 2) { gap(space::s); notice(st == 2 ? Note::Ok : Note::Error, msg.c_str()); }
}

void stock_page() {
    text_wrapped(Text::Body, "Search free stock videos and photos from the library. Keys are free at pexels.com/api.");
    gap(space::xs);
    key_row("pexels", pexels_key_available(), pexels_key_present(), pexels_key_store, pexels_key_clear);
}

std::string human(unsigned long long b) {
    char s[32];
    if (b >= 1ull << 30)      snprintf(s, sizeof s, "%.1f GB", (double)b / (double)(1ull << 30));
    else if (b >= 1ull << 20) snprintf(s, sizeof s, "%.0f MB", (double)b / (double)(1ull << 20));
    else                      snprintf(s, sizeof s, "%.0f KB", (double)b / 1024.0);
    return s;
}

void general_page(bool appearing) {
    static unsigned long long s_cache = 0;
    if (appearing) s_cache = cache_size_bytes();     // walks the folder, so once per visit
    static const float scales[] = {0.8f, 0.9f, 1.f, 1.1f, 1.25f, 1.5f, 1.75f, 2.f};
    char cur[8];
    snprintf(cur, sizeof cur, "%d%%", (int)(prefs().ui_scale * 100.f + 0.5f));
    prop_label("Interface size");
    if (begin_select("##scale", cur)) {
        for (float s : scales) {
            char l[8];
            snprintf(l, sizeof l, "%d%%", (int)(s * 100.f + 0.5f));
            if (option(l, std::fabs(prefs().ui_scale - s) < 0.01f)) prefs().ui_scale = s;
        }
        end_select();
    }
    prop_label("Media cache", "Previews and thumbnails. They are made again when needed.");
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    draw_text(ImGui::GetWindowDrawList(), Text::Num, {p.x, p.y}, {p.x + w - 80.f, p.y + metric::row}, color::text, human(s_cache));
    ImGui::SetCursorScreenPos({p.x + w - 72.f, p.y});
    if (button("Clear", {.width = 72.f, .disabled = s_cache == 0})) {
        cache_clear();
        s_cache = cache_size_bytes();
        toast(Note::Ok, "Media cache cleared");
    }
    gap(space::m);
    group_label("Extra features");
    for (const ModelStatus& m : optional_models()) {
        ImVec2 q = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        draw_icon(dl, m.installed ? ico::check_circle : ico::circle_dashed, {q.x + 9.f, q.y + 10.f}, 17.f, m.installed ? color::ok : color::text_3, m.installed);
        draw_text(dl, Text::Label, {q.x + 26.f, q.y}, {q.x + w, q.y + 20.f}, m.installed ? color::text : color::text_2, m.feature);
        draw_text(dl, Text::Caption, {q.x + 200.f, q.y}, {q.x + ImGui::GetContentRegionAvail().x, q.y + 20.f}, color::text_3, m.installed ? "Installed" : "Not installed", Align::Right);
        gap(26.f);
    }
    if (button("Open the folder for extra files", {.icon = ico::folder_open, .tip = "Files placed here are picked up within seconds"})) {
        std::error_code ec;
        std::filesystem::create_directories(app_models_dir(), ec);
        open_file(app_models_dir());
    }
}

}  // namespace

void settings_draw(AppState& state) {
    static int s_page = 0;
    static bool s_was = false;
    bool appearing = state.show_settings_modal && !s_was;
    s_was = state.show_settings_modal;
    if (!sheet_begin("##settings", "Settings", &state.show_settings_modal, {.width = 520.f, .height = 500.f})) return;
    static const char* const pages[] = {"General", "Agent", "Stock media"};
    tabs("##pages", &s_page, pages);
    gap(space::m);
    ImGui::BeginChild("##page", {0.f, 0.f});
    if (s_page == 0) general_page(appearing);
    else if (s_page == 1) agent_page();
    else stock_page();
    ImGui::EndChild();
    sheet_end();
}
