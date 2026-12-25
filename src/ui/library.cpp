#include "library.h"
#include "canvas.h"
#include "fx_catalog.h"
#include "kit/kit.h"
#include "panel_fx.h"
#include "panel_media.h"
#include "project_actions.h"
#include "shell.h"
#include "studio_shared.h"
#include "text_styles.h"
#include "timeline.h"
#include "../audio.h"
#include "../bg_presets.h"
#include "../bg_remove.h"
#include "../body_fx.h"
#include "../filepicker.h"
#include "../fx_shader.h"
#include "../history.h"
#include "../pexels_api.h"
#include "../presets.h"
#include "../proxy.h"
#include "../recorder.h"
#include "../runtime_fx.h"
#include "../shape.h"
#include "../video.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;
using namespace kit;

// ── Shared pieces ────────────────────────────────────────────────────────────

static int free_track(AppState& s, const std::string& name) {
    int t = find_empty_track(s);
    if (t >= 0) return t;
    Track nt;
    nt.name = name;
    s.tracks.insert(s.tracks.begin(), std::move(nt));
    return 0;
}

static void place(AppState& s, int track, Clip c, PanelView view, const std::string& history) {
    auto& clips = s.tracks[(size_t)track].clips;
    clips.push_back(std::move(c));
    s.selected_track = track;
    s.selected_clip = (int)clips.size() - 1;
    s.clip_selection.clear();
    clip_flash(s, track, s.selected_clip, /*reveal=*/true);
    s_panel_view = view;
    history_push(s, history);
}

static const Clip* selected(const AppState& s) {
    if (s.selected_track < 0 || s.selected_track >= (int)s.tracks.size()) return nullptr;
    auto& c = s.tracks[(size_t)s.selected_track].clips;
    return s.selected_clip >= 0 && s.selected_clip < (int)c.size() ? &c[(size_t)s.selected_clip] : nullptr;
}

// Payload plus a small label that follows the mouse.
static void drag_source(const char* type, const void* data, size_t n, const char* name) {
    if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) return;
    ImGui::SetDragDropPayload(type, data, n);
    text(Text::Label, name, color::text, 220.f);
    ImGui::EndDragDropSource();
}

static bool on_screen(float h) { return ImGui::IsRectVisible({1.f, h}); }

// Big preview beside the library once a card has been hovered for a moment.
static double s_hover_since = 0.0;
static ImGuiID s_hover_id = 0;
static float hover_time(ImGuiID id, bool hovered) {
    double now = ImGui::GetTime();
    if (!hovered) { if (s_hover_id == id) s_hover_id = 0; return 0.f; }
    if (s_hover_id != id) { s_hover_id = id; s_hover_since = now; }
    return (float)(now - s_hover_since);
}
static void popover(ImTextureID tex, float iw, float ih, bool flip, const char* name, const char* hint) {
    if (!tex || iw <= 0.f || ih <= 0.f || ImGui::GetDragDropPayload()) return;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    float w = 220.f, h = w * ih / iw;
    if (h > 360.f) { h = 360.f; w = h * iw / ih; }
    float hint_h = 0.f;
    kit::TextStyle cap = text_style(Text::Caption);
    if (hint && *hint) hint_h = cap.font->CalcTextSizeA(cap.size, FLT_MAX, std::max(w, 150.f), hint).y + 2.f;
    float bw = std::max(w, 150.f) + 16.f, bh = h + 16.f + 24.f + hint_h;
    float x = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() + 8.f;
    float y = std::clamp(ImGui::GetItemRectMin().y, 52.f, std::max(52.f, vp->Size.y - bh - 12.f));
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled({x, y}, {x + bw, y + bh}, hex(0x1F1F24), radius::l);
    dl->AddRect({x, y}, {x + bw, y + bh}, color::line_strong, radius::l);
    ImVec2 a{x + 8.f, y + 8.f};
    dl->AddImageRounded(tex, a, {a.x + w, a.y + h}, flip ? ImVec2(0, 1) : ImVec2(0, 0), flip ? ImVec2(1, 0) : ImVec2(1, 1),
                        IM_COL32_WHITE, radius::m);
    draw_text(dl, Text::Strong, {a.x, a.y + h + 4.f}, {x + bw - 8.f, a.y + h + 26.f}, color::text, name);
    if (hint_h > 0.f)
        dl->AddText(cap.font, cap.size, {a.x, a.y + h + 26.f}, color::text_2, hint, nullptr, std::max(w, 150.f));
}

// ── Categories ───────────────────────────────────────────────────────────────

struct Filter { std::string cat, query; };
static void filter_bar(const char* id, Filter& f, const std::vector<const char*>& cats) { category_pills(id, cats, f.cat, f.query); }
static bool shown(const Filter& f, const char* cat, const char* a, const char* b = nullptr) {
    return (f.cat.empty() || (cat && f.cat == cat)) && lib_search_match(f.query, a, b);
}
static void nothing_found(const Filter& f, bool any) {
    if (!any) empty_state(ico::magnifying_glass, "Nothing found", f.cat.empty() ? "Try another word." : "Try another word, or All.");
}

// ── Media ────────────────────────────────────────────────────────────────────

// The still that stands for a file. Stills live in a cache that can be cleared
// or pruned at any time, so a missing one is made again here.
static Thumb media_thumb(const std::string& path) {
    MediaKind k = kind_for_path(path);
    if (k == MediaKind::Audio) return {};
    std::string ext = fs::path(path).extension().string();
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    static const std::unordered_set<std::string> direct = {".jpg", ".jpeg", ".png", ".bmp", ".gif"};
    if (direct.count(ext)) return thumb(path);
    Thumb t = thumb(proxy_still_path(path));
    if (t.state != ThumbState::Missing) return t;
    static std::unordered_set<std::string> s_asked;
    static std::atomic<int> s_running{0};
    if (s_running < 2 && !s_asked.count(path)) {
        std::error_code ec;
        if (!fs::exists(path, ec)) return t;
        s_asked.insert(path);
        ++s_running;
        std::thread([path] { proxy_ensure_still(path); --s_running; }).detach();
    }
    if (s_running > 0) t.state = ThumbState::Loading;
    return t;
}

static float media_duration(const std::string& path) {
    auto it = s_source_durations.find(path);
    if (it != s_source_durations.end()) return it->second;
    if (kind_for_path(path) != MediaKind::Audio) return 0.f;
    AudioMeta m{};
    return s_source_durations[path] = audio_probe(path, m) ? m.duration_secs : 0.f;
}

void library_add_media(AppState& s, const std::string& path) {
    MediaKind k = kind_for_path(path);
    fs::path fp(path);
    int track = free_track(s, fp.stem().string());
    if (k == MediaKind::Image) {
        Clip c;
        c.clip_type = ClipType::Video;
        c.text = c.source_id = path;
        c.start = s.playhead;
        c.end = c.start + 5.f;
        proxy_start(path);
        int slot = slot_for_video(s, clip_slot_key(path, c.start), path);
        if (slot >= 0) video_open_still(slot, proxy_still_path(path));
        s.video_loaded = true;
        bin_add(s, path);
        recent_media_push(path, k);
        place(s, track, std::move(c), PanelView::Clip, "Add " + fp.filename().string());
        return;
    }
    add_clip_to_track(s, track, path, k == MediaKind::Audio ? ClipType::Audio : ClipType::Video);
    if (k == MediaKind::Audio) audio_source_ensure(path);
    recent_media_push(path, k);
}

static const char* payload_type(MediaKind k) {
    return k == MediaKind::Audio ? "MEDIA_AUD" : k == MediaKind::Image ? "MEDIA_IMG" : "MEDIA_VID";
}

// One file as a card. Returns true when the user asked to take it off the list.
static bool media_card(AppState& s, const std::string& path, float w, const char* subtitle, const char* remove_label) {
    fs::path fp(path);
    std::string name = fp.filename().string();
    MediaKind k = kind_for_path(path);
    Card c{.w = w, .h = std::floor(w * 0.68f) + 25.f + (subtitle ? 17.f : 0.f), .title = name,
           .subtitle = subtitle ? std::string_view(subtitle) : std::string_view(),
           .placeholder = k == MediaKind::Audio ? ico::waveform : k == MediaKind::Image ? ico::image : ico::film_strip, .addable = true};
    ImGui::PushID(path.c_str());
    if (!on_screen(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return false; }
    std::string dur;
    if (float d = media_duration(path); d > 0.f && k != MediaKind::Image) { dur = fmt_time_short(d); c.badge = dur.c_str(); }
    Thumb t = media_thumb(path);
    CardEvent e = card("media", c, &t);
    drag_source(payload_type(k), path.c_str(), path.size() + 1, name.c_str());
    if (t.state == ThumbState::Ready && hover_time(ImGui::GetItemID(), e.hovered) > 0.5f)
        popover(t.tex, t.w, t.h, false, name.c_str(), nullptr);
    if (e.add || e.double_clicked) library_add_media(s, path);
    if (e.context) ImGui::OpenPopup("menu");
    bool drop = false;
    if (menu_begin("menu")) {
        if (menu_item(ico::plus, "Add at playhead")) library_add_media(s, path);
        if (menu_item(ico::folder_open, "Show in folder")) reveal_in_files(path);
        menu_line();
        drop = menu_item(ico::x, remove_label);
        menu_end();
    }
    ImGui::PopID();
    return drop;
}

static void import_button(AppState& s, const char* label, const char* title, const char* kind, const char* patterns) {
    if (button(label, {.icon = ico::plus, .width = -1.f})) {
        std::string p = filepicker_open(title, kind, patterns);
        if (!p.empty()) library_add_media(s, p);
    }
}

static void project_media(AppState& s) {
    if (button("Import media", {.icon = ico::plus, .width = -1.f, .shortcut = "Ctrl+O"})) project_import_media(s);
    if (s.bin.empty()) {
        empty_state(ico::film_strip, "No media yet", "Drop files or a folder anywhere in the window. They stay with this project.");
        return;
    }
    gap(space::xs);
    Grid g(108.f);
    std::string drop;
    for (const std::string& path : s.bin) {
        std::error_code ec;
        int used = bin_used_count(s, path);
        char sub[24] = "Not used";
        if (!fs::exists(path, ec)) snprintf(sub, sizeof sub, "File missing");
        else if (used) snprintf(sub, sizeof sub, "Used %d×", used);
        g.next();
        if (media_card(s, path, g.cell_w(), sub, "Remove from project")) drop = path;
    }
    if (!drop.empty()) {
        bin_remove(s, drop);
        history_push(s, "Remove " + fs::path(drop).filename().string());
    }
}

// ── Pexels ───────────────────────────────────────────────────────────────────

// Search state per kind, so Videos and Images keep their own results.
struct Pexels {
    std::string query, sent;
    float wait = 0.f;                  // debounce, seconds left
    PexelsFilters filter;
    PexelsSearch search;
    std::vector<PexelsItem> items;
    int page = 0, want = 0;            // last page held, page in flight
    bool more = false;
    std::map<long long, PexelsDownload> downloads;

    void begin(PexelsKind k, int p) {
        pexels_search_cancel(search);
        pexels_search(k, query, filter, p, search);
        want = p;
        sent = query;
        wait = 0.f;
    }
    void absorb() {
        if (search.status.load(std::memory_order_acquire) != PexelsSearch::Status::Done || want <= 0 || search.page != want) return;
        if (want == 1) items = search.results;
        else items.insert(items.end(), search.results.begin(), search.results.end());
        page = want;
        more = search.has_more;
        want = 0;
    }
};

static void pexels_panel(AppState& s, bool video) {
    static Pexels s_px[2];
    Pexels& px = s_px[video];
    const PexelsKind kind = video ? PexelsKind::Video : PexelsKind::Photo;
    if (!pexels_key_present()) {
        if (empty_state(ico::globe, "Free stock from Pexels", "Add a free Pexels key to search millions of clips and photos.", "Add key"))
            s.show_settings_modal = true;
        return;
    }
    if (search("q", &px.query, video ? "Search stock videos" : "Search stock photos")) px.wait = px.query.empty() ? 0.f : 0.7f;
    if (ImGui::IsItemDeactivated() && ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !px.query.empty()) px.begin(kind, 1);
    if (segmented("shape", &px.filter.orientation, {{"Any"}, {nullptr, ico::monitor, "Landscape"}, {nullptr, ico::device_mobile, "Portrait"}, {nullptr, ico::square, "Square"}}) &&
        !px.query.empty())
        px.wait = 0.01f;
    if (px.wait > 0.f && (px.wait -= ImGui::GetIO().DeltaTime) <= 0.f) px.begin(kind, 1);
    px.absorb();
    auto st = px.search.status.load(std::memory_order_acquire);
    if (st == PexelsSearch::Status::Error && notice(Note::Error, px.search.error.c_str(), "Try again")) px.begin(kind, std::max(1, px.want));
    if (px.items.empty()) {
        if (st == PexelsSearch::Status::Running) {
            ImVec2 p = ImGui::GetCursorScreenPos();
            spinner(ImGui::GetWindowDrawList(), {p.x + ImGui::GetContentRegionAvail().x * 0.5f, p.y + 60.f}, 10.f);
        } else if (st != PexelsSearch::Status::Error)
            empty_state(ico::magnifying_glass, px.sent.empty() ? "Search Pexels" : "Nothing found", px.sent.empty() ? "Free to use in your videos." : "Try another word.");
        return;
    }
    Grid g(108.f);
    for (const PexelsItem& it : px.items) {
        std::string title = !it.alt.empty() ? it.alt : !it.photographer.empty() ? it.photographer : video ? "Pexels video" : "Pexels photo";
        PexelsDownload& dl = px.downloads[it.id];
        pexels_download_poll(dl);
        auto ds = dl.status.load(std::memory_order_acquire);
        bool have = pexels_downloaded(it, kind);
        if (ds == PexelsDownload::Status::Done) {
            dl.status.store(PexelsDownload::Status::Idle, std::memory_order_release);
            library_add_media(s, dl.out_path.empty() ? pexels_download_path(it, kind) : dl.out_path);
        }
        g.next();
        ImGui::PushID((int)(it.id & 0x7FFFFFFF));
        Card c{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.68f) + 25.f + 17.f, .title = title,
               .subtitle = have ? "Downloaded" : ds == PexelsDownload::Status::Error ? "Download failed" : std::string_view(it.photographer),
               .addable = ds != PexelsDownload::Status::Running};
        if (!on_screen(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); continue; }
        char badge[16];
        if (video) { snprintf(badge, sizeof badge, "%d:%02d", it.duration / 60, it.duration % 60); c.badge = badge; }
        pexels_thumb_fetch(it.id, it.thumb_url);
        Thumb t = thumb(pexels_thumb_path(it.id));
        if (t.state == ThumbState::Missing) t.state = ThumbState::Loading;
        CardEvent e = card("px", c, &t);
        if (ds == PexelsDownload::Status::Running)
            progress(ImGui::GetWindowDrawList(), {e.pic_min.x + 8.f, e.pic_max.y - 10.f}, c.w - 16.f, dl.bytes_total ? dl.progress() : -1.f);
        if (have) {
            std::string path = pexels_download_path(it, kind);
            drag_source(video ? "MEDIA_VID" : "MEDIA_IMG", path.c_str(), path.size() + 1, title.c_str());
        }
        if ((e.add || e.double_clicked) && ds != PexelsDownload::Status::Running) {
            if (have) library_add_media(s, pexels_download_path(it, kind));
            else pexels_download(it, kind, dl);
        }
        ImGui::PopID();
    }
    if (px.more) {
        gap(space::s);
        if (button("More results", {.width = -1.f, .busy = st == PexelsSearch::Status::Running})) px.begin(kind, px.page + 1);
    }
    gap(space::s);
    text(Text::Caption, "Provided by Pexels", color::text_3);
}

static void media_browser(AppState& s, bool video) {
    static int s_source[2] = {};
    segmented("source", &s_source[video], {{"Mine"}, {"Pexels"}});
    if (s_source[video] == 1) { pexels_panel(s, video); return; }
    if (video) import_button(s, "Import video", "Open video", "Video", "*.mp4 *.mov *.mkv *.avi *.webm *.gif");
    else       import_button(s, "Import image", "Open image", "Image", "*.jpg *.jpeg *.png *.bmp *.webp *.heic *.heif *.gif *.svg");
    auto& list = video ? recent_media().videos : recent_media().images;
    Grid g(108.f);
    bool any = false;
    std::string drop;
    for (const std::string& path : list) {
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        any = true;
        g.next();
        if (media_card(s, path, g.cell_w(), nullptr, "Remove from list")) drop = path;
    }
    if (!drop.empty()) recent_media_remove(drop);
    if (!any) empty_state(video ? ico::film_strip : ico::image, video ? "No videos yet" : "No images yet",
                          "What you use in any project is kept here for the next one.");
}

// Wide row for things without a picture.
struct RowEvent { bool clicked, add, hovered, context; };
static RowEvent list_row(const char* id, Icon ic, const char* title, const char* sub, bool addable, bool selected = false, bool disabled = false) {
    const float h = sub ? 48.f : 40.f, w = ImGui::GetContentRegionAvail().x;
    if (addable) ImGui::SetNextItemAllowOverlap();
    if (disabled) ImGui::BeginDisabled();
    RowEvent e{};
    e.clicked = ImGui::InvisibleButton(id, {w, h});
    if (disabled) ImGui::EndDisabled();
    e.hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    e.context = e.hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float hv = anim(ImGui::GetItemID(), e.hovered);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (disabled ? ImGui::GetStyle().DisabledAlpha : 1.f));
    dl->AddRectFilled(a, b, ImGui::GetColorU32(selected ? color::accent_soft : mix(color::raised, color::hover, hv)), radius::m);
    draw_icon(dl, ic, {a.x + 22.f, (a.y + b.y) * 0.5f}, 20.f, selected ? color::accent : mix(color::text_2, color::text, hv));
    float right = b.x - (addable ? 38.f : 10.f);
    bool cut = false;
    if (sub) {
        cut = draw_text(dl, Text::Label, {a.x + 44.f, a.y + 5.f}, {right, a.y + 26.f}, color::text, title);
        cut |= draw_text(dl, Text::Caption, {a.x + 44.f, a.y + 24.f}, {right, a.y + 42.f}, color::text_3, sub);
    } else cut = draw_text(dl, Text::Label, {a.x + 44.f, a.y}, {right, b.y}, color::text, title);
    ImGui::PopStyleVar();
    if (cut && !ImGui::IsItemActive()) tip(sub ? (std::string(title) + "\n" + sub).c_str() : title);
    if (addable) {
        // Same button as on cards, centred in the row.
        ImGuiID uid = ImGui::GetItemID();
        e.add = card_add({a.x, a.y + (h - 36.f) * 0.5f}, b.x - a.x, (int)uid, e.hovered);
        if (e.add) e.clicked = false;
    }
    return e;
}

static void audio_files(AppState& s) {
    import_button(s, "Import audio", "Open audio", "Audio", "*.wav *.mp3 *.m4a *.flac *.aac *.ogg");
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    bool any = false;
    std::string drop;
    for (const std::string& path : recent_media().audio) {
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        any = true;
        ImGui::PushID(path.c_str());
        if (on_screen(48.f)) {
            fs::path fp(path);
            std::string name = fp.stem().string(), ext = fp.extension().string();
            for (char& c : ext) c = (char)std::toupper((unsigned char)c);
            float d = media_duration(path);
            std::string sub = (d > 0.f ? fmt_time_short(d) + "  " : "") + (ext.empty() ? "" : ext.substr(1));
            RowEvent e = list_row("row", ico::waveform, name.c_str(), sub.c_str(), true);
            drag_source("MEDIA_AUD", path.c_str(), path.size() + 1, name.c_str());
            if (e.add || (e.hovered && ImGui::IsMouseDoubleClicked(0))) library_add_media(s, path);
            if (e.context) ImGui::OpenPopup("menu");
            if (menu_begin("menu")) {
                if (menu_item(ico::plus, "Add at playhead")) library_add_media(s, path);
                if (menu_item(ico::folder_open, "Show in folder")) reveal_in_files(path);
                menu_line();
                if (menu_item(ico::x, "Remove from list")) drop = path;
                menu_end();
            }
        } else ImGui::Dummy({1.f, 48.f});
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    if (!drop.empty()) recent_media_remove(drop);
    if (!any) empty_state(ico::music_notes, "No audio yet", "Songs and voice files you use are kept here for the next project.");
}

// ── Text ─────────────────────────────────────────────────────────────────────

void library_add_text(AppState& s) {
    place(s, free_track(s, "Text"), make_text_brick(AnimStyle::None, s.playhead), PanelView::Typography, "Add text");
}
void library_add_lyric(AppState& s) {
    int track = -1;
    for (int i = 0; i < (int)s.tracks.size() && track < 0; ++i) if (is_lyrics_track(s.tracks[(size_t)i])) track = i;
    if (track < 0) {
        Track t;
        t.name = "Lyrics";
        t.kind = TrackKind::Lyrics;
        s.tracks.insert(s.tracks.begin(), std::move(t));
        track = 0;
    }
    place(s, track, make_lyric_brick(s, s.playhead), PanelView::Clip, "Add lyric");
}

// A card that shows a word set in the style it adds.
static bool type_card(const char* id, const char* sample, ImFont* font, float size, float h, const char* payload, int value, const char* name) {
    float w = ImGui::GetContentRegionAvail().x;
    bool hit = ImGui::InvisibleButton(id, {w, h});
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float hv = anim(ImGui::GetItemID(), ImGui::IsItemHovered());
    dl->AddRectFilled(a, b, mix(color::raised, color::hover, hv), radius::m);
    float tw = font->CalcTextSizeA(size, FLT_MAX, 0.f, sample).x;
    dl->AddText(font, size, {std::floor((a.x + b.x - tw) * 0.5f), std::floor((a.y + b.y - size) * 0.5f)}, color::text, sample);
    drag_source(payload, &value, sizeof value, name);
    return hit;
}

static void text_panel(AppState& s) {
    extern ImFont* g_font_black;
    if (type_card("title", "Add text", g_font_black, 26.f, 84.f, "TEXT_STYLE", (int)AnimStyle::None, "Text")) library_add_text(s);
    gap(space::xs);
    text_wrapped(Text::Caption, "Fonts, colors and animations are under Style once the text is selected.", color::text_3);
}
static void lyrics_panel(AppState& s) {
    if (type_card("lyric", "Add a lyric line", fonts.semibold, 20.f, 64.f, "LYRIC_BRICK", 0, "Lyric line")) library_add_lyric(s);
    gap(space::xs);
    text_wrapped(Text::Caption, "To get every line at once, right-click a song in the timeline and choose Make lyric video.", color::text_3);
}

// ── Shapes ───────────────────────────────────────────────────────────────────

static const struct { ShapePreset p; Icon icon; const char* name; } kShapes[] = {
    {ShapePreset::Circle, ico::circle, "Circle"}, {ShapePreset::Square, ico::square, "Square"}, {ShapePreset::Triangle, ico::triangle, "Triangle"},
    {ShapePreset::Star, ico::star, "Star"}, {ShapePreset::Heart, ico::heart, "Heart"}, {ShapePreset::Polygon, ico::pentagon, "Polygon"},
    {ShapePreset::Hexagon, ico::hexagon, "Hexagon"}, {ShapePreset::Burst, ico::sun_dim, "Burst"}, {ShapePreset::Arrow, ico::arrow_right, "Arrow"},
    {ShapePreset::Lightning, ico::lightning, "Lightning"}, {ShapePreset::Diamond, ico::diamond, "Diamond"}, {ShapePreset::Cross, ico::plus, "Cross"},
};

static void add_shape(AppState& s, ShapePreset p) {
    Clip c;
    c.clip_type = ClipType::Shape;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    c.text = shape_preset_name(p);
    c.shape_path = shape_preset_bake(p, {});
    if (p == ShapePreset::Lightning || p == ShapePreset::Arrow || p == ShapePreset::Burst) {
        c.shape_style.fill_on = false;     // outlines read better stroked
        c.shape_style.stroke_on = true;
    }
    place(s, free_track(s, "Shape"), std::move(c), PanelView::Clip, std::string("Add ") + shape_preset_name(p));
}

static void shapes_panel(AppState& s) {
    if (button("Draw with the pen", {.icon = ico::pen_nib, .width = -1.f, .tip = "Click points on the canvas, Enter finishes", .shortcut = "P"}))
        canvas_request_shape_pen();
    gap(space::xs);
    Grid g(76.f);
    for (auto& k : kShapes) {
        g.next();
        CardEvent e = card_begin(k.name, {.w = g.cell_w(), .h = 64.f + 25.f, .title = k.name});
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(e.pic_min, e.pic_max, e.hovered ? color::hover : color::raised, radius::m);
        draw_icon(dl, k.icon, {(e.pic_min.x + e.pic_max.x) * 0.5f, (e.pic_min.y + e.pic_max.y) * 0.5f}, 30.f, color::text, true);
        card_end(e, {.w = g.cell_w(), .h = 64.f + 25.f, .title = k.name});
        if (e.clicked) add_shape(s, k.p);
    }
}

// ── Backdrops ────────────────────────────────────────────────────────────────

static Clip* selected_background(AppState& s) {
    Clip* c = const_cast<Clip*>(selected(s));
    return c && c->clip_type == ClipType::Background ? c : nullptr;
}

void library_add_background(AppState& s, const char* id) {
    const BgPreset* pr = bg_preset_by_id(id);
    if (!pr) return;
    Clip c;
    c.clip_type = ClipType::Background;
    c.start = s.playhead;
    c.end = c.start + 7.f;
    c.text = pr->id;
    std::memcpy(c.bg_c1, pr->dc1, sizeof c.bg_c1);
    std::memcpy(c.bg_c2, pr->dc2, sizeof c.bg_c2);
    std::memcpy(c.bg_c3, pr->dc3, sizeof c.bg_c3);
    place(s, free_track(s, "Backdrop"), std::move(c), PanelView::OverrideBG, std::string("Add ") + pr->label);
}

static void backgrounds_panel(AppState& s) {
    static Filter f;
    static const std::vector<const char*> cats = [] {
        std::vector<const char*> v;
        for (int i = 0; i < g_n_bg_presets; ++i)
            if (std::none_of(v.begin(), v.end(), [&](const char* c) { return !std::strcmp(c, g_bg_presets[i].category); }))
                v.push_back(g_bg_presets[i].category);
        return v;
    }();
    filter_bar("bg", f, cats);
    Clip* sel = selected_background(s);
    Grid g(108.f);
    bool any = false;
    float now = (float)ImGui::GetTime();
    for (int i = 0; i < g_n_bg_presets; ++i) {
        const BgPreset& p = g_bg_presets[i];
        if (!shown(f, p.category, p.label, p.category)) continue;
        any = true;
        g.next();
        Card c{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.62f) + 25.f, .title = p.label, .selected = sel && sel->text == p.id, .addable = true};
        if (!on_screen(c.h)) { ImGui::Dummy({c.w, c.h}); continue; }
        CardEvent e = card_begin(p.id, c);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(e.pic_min, e.pic_max, true);
        // Moves under the mouse, rests on a representative moment otherwise.
        draw_bg_preset(p.id, dl, e.pic_min, c.w, e.pic_max.y - e.pic_min.y, e.hovered ? now : 2.f, p.default_speed, 1.f, p.dc1, p.dc2, p.dc3);
        dl->PopClipRect();
        ImGuiID uid = ImGui::GetItemID();
        card_end(e, c);
        drag_source("BG_PRESET", p.id, std::strlen(p.id) + 1, p.label);
        bool add = card_add(e.pic_min, c.w, (int)uid, e.hovered);
        // With a backdrop selected a click swaps its look; + always adds.
        if (add || (e.clicked && !sel)) library_add_background(s, p.id);
        else if (e.clicked && sel->text != p.id) {
            sel->text = p.id;
            std::memcpy(sel->bg_c1, p.dc1, sizeof sel->bg_c1);
            std::memcpy(sel->bg_c2, p.dc2, sizeof sel->bg_c2);
            std::memcpy(sel->bg_c3, p.dc3, sizeof sel->bg_c3);
            history_push(s, std::string("Backdrop: ") + p.label);
        }
    }
    nothing_found(f, any);
}

// ── Effects and filters ──────────────────────────────────────────────────────

void library_add_effect(AppState& s, FXType type) {
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = type;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    if (type == FXType::Grade)         c.fx_color_on = true;
    else if (type == FXType::Blur)     { c.fx_blur_on = true; c.fx_blur = 4.f; }
    else if (type == FXType::Vignette) { c.fx_vignette_on = true; c.fx_vignette = 0.5f; }
    const char* name = fx_type_display(type);
    Track t;
    t.name = name;
    s.tracks.insert(s.tracks.begin(), std::move(t));
    place(s, 0, std::move(c), PanelView::OverrideFX, std::string("Add ") + name);
}

static void add_grade(AppState& s, const EffectPreset& p) {
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = FXType::Grade;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    preset_apply(c, p);
    c.fx_color_on = true;
    Track t;
    t.name = p.name;
    s.tracks.insert(s.tracks.begin(), std::move(t));
    place(s, 0, std::move(c), PanelView::OverrideAdj, "Add " + p.name);
}

// The first preview of an effect compiles its shader. One new effect per frame
// keeps a freshly opened or scrolled panel responsive; the rest show the
// placeholder until their turn.
static bool preview_ready(uint64_t key) {
    static std::unordered_set<uint64_t> s_warm;
    static int s_frame = -1;
    if (s_warm.contains(key)) return true;
    if (s_frame == ImGui::GetFrameCount()) return false;
    s_frame = ImGui::GetFrameCount();
    s_warm.insert(key);
    return true;
}

// Preview pictures are 9:16; show the part with the face.
static void fx_picture(ImDrawList* dl, uintptr_t tex, const CardEvent& e) {
    float box = (e.pic_max.y - e.pic_min.y) / (e.pic_max.x - e.pic_min.x), v = std::min(1.f, box * 9.f / 16.f);
    float v0 = (1.f - v) * 0.3f;
    if (tex) dl->AddImageRounded((ImTextureID)tex, e.pic_min, e.pic_max, {0.f, v0}, {1.f, v0 + v}, IM_COL32_WHITE, radius::m);
    else {
        dl->AddRectFilled(e.pic_min, e.pic_max, color::raised, radius::m);
        spinner(dl, {(e.pic_min.x + e.pic_max.x) * 0.5f, (e.pic_min.y + e.pic_max.y) * 0.5f}, 8.f, color::text_3);
    }
}

static CardEvent fx_card(AppState& s, const FxInfo& fx, float w) {
    Card c{.w = w, .h = std::floor(w * 0.9f) + 25.f, .title = fx.name, .addable = true};
    ImGui::PushID((int)fx.type);
    CardEvent e{};
    if (!on_screen(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return e; }
    e = card_begin("fx", c);
    ImGuiID uid = ImGui::GetItemID();
    float t = hover_time(uid, e.hovered);
    fx_picture(ImGui::GetWindowDrawList(), preview_ready((uint64_t)fx.type) ? video_fx_preview_texture(fx.type, e.hovered ? t : 0.6f, e.hovered) : 0, e);
    card_end(e, c);
    int ft = (int)fx.type;
    drag_source("FX_CREATIVE", &ft, sizeof ft, fx.name);
    if (t > 0.45f && !ImGui::IsItemActive()) {
        bool flip = false;
        int sw = 0, sh = 0, rw = 0, rh = 0;
        uintptr_t src = fx_preview_source_tex(s, &flip, &sw, &sh);
        // These three preview on their own upright picture.
        if (fx.type == FXType::KenBurns || fx.type == FXType::SkinSmooth || fx.type == FXType::GlowUp) flip = false;
        fx_render_dims(sw, sh, &rw, &rh);
        popover((ImTextureID)video_fx_preview_big(fx.type, t, src, rw, rh), (float)rw, (float)rh, flip, fx.name, fx.tagline);
    }
    if (card_add(e.pic_min, c.w, (int)uid, e.hovered) || e.double_clicked) library_add_effect(s, fx.type);
    ImGui::PopID();
    return e;
}

static const char* fx_category(const FxInfo& f) {
    for (const char* c : fx_categories()) if (!std::strcmp(c, f.category)) return c;
    return "Other";
}

static void video_effects(AppState& s) {
    fxp_motion_advance(ImGui::GetTime());
    static Filter f;
    static const std::vector<const char*> cats = [] {
        std::vector<const char*> v;
        for (const char* c : fx_categories())
            for (const FxInfo& x : fx_catalog())
                if (!fx_type_is_adjustment_style(x.type) && !std::strcmp(fx_category(x), c)) { v.push_back(c); break; }
        return v;
    }();
    filter_bar("fx", f, cats);
    bool any = false;
    for (const char* cat : cats) {
        if (!f.cat.empty() && f.cat != cat) continue;
        bool head = false;
        Grid g(108.f);
        for (const FxInfo& x : fx_catalog()) {
            if (fx_type_is_adjustment_style(x.type) || std::strcmp(fx_category(x), cat) || !shown(f, cat, x.name, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label(cat);
            head = any = true;
            g.next();
            fx_card(s, x, g.cell_w());
        }
    }
    nothing_found(f, any);
}

static uintptr_t grade_preview(const EffectPreset& p, int id, bool live) {
    return video_adj_preview_texture(id, p.fx_color_on ? p.fx_brightness : 0.f, p.fx_color_on ? p.fx_contrast : 1.f,
                                     p.fx_color_on ? p.fx_saturation : 1.f, p.fx_color_on ? p.fx_hue : 0.f,
                                     p.fx_blur_on ? p.fx_blur : 0.f, p.fx_vignette_on ? p.fx_vignette : 0.f, live);
}

static void filters_panel(AppState& s) {
    fxp_motion_advance(ImGui::GetTime());
    static Filter f;
    std::vector<const char*> cats = {"Color", "Looks", "Blur", "Vignette", "Combo"};
    if (!s.user_presets.empty()) cats.insert(cats.begin(), "Mine");
    if (!runtime_fx_list().empty()) cats.push_back("Custom");
    filter_bar("filters", f, cats);
    bool any = false;

    const int builtin = (int)g_builtin_presets.size();
    int remove = -1;
    auto grade_card = [&](const EffectPreset& p, int id, float w) {
        Card c{.w = w, .h = std::floor(w * 0.9f) + 25.f, .title = p.name, .addable = true};
        ImGui::PushID(id);
        if (!on_screen(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return; }
        CardEvent e = card_begin("grade", c);
        ImGuiID uid = ImGui::GetItemID();
        fx_picture(ImGui::GetWindowDrawList(), grade_preview(p, id, e.hovered), e);
        card_end(e, c);
        drag_source("FX_PRESET", &id, sizeof id, p.name.c_str());
        if (hover_time(uid, e.hovered) > 0.45f && !ImGui::IsItemActive()) {
            bool flip = false;
            int sw = 0, sh = 0, rw = 0, rh = 0;
            uintptr_t src = fx_preview_source_tex(s, &flip, &sw, &sh);
            fx_render_dims(sw, sh, &rw, &rh);
            uintptr_t big = video_adj_preview_big(src, rw, rh, p.fx_color_on ? p.fx_brightness : 0.f, p.fx_color_on ? p.fx_contrast : 1.f,
                                                  p.fx_color_on ? p.fx_saturation : 1.f, p.fx_color_on ? p.fx_hue : 0.f,
                                                  p.fx_blur_on ? p.fx_blur : 0.f, p.fx_vignette_on ? p.fx_vignette : 0.f);
            popover((ImTextureID)big, (float)rw, (float)rh, flip, p.name.c_str(), nullptr);
        }
        if (card_add(e.pic_min, c.w, (int)uid, e.hovered) || e.double_clicked) add_grade(s, p);
        if (id >= builtin) {
            if (e.context) ImGui::OpenPopup("menu");
            if (menu_begin("menu")) {
                if (menu_item(ico::trash, "Delete filter", nullptr, true, false, true)) remove = id - builtin;
                menu_end();
            }
        }
        ImGui::PopID();
    };
    auto grades = [&](const char* label, const std::vector<EffectPreset>& list, int base, PresetCategory cat) {
        bool head = false;
        Grid g(108.f);
        for (int i = 0; i < (int)list.size(); ++i) {
            if (list[(size_t)i].category != cat || !shown(f, label, list[(size_t)i].name.c_str())) continue;
            if (!head && f.cat.empty()) group_label(label);
            head = any = true;
            g.next();
            grade_card(list[(size_t)i], base + i, g.cell_w());
        }
    };
    grades("Mine", s.user_presets, builtin, PresetCategory::User);
    grades("Color", g_builtin_presets, 0, PresetCategory::Color);
    {
        bool head = false;
        Grid g(108.f);
        for (const FxInfo& x : fx_catalog()) {
            if (!fx_type_is_adjustment_style(x.type) || !shown(f, "Looks", x.name, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label("Looks");
            head = any = true;
            g.next();
            fx_card(s, x, g.cell_w());
        }
    }
    grades("Blur", g_builtin_presets, 0, PresetCategory::Blur);
    grades("Vignette", g_builtin_presets, 0, PresetCategory::Vignette);
    grades("Combo", g_builtin_presets, 0, PresetCategory::Combo);
    if (remove >= 0) {
        s.user_presets.erase(s.user_presets.begin() + remove);
        presets_save_user(s.user_presets);
    }

    // Shaders from the user's effects folder, applied to the selected clip.
    const auto& defs = runtime_fx_list();
    bool head = false;
    for (int i = 0; i < (int)defs.size(); ++i) {
        const RuntimeFXDef& d = defs[(size_t)i];
        if (!shown(f, "Custom", d.name.c_str(), d.description.c_str())) continue;
        if (!head && f.cat.empty()) group_label("Custom");
        head = any = true;
        const bool failed = d.program == 0;
        Clip* c = const_cast<Clip*>(selected(s));
        ImGui::PushID(20000 + i);
        RowEvent e = list_row("rfx", failed ? ico::warning : ico::code, d.name.c_str(),
                              failed ? "Does not compile" : d.description.empty() ? d.category.c_str() : d.description.c_str(), false,
                              c && c->runtime_fx_id == d.id);
        if (failed) tip(d.compile_error.c_str());
        else drag_source("FX_RUNTIME", &i, sizeof i, d.name.c_str());
        if (e.clicked && !failed) {
            if (c) {
                c->runtime_fx_id = d.id;
                c->runtime_fx_params.clear();
                for (auto& p : d.params) c->runtime_fx_params.push_back(p.default_val);
                c->runtime_fx_amount = 1.f;
                history_push(s, "Apply " + d.name);
            } else toast(Note::Info, "Select a clip first, or drag the filter onto one");
        }
        ImGui::PopID();
    }
    nothing_found(f, any);
}

static void apply_body_effect(AppState& s, const BodyFXInfo& info) {
    Clip* c = const_cast<Clip*>(selected(s));
    auto defaults = [&](Clip& b) {
        b.body_fx_type = info.type;
        for (int i = 0; i < 4; ++i) b.body_fx_params[i] = i < info.n_params ? info.params[i].default_val : 0.5f;
    };
    if (c && c->clip_type == ClipType::BodyFX) {
        defaults(*c);
        history_push(s, std::string("Body effect: ") + info.name);
        return;
    }
    if (!c || c->clip_type != ClipType::Video) {
        toast(Note::Info, "Select a video clip first, or drag the effect onto one");
        return;
    }
    // Attached to the clip at once and stretched over all of it.
    int ti = s.selected_track, host = s.selected_clip;
    Clip b;
    b.clip_type = ClipType::BodyFX;
    b.start = c->start;
    b.end = c->end;
    defaults(b);
    auto& clips = s.tracks[(size_t)ti].clips;
    clips.push_back(std::move(b));
    s.selected_clip = timeline_couple_fx_brick(s, ti, (int)clips.size() - 1, host);
    history_push(s, std::string("Add ") + info.name);
    if (clips[(size_t)host].bg_remove_status != BgRemoveStatus::Ready) bg_remove_start(s, ti, host);
}

static void body_effects(AppState& s) {
    static Filter f;
    const BodyFXInfo* infos = body_fx_info_list();
    const int n = body_fx_info_count();
    static const std::vector<const char*> cats = [&] {
        std::vector<const char*> v;
        for (int i = 0; i < n; ++i)
            if (std::none_of(v.begin(), v.end(), [&](const char* c) { return !std::strcmp(c, infos[i].category); })) v.push_back(infos[i].category);
        return v;
    }();
    filter_bar("body", f, cats);
    const Clip* c = selected(s);
    const bool ready = c && (c->clip_type == ClipType::Video || c->clip_type == ClipType::BodyFX);
    if (!ready) notice(Note::Info, "Select a video clip with a person in it.");
    bool any = false;
    for (const char* cat : cats) {
        if (!f.cat.empty() && f.cat != cat) continue;
        bool head = false;
        Grid g(108.f);
        for (int i = 0; i < n; ++i) {
            const BodyFXInfo& x = infos[i];
            if (std::strcmp(x.category, cat) || !shown(f, cat, x.name, x.tagline)) continue;
            if (!head && f.cat.empty()) group_label(cat);
            head = any = true;
            g.next();
            Card k{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.9f) + 25.f, .title = x.name,
                   .selected = c && c->clip_type == ClipType::BodyFX && c->body_fx_type == x.type, .addable = ready};
            ImGui::PushID(i);
            if (!on_screen(k.h)) { ImGui::Dummy({k.w, k.h}); ImGui::PopID(); continue; }
            CardEvent e = card_begin("body", k);
            ImGuiID uid = ImGui::GetItemID();
            float t = hover_time(uid, e.hovered);
            uintptr_t tex = preview_ready(1ull << 32 | (uint64_t)x.type) ? body_fx_preview_texture(x.type, e.hovered ? t : 0.6f, e.hovered) : 0;
            fx_picture(ImGui::GetWindowDrawList(), tex, e);
            card_end(e, k);
            int bt = (int)x.type;
            drag_source("FX_BODY", &bt, sizeof bt, x.name);
            if (t > 0.45f && !ImGui::IsItemActive()) popover((ImTextureID)tex, 144.f, 256.f, false, x.name, x.tagline);
            bool add = k.addable && card_add(e.pic_min, k.w, (int)uid, e.hovered);
            if (add || e.double_clicked || (e.clicked && c && c->clip_type == ClipType::BodyFX)) apply_body_effect(s, x);
            ImGui::PopID();
        }
    }
    nothing_found(f, any);
}

// ── Audio effects ────────────────────────────────────────────────────────────

static Icon audio_fx_icon(FXType t) {
    switch (t) {
        case FXType::AudioAutotune:     return ico::music_note;
        case FXType::AudioPitch:        return ico::arrows_vertical;
        case FXType::AudioFormant:      return ico::user_sound;
        case FXType::AudioDelay:        return ico::repeat;
        case FXType::AudioReverb:       return ico::waves;
        default:                        return ico::microphone_stage;
    }
}

void library_add_audio_effect(AppState& s, FXType type) {
    auto has_audio = [&](int t) {
        for (auto& c : s.tracks[(size_t)t].clips) if (c.clip_type == ClipType::Audio) return true;
        return false;
    };
    int track = s.selected_track >= 0 && s.selected_track < (int)s.tracks.size() && has_audio(s.selected_track) ? s.selected_track : -1;
    for (int i = 0; i < (int)s.tracks.size() && track < 0; ++i) if (has_audio(i)) track = i;
    const char* name = fx_type_display(type);
    if (track < 0) {
        Track t;
        t.name = name;
        s.tracks.push_back(std::move(t));
        track = (int)s.tracks.size() - 1;
    }
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = type;
    c.start = s.playhead;
    c.end = c.start + 5.f;
    c.audio_fx.autotune_on      = type == FXType::AudioAutotune;
    c.audio_fx.pitch_on         = type == FXType::AudioPitch;
    c.audio_fx.formant_on       = type == FXType::AudioFormant;
    c.audio_fx.delay_on         = type == FXType::AudioDelay;
    c.audio_fx.reverb_on        = type == FXType::AudioReverb;
    c.audio_fx.voice_convert_on = type == FXType::AudioVoiceConvert;
    place(s, track, std::move(c), PanelView::OverrideAudioFX, std::string("Add ") + name);
}

static void audio_effects(AppState& s) {
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    for (const FxInfo& x : audio_fx_catalog()) {
        ImGui::PushID((int)x.type);
        RowEvent e = list_row("afx", audio_fx_icon(x.type), x.name, x.tagline, true);
        int ft = (int)x.type;
        drag_source("FX_AUDIO", &ft, sizeof ft, x.name);
        if (e.add || (e.hovered && ImGui::IsMouseDoubleClicked(0))) library_add_audio_effect(s, x.type);
        ImGui::PopID();
    }
    gap(space::s);
    group_label("Mixing");
    if (list_row("bus", ico::tree_structure, "Audio bus", "Level and effects for the tracks below it", true).add) {
        add_bus_brick(s);
        shell_inspect(PanelView::Clip);
    }
    ImGui::PopStyleVar();
}

// ── Record ───────────────────────────────────────────────────────────────────

static void record_panel(AppState& s) {
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    bool go = false;
    if (list_row("mic", ico::microphone, "Voice", "Loop takes and pick the best one", false).clicked) { add_record_brick(s); go = true; }
    if (list_row("cam", ico::video_camera, "Camera", "Record yourself in time with the song", false).clicked) { add_video_record_brick(s); go = true; }
    if (list_row("photo", ico::camera, "Photo", "Take a still with the camera", false).clicked) { add_photo_capture_brick(s); go = true; }
    ImGui::PopStyleVar();
    if (go) shell_inspect(PanelView::Clip);
    gap(space::xs);
    text_wrapped(Text::Caption, "Adds a recording clip at the playhead. Its controls open on the right.", color::text_3);
}

// ── Entry points ─────────────────────────────────────────────────────────────

void library_panel(AppState& s, PanelView view) {
    switch (view) {
        case PanelView::LibBin:    project_media(s); break;
        case PanelView::LibVID:    media_browser(s, true); break;
        case PanelView::LibIMG:    media_browser(s, false); break;
        case PanelView::LibAUD:    audio_files(s); break;
        case PanelView::LibAFX:    audio_effects(s); break;
        case PanelView::LibText:   text_panel(s); break;
        case PanelView::LibLyric:  lyrics_panel(s); break;
        case PanelView::LibShape:  shapes_panel(s); break;
        case PanelView::LibBG:     backgrounds_panel(s); break;
        case PanelView::LibFX:     video_effects(s); break;
        case PanelView::LibBFX:    body_effects(s); break;
        case PanelView::LibAdj:    filters_panel(s); break;
        case PanelView::LibRecord: record_panel(s); break;
        default: break;
    }
    gap(space::l);
}

const std::vector<LibraryEntry>& library_entries(AppState& s) {
    static std::vector<LibraryEntry> v;
    static size_t s_user = (size_t)-1;
    if (s_user == s.user_presets.size()) return v;
    s_user = s.user_presets.size();
    v.clear();
    struct Panel { const char* name; const char* words; Icon icon; PanelView view; };
    static const Panel panels[] = {
        {"Project media", "bin files", ico::film_strip, PanelView::LibBin}, {"Videos", "pexels stock footage", ico::film_strip, PanelView::LibVID},
        {"Images", "pexels stock photos pictures", ico::image, PanelView::LibIMG}, {"Audio files", "songs music", ico::music_notes, PanelView::LibAUD},
        {"Audio effects", "autotune reverb", ico::faders, PanelView::LibAFX}, {"Text", "titles", ico::text_t, PanelView::LibText},
        {"Lyrics", "captions", ico::subtitles, PanelView::LibLyric}, {"Shapes", "vector", ico::shapes, PanelView::LibShape},
        {"Backdrops", "backgrounds", ico::gradient, PanelView::LibBG}, {"Video effects", "fx", ico::sparkle, PanelView::LibFX},
        {"Body effects", "person cutout fx", ico::person_arms_spread, PanelView::LibBFX}, {"Filters", "color grade lut adjustment", ico::circles_three, PanelView::LibAdj},
        {"Recording", "record mic camera", ico::microphone, PanelView::LibRecord},
    };
    for (const Panel& p : panels) v.push_back({p.name, "Panel", p.words, p.icon, [view = p.view](AppState&) { shell_open_library(view); }});
    for (const FxInfo& x : fx_catalog())
        v.push_back({x.name, fx_type_is_adjustment_style(x.type) ? "Filter" : "Effect", x.category, ico::sparkle, [t = x.type](AppState& a) { library_add_effect(a, t); }});
    for (const FxInfo& x : audio_fx_catalog()) v.push_back({x.name, "Audio effect", "sound", audio_fx_icon(x.type), [t = x.type](AppState& a) { library_add_audio_effect(a, t); }});
    for (const EffectPreset& p : g_builtin_presets) v.push_back({p.name, "Filter", "color grade", ico::circles_three, [p](AppState& a) { add_grade(a, p); }});
    for (const EffectPreset& p : s.user_presets) v.push_back({p.name, "My filter", "color grade", ico::circles_three, [p](AppState& a) { add_grade(a, p); }});
    for (int i = 0; i < body_fx_info_count(); ++i) {
        const BodyFXInfo* x = &body_fx_info_list()[i];
        v.push_back({x->name, "Body effect", "person", ico::person_arms_spread, [x](AppState& a) { apply_body_effect(a, *x); }});
    }
    for (int i = 0; i < g_n_bg_presets; ++i) v.push_back({g_bg_presets[i].label, "Backdrop", "background", ico::gradient, [id = g_bg_presets[i].id](AppState& a) { library_add_background(a, id); }});
    for (auto& k : kShapes) v.push_back({shape_preset_name(k.p), "Shape", "vector", k.icon, [p = k.p](AppState& a) { add_shape(a, p); }});
    return v;
}
