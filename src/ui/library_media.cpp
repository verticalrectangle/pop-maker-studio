// Library: project media, stock footage and audio files.
#include "library_internal.h"
#include "inspector.h"
#include "panel_media.h"
#include "project_actions.h"
#include "timeline.h"
#include "../audio.h"
#include "../filepicker.h"
#include "../pexels_api.h"
#include "../proxy.h"
#include "../video.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;
using namespace kit;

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
    int track = library_free_track(s, fp.stem().string());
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
        library_place(s, track, std::move(c), PanelView::Clip, "Add " + fp.filename().string());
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
    if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); return false; }
    std::string dur;
    if (float d = media_duration(path); d > 0.f && k != MediaKind::Image) { dur = fmt_time_short(d); c.badge = dur.c_str(); }
    Thumb t = media_thumb(path);
    CardEvent e = card("media", c, &t);
    library_drag(payload_type(k), path.c_str(), path.size() + 1, name.c_str());
    if (t.state == ThumbState::Ready && library_hover_time(ImGui::GetItemID(), e.hovered) > 0.5f)
        library_popover(t.tex, t.w, t.h, false, name.c_str(), nullptr);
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

void library_project_media(AppState& s) {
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
        if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); ImGui::PopID(); continue; }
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
            library_drag(video ? "MEDIA_VID" : "MEDIA_IMG", path.c_str(), path.size() + 1, title.c_str());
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

void library_media_browser(AppState& s, bool video) {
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

void library_audio_files(AppState& s) {
    import_button(s, "Import audio", "Open audio", "Audio", "*.wav *.mp3 *.m4a *.flac *.aac *.ogg");
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    bool any = false;
    std::string drop;
    for (const std::string& path : recent_media().audio) {
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        any = true;
        ImGui::PushID(path.c_str());
        if (library_visible(48.f)) {
            fs::path fp(path);
            std::string name = fp.stem().string(), ext = fp.extension().string();
            for (char& c : ext) c = (char)std::toupper((unsigned char)c);
            float d = media_duration(path);
            std::string sub = (d > 0.f ? fmt_time_short(d) + "  " : "") + (ext.empty() ? "" : ext.substr(1));
            LibraryRow e = library_row("row", ico::waveform, name.c_str(), sub.c_str(), true);
            library_drag("MEDIA_AUD", path.c_str(), path.size() + 1, name.c_str());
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
    if (!any) text_wrapped(Text::Caption, "Songs and voice files you use are kept here for the next project.", color::text_3);
    gap(space::s);
    if (section("Speech from text", false)) speech_generator(s);
}

