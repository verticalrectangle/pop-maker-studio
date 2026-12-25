#include "library_internal.h"
#include "canvas.h"
#include "fx_catalog.h"
#include "panel_animation.h"
#include "panel_clip.h"
#include "prefs.h"
#include "screens.h"
#include "shell.h"
#include "text_styles.h"
#include "timeline.h"
#include "../bg_presets.h"
#include "../body_fx.h"
#include "../presets.h"
#include "../shape.h"
#include "../transcribe.h"
#include <algorithm>
#include <cmath>
#include <cstring>

using namespace kit;

// ── Shared pieces ────────────────────────────────────────────────────────────

int library_free_track(AppState& s, const std::string& name) {
    int t = find_empty_track(s);
    if (t >= 0) return t;
    Track nt;
    nt.name = name;
    s.tracks.insert(s.tracks.begin(), std::move(nt));
    return 0;
}

void library_place(AppState& s, int track, Clip c, PanelView view, const std::string& history) {
    auto& clips = s.tracks[(size_t)track].clips;
    clips.push_back(std::move(c));
    s.selected_track = track;
    s.selected_clip = (int)clips.size() - 1;
    s.clip_selection.clear();
    clip_flash(s, track, s.selected_clip, /*reveal=*/true);
    s_panel_view = view;
    history_push(s, history);
}

Clip* library_selected(AppState& s) {
    if (s.selected_track < 0 || s.selected_track >= (int)s.tracks.size()) return nullptr;
    auto& c = s.tracks[(size_t)s.selected_track].clips;
    return s.selected_clip >= 0 && s.selected_clip < (int)c.size() ? &c[(size_t)s.selected_clip] : nullptr;
}

// Payload plus a small label that follows the mouse.
void library_drag(const char* type, const void* data, size_t n, const char* name) {
    if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) return;
    ImGui::SetDragDropPayload(type, data, n);
    text(Text::Label, name, color::text, 220.f);
    ImGui::EndDragDropSource();
}

// Big preview beside the library once a card has been hovered for a moment.
static double s_hover_since = 0.0;
static ImGuiID s_hover_id = 0;
float library_hover_time(ImGuiID id, bool hovered) {
    double now = ImGui::GetTime();
    if (!hovered) { if (s_hover_id == id) s_hover_id = 0; return 0.f; }
    if (s_hover_id != id) { s_hover_id = id; s_hover_since = now; }
    return (float)(now - s_hover_since);
}
void library_popover(ImTextureID tex, float iw, float ih, bool flip, const char* name, const char* hint) {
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

std::string library_title(const std::string& name) {
    std::string s = name;
    for (size_t i = 1; i + 1 < s.size(); ++i)
        if (s[i - 1] == ' ' && std::islower((unsigned char)s[i + 1])) s[i] = (char)std::tolower((unsigned char)s[i]);
    return s;
}

// ── Categories, favorites, recents ───────────────────────────────────────────

static const char* const kFavorites = "Favorites";

bool library_is_favorite(const std::string& key) {
    auto& f = prefs().favorites;
    return std::find(f.begin(), f.end(), key) != f.end();
}
void library_star(const std::string& key, const CardEvent& e, ImGuiID card_id) {
    const bool on = library_is_favorite(key);
    if (!card_star(e.pic_min, (int)card_id, on, e.hovered)) return;
    auto& f = prefs().favorites;
    if (on) f.erase(std::find(f.begin(), f.end(), key));
    else f.push_back(key);
}
void library_used(const std::string& key) {
    auto& r = prefs().recent;
    std::erase(r, key);
    r.insert(r.begin(), key);
    // Per kind, so adding titles does not push the effects out.
    const std::string kind = key.substr(0, key.find(':') + 1);
    int n = 0;
    std::erase_if(r, [&](const std::string& k) { return k.starts_with(kind) && ++n > 6; });
}
std::vector<std::string> library_recent(const char* kind) {
    std::vector<std::string> v;
    for (const std::string& k : prefs().recent) if (k.starts_with(kind)) v.push_back(k);
    return v;
}

void LibraryFilter::bar(const std::vector<const char*>& cats) {
    const auto& f = prefs().favorites;
    const bool any = std::any_of(f.begin(), f.end(), [&](const std::string& k) { return k.starts_with(kind); });
    if (!any) {
        if (cat == kFavorites) cat.clear();
        category_pills(kind, cats, cat, query);
        return;
    }
    std::vector<const char*> v{kFavorites};
    v.insert(v.end(), cats.begin(), cats.end());
    category_pills(kind, v, cat, query);
}
bool LibraryFilter::shows(const std::string& key, const char* c, const char* a, const char* b) const {
    return (cat.empty() || (cat == kFavorites ? library_is_favorite(key) : c && cat == c)) && lib_search_match(query, a, b);
}
void LibraryFilter::nothing_found(bool any) const {
    if (!any) empty_state(ico::magnifying_glass, "Nothing found", cat.empty() ? "Try another word." : "Try another word, or All.");
}

// Wide row for things without a picture.
LibraryRow library_row(const char* id, Icon ic, const char* title, const char* sub, bool addable, bool selected, bool disabled) {
    const float h = sub ? 48.f : 40.f, w = ImGui::GetContentRegionAvail().x;
    if (addable) ImGui::SetNextItemAllowOverlap();
    if (disabled) ImGui::BeginDisabled();
    LibraryRow e{};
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

// ── Text ─────────────────────────────────────────────────────────────────────

static void add_text(AppState& s, int preset) {
    library_used(std::string("text:") + text_presets()[(size_t)preset].name);
    s_edit_focus_next = true;                   // typing replaces the sample words at once
    library_place(s, library_free_track(s, "Text"), text_preset_clip(preset, s.playhead), PanelView::Clip, "Add text");
}
void library_add_text(AppState& s) { add_text(s, 0); }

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
    library_place(s, track, make_lyric_brick(s, s.playhead), PanelView::Clip, "Add lyric line");
}

// Each card is drawn by the renderer the clip uses, so it looks like the result.
static void text_panel(AppState& s) {
    static LibraryFilter f{.kind = "text:"};
    const auto presets = text_presets();
    static const std::vector<const char*> cats = [&] {
        std::vector<const char*> v;
        for (const TextPreset& p : presets) if (v.empty() || std::strcmp(v.back(), p.group)) v.push_back(p.group);
        return v;
    }();
    f.bar(cats);
    Clip* sel = library_selected(s);
    if (sel && sel->clip_type != ClipType::Text) sel = nullptr;
    bool any = false;
    const char* group = nullptr;
    Grid g(120.f);
    for (int i = 0; i < (int)presets.size(); ++i) {
        const TextPreset& p = presets[(size_t)i];
        const std::string key = std::string("text:") + p.name;
        if (!f.shows(key, p.group, p.name, p.group)) continue;
        any = true;
        if (f.plain() && (!group || std::strcmp(group, p.group))) { group_label(group = p.group); g = Grid(120.f); }
        g.next();
        const Card c{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.6f) + 25.f, .title = p.name, .addable = true};
        if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); continue; }
        const CardEvent e = card_begin(p.name, c);
        const ImGuiID id = ImGui::GetItemID();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(e.pic_min, e.pic_max, hex(0x26262C), radius::m);
        const float t = library_hover_time(id, e.hovered);
        draw_text_preset(dl, e.pic_min, e.pic_max, p, e.hovered ? t : -1.f);
        if (e.hovered) keep_awake();
        card_end(e, c);
        library_drag("TEXT_STYLE", &i, sizeof i, p.name);
        library_star(key, e, id);
        const bool add = card_add(e.pic_min, c.w, (int)id, e.hovered);
        // With a title selected a click restyles it; + always adds.
        if (add || (e.clicked && !sel)) { add_text(s, i); break; }
        if (e.clicked) {
            const Clip look = text_preset_clip(i, 0.f);
            const int pos = sel->sub_pos;
            const float x = sel->sub_pos_x, y = sel->sub_pos_y, w = sel->sub_wrap_w;
            text_look_copy(*sel, look);
            sel->sub_pos = pos; sel->sub_pos_x = x; sel->sub_pos_y = y; sel->sub_wrap_w = w;     // it stays where it was put
            history_push(s, std::string("Text style: ") + p.name);
        }
    }
    f.nothing_found(any);
}

static void lyrics_panel(AppState& s) {
    const Clip* song = nullptr;
    for (ClipType kind : {ClipType::Audio, ClipType::Video})
        for (const Track& t : s.tracks) for (const Clip& c : t.clips)
            if (!song && c.clip_type == kind && !c.text.empty() && !is_image_path(c.text)) song = &c;
    if (!s.words_cache.empty()) {
        if (button("Choose a lyric video style", {.kind = Kind::Primary, .icon = ico::microphone_stage, .width = -1.f})) shell_inspect(PanelView::Typography);
        text_wrapped(Text::Caption, "The lyrics of this song are known. A style animates them all, in time with the singing.", color::text_3);
    } else if (transcribe_running()) {
        button("Finding the lyrics", {.width = -1.f, .busy = true});
        text_wrapped(Text::Caption, "This takes a few minutes for a whole song. You can keep working.", color::text_3);
    } else if (!song) {
        text_wrapped(Text::Caption, "Add a song and its lyrics can be found, timed and animated for you.", color::text_3);
        if (button("Add a song", {.icon = ico::music_notes, .width = -1.f})) shell_open_library(PanelView::LibAUD);
    } else if (!speech_ready()) {
        if (notice(Note::Info, "Finding the lyrics of a song needs extra files.", "Settings")) s.show_settings_modal = true;
    } else {
        if (button("Make a lyric video", {.kind = Kind::Primary, .icon = ico::microphone_stage, .width = -1.f})) make_lyric_video(s, std::string(song->text));
        text_wrapped(Text::Caption, "Finds the lyrics of your song, times every word and animates them.", color::text_3);
    }
    gap(space::s);
    group_label("By hand");
    LibraryRow e = library_row("line", ico::text_t, "Lyric line", "Type the words yourself", true);
    int zero = 0;
    library_drag("LYRIC_BRICK", &zero, sizeof zero, "Lyric line");
    if (e.add || e.clicked) library_add_lyric(s);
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
    library_place(s, library_free_track(s, "Shape"), std::move(c), PanelView::Clip, std::string("Add ") + shape_preset_name(p));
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
    Clip* c = library_selected(s);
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
    library_place(s, library_free_track(s, "Backdrop"), std::move(c), PanelView::OverrideBG, "Add " + library_title(pr->label));
}

static constexpr float kPi = 3.14159265f;

// The presets paint plain rectangles; this covers what sticks out of the card.
static void round_corners(ImDrawList* dl, ImVec2 a, ImVec2 b) {
    constexpr float r = radius::m;
    const struct { ImVec2 corner, center; float from; } k[] = {
        {a, {a.x + r, a.y + r}, kPi}, {{b.x, a.y}, {b.x - r, a.y + r}, kPi * 1.5f}, {b, {b.x - r, b.y - r}, 0.f}, {{a.x, b.y}, {a.x + r, b.y - r}, kPi * 0.5f}};
    for (auto& c : k) {
        dl->PathLineTo(c.corner);
        dl->PathArcTo(c.center, r, c.from + kPi * 0.5f, c.from, 8);
        dl->PathFillConcave(color::panel);
    }
}

static void backgrounds_panel(AppState& s) {
    static LibraryFilter f{.kind = "bg:"};
    static const std::vector<const char*> cats = [] {
        std::vector<const char*> v;
        for (int i = 0; i < g_n_bg_presets; ++i)
            if (std::none_of(v.begin(), v.end(), [&](const char* c) { return !std::strcmp(c, g_bg_presets[i].category); }))
                v.push_back(g_bg_presets[i].category);
        return v;
    }();
    f.bar(cats);
    Clip* sel = selected_background(s);
    Grid g(108.f);
    bool any = false;
    float now = (float)ImGui::GetTime();
    for (int i = 0; i < g_n_bg_presets; ++i) {
        const BgPreset& p = g_bg_presets[i];
        const std::string key = std::string("bg:") + p.id;
        if (!f.shows(key, p.category, p.label, p.category)) continue;
        any = true;
        g.next();
        const std::string title = library_title(p.label);
        Card c{.w = g.cell_w(), .h = std::floor(g.cell_w() * 0.62f) + 25.f, .title = title, .selected = sel && sel->text == p.id, .addable = true};
        if (!library_visible(c.h)) { ImGui::Dummy({c.w, c.h}); continue; }
        CardEvent e = card_begin(p.id, c);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(e.pic_min, e.pic_max, true);
        // Moves under the mouse, rests on a representative moment otherwise.
        if (e.hovered) keep_awake();
        draw_bg_preset(p.id, dl, e.pic_min, c.w, e.pic_max.y - e.pic_min.y, e.hovered ? now : 2.f, p.default_speed, 1.f, p.dc1, p.dc2, p.dc3);
        dl->PopClipRect();
        round_corners(dl, e.pic_min, e.pic_max);
        ImGuiID uid = ImGui::GetItemID();
        card_end(e, c);
        library_drag("BG_PRESET", p.id, std::strlen(p.id) + 1, p.label);
        library_star(key, e, uid);
        bool add = card_add(e.pic_min, c.w, (int)uid, e.hovered);
        // With a backdrop selected a click swaps its look; + always adds.
        if (add || (e.clicked && !sel)) library_add_background(s, p.id);
        else if (e.clicked && sel->text != p.id) {
            sel->text = p.id;
            std::memcpy(sel->bg_c1, p.dc1, sizeof sel->bg_c1);
            std::memcpy(sel->bg_c2, p.dc2, sizeof sel->bg_c2);
            std::memcpy(sel->bg_c3, p.dc3, sizeof sel->bg_c3);
            history_push(s, "Backdrop: " + title);
        }
    }
    f.nothing_found(any);
}

// ── Record ───────────────────────────────────────────────────────────────────

static void record_panel(AppState& s) {
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 4.f);
    bool go = false;
    if (library_row("mic", ico::microphone, "Voice", "Loop takes and pick the best one", false).clicked) { add_record_brick(s); go = true; }
    if (library_row("cam", ico::video_camera, "Camera", "Record yourself in time with the song", false).clicked) { add_video_record_brick(s); go = true; }
    if (library_row("photo", ico::camera, "Photo", "Take a still with the camera", false).clicked) { add_photo_capture_brick(s); go = true; }
    ImGui::PopStyleVar();
    if (go) shell_inspect(PanelView::Clip);
    gap(space::xs);
    text_wrapped(Text::Caption, "Adds a recording clip at the playhead. Its controls open on the right.", color::text_3);
}

// ── Entry points ─────────────────────────────────────────────────────────────

void library_panel(AppState& s, PanelView view) {
    switch (view) {
        case PanelView::LibBin:    library_project_media(s); break;
        case PanelView::LibVID:    library_media_browser(s, true); break;
        case PanelView::LibIMG:    library_media_browser(s, false); break;
        case PanelView::LibAUD:    library_audio_files(s); break;
        case PanelView::LibAFX:    library_audio_effects(s); break;
        case PanelView::LibText:   text_panel(s); break;
        case PanelView::LibLyric:  lyrics_panel(s); break;
        case PanelView::LibShape:  shapes_panel(s); break;
        case PanelView::LibBG:     backgrounds_panel(s); break;
        case PanelView::LibFX:     library_video_effects(s); break;
        case PanelView::LibBFX:    library_body_effects(s); break;
        case PanelView::LibAdj:    library_filters(s); break;
        case PanelView::LibRecord: record_panel(s); break;
        default: break;
    }
    ImGui::Dummy({1.f, space::l});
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
    for (int i = 0; i < (int)text_presets().size(); ++i)
        v.push_back({text_presets()[(size_t)i].name, "Title", text_presets()[(size_t)i].group, ico::text_t, [i](AppState& a) { add_text(a, i); }});
    for (const FxInfo& x : fx_catalog())
        v.push_back({x.name, fx_type_is_adjustment_style(x.type) ? "Filter" : "Effect", x.category, ico::sparkle, [t = x.type](AppState& a) { library_add_effect(a, t); }});
    for (const FxInfo& x : audio_fx_catalog()) v.push_back({x.name, "Audio effect", "sound", library_audio_fx_icon(x.type), [t = x.type](AppState& a) { library_add_audio_effect(a, t); }});
    for (const EffectPreset& p : g_builtin_presets) v.push_back({library_title(p.name), "Filter", "color grade", ico::circles_three, [p](AppState& a) { library_add_filter(a, p); }});
    for (const EffectPreset& p : s.user_presets) v.push_back({p.name, "My filter", "color grade", ico::circles_three, [p](AppState& a) { library_add_filter(a, p); }});
    for (int i = 0; i < body_fx_info_count(); ++i) {
        const BodyFXInfo* x = &body_fx_info_list()[i];
        v.push_back({x->title, "Body effect", "person", ico::person_arms_spread, [x](AppState& a) { library_apply_body_effect(a, *x); }});
    }
    for (int i = 0; i < g_n_bg_presets; ++i) v.push_back({library_title(g_bg_presets[i].label), "Backdrop", "background", ico::gradient, [id = g_bg_presets[i].id](AppState& a) { library_add_background(a, id); }});
    for (auto& k : kShapes) v.push_back({shape_preset_name(k.p), "Shape", "vector", k.icon, [p = k.p](AppState& a) { add_shape(a, p); }});
    return v;
}
