// Things dragged here from the library.
#include "internal.h"
#include "../../bg_presets.h"
#include "../../bg_remove.h"
#include "../../body_fx.h"
#include "../../proxy.h"
#include "../../runtime_fx.h"
#include "../../video.h"
#include "../panel_fx.h"
#include "../text_styles.h"
#include <imgui_internal.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>

namespace fs = std::filesystem;

namespace tl {

namespace {

struct Incoming {
    Clip clip;
    std::string what;                   // undo label
    bool needs_own_track = false;       // on a new track: its place in the stack matters, never reuse an empty one
};

Clip effect_clip(FXType t, float at) {
    Clip c;
    c.clip_type = ClipType::Effect;
    c.fx_type = t;
    c.start = at;
    c.end = at + 5.f;
    return c;
}

// The media under a drag is asked about every frame; the file only once.
float media_length(const std::string& path, bool audio) {
    static std::string last;
    static float len = 0.f;
    if (path != last) {
        last = path;
        AudioMeta m{};
        len = audio ? (audio_probe(path, m) ? m.duration_secs : 0.f) : video_probe_duration(path);
        if (len <= 0.f) len = 4.f;
    }
    return len;
}

std::optional<Incoming> incoming(AppState& s, const ImGuiPayload& p, float at) {
    auto str = [&] { return std::string((const char*)p.Data, p.DataSize > 0 ? strnlen((const char*)p.Data, (size_t)p.DataSize) : 0); };
    auto num = [&] { return *(const int*)p.Data; };
    auto name = [](const std::string& path) { return fs::path(path).filename().string(); };
    if (p.IsDataType("FX_PRESET")) {
        const int i = num(), n = (int)g_builtin_presets.size();
        const EffectPreset* preset = i < n ? &g_builtin_presets[(size_t)i] : i - n < (int)s.user_presets.size() ? &s.user_presets[(size_t)(i - n)] : nullptr;
        if (!preset) return {};
        Incoming o{{}, "Add filter: " + preset->name, true};
        o.clip.clip_type = ClipType::Effect;
        o.clip.start = at;
        o.clip.end = at + 2.f;
        preset_apply(o.clip, *preset);
        return o;
    }
    if (p.IsDataType("BG_PRESET")) {
        const std::string id = str();
        const BgPreset* bg = bg_preset_by_id(id.c_str());
        if (!bg) return {};
        Incoming o{{}, std::string("Add backdrop: ") + bg->label};
        Clip& c = o.clip;
        c.clip_type = ClipType::Background;
        c.text = id;
        c.start = at;
        c.end = at + 7.f;
        c.bg_speed = bg->default_speed;
        c.bg_intensity = 0.85f;
        memcpy(c.bg_c1, bg->dc1, sizeof c.bg_c1);
        memcpy(c.bg_c2, bg->dc2, sizeof c.bg_c2);
        memcpy(c.bg_c3, bg->dc3, sizeof c.bg_c3);
        return o;
    }
    if (p.IsDataType("TEXT_STYLE")) return Incoming{text_preset_clip(num(), at), std::string("Add text: ") + text_presets()[(size_t)num()].name};
    if (p.IsDataType("LYRIC_BRICK")) return Incoming{make_lyric_brick(s, at), "Add lyric line", true};
    if (p.IsDataType("FX_CREATIVE")) return Incoming{effect_clip((FXType)num(), at), std::string("Add effect: ") + fx_type_display((FXType)num()), true};
    if (p.IsDataType("FX_AUDIO")) {
        const FXType t = (FXType)num();
        Incoming o{effect_clip(t, at), std::string("Add audio effect: ") + fx_type_display(t), true};
        AudioFX& a = o.clip.audio_fx;
        a.autotune_on      = t == FXType::AudioAutotune;
        a.pitch_on         = t == FXType::AudioPitch;
        a.formant_on       = t == FXType::AudioFormant;
        a.delay_on         = t == FXType::AudioDelay;
        a.reverb_on        = t == FXType::AudioReverb;
        a.voice_convert_on = t == FXType::AudioVoiceConvert;
        return o;
    }
    const bool audio = p.IsDataType("MEDIA_AUD");
    if (audio || p.IsDataType("MEDIA_VID") || p.IsDataType("MEDIA_IMG")) {
        const std::string path = str();
        const bool still = !audio && is_image_path(path);
        Incoming o{{}, (audio ? "Add audio: " : still ? "Add image: " : "Add video: ") + name(path)};
        o.clip.clip_type = audio ? ClipType::Audio : ClipType::Video;
        o.clip.text = o.clip.source_id = path;
        o.clip.start = at;
        o.clip.end = at + (still ? 5.f : media_length(path, audio));
        return o;
    }
    return {};
}

// The first place at or after the clip's start where it does not cover another.
void make_room(const Track& t, Clip& c) {
    if (is_fx(c)) return;                                   // effects may lie over content
    const float len = c.end - c.start;
    for (bool again = true; again;) {
        again = false;
        for (const Clip& o : t.clips)
            if (clips_conflict(c, o)) { c.start = o.end; c.end = c.start + len; again = true; }
    }
}

void place(View& v, Incoming in, int row, int gap) {
    AppState& s = v.s;
    const bool fresh = row < 0;
    if (fresh) {
        row = in.needs_own_track || gap >= 0 ? -1 : find_empty_track(s);
        if (row < 0) {
            row = track_insert(s, gap >= 0 ? gap : v.tracks(), clip_type_name(in.clip.clip_type));
            if (in.clip.clip_type == ClipType::Lyrics) s.tracks[(size_t)row].kind = TrackKind::Lyrics;
        }
    }
    const Clip& c = in.clip;
    const std::string path = c.text;
    const bool media = c.clip_type == ClipType::Video || c.clip_type == ClipType::Audio;
    const float at = c.start, end = c.end;
    auto& clips = s.tracks[(size_t)row].clips;
    if (media) s_source_durations[path] = is_image_path(path) ? 0.f : end - at;
    clips.push_back(std::move(in.clip));
    select_only(s, row, (int)clips.size() - 1);
    sort_row(s, row);
    if (!fresh && fx_brick_is_audio_kind(s.tracks[(size_t)row].clips[(size_t)s.selected_clip]))
        select_only(s, row, couple_now(s, row, s.selected_clip, at));
    clip_flash(s, row, s.selected_clip, false);
    s.tl_zoom_to_fit_end = std::max(s.tl_zoom_to_fit_end, end);         // only ever zooms out
    if (media) {
        const bool audio = s.tracks[(size_t)row].clips[(size_t)s.selected_clip].clip_type == ClipType::Audio;
        if (audio) audio_source_ensure(path);
        else {
            proxy_start(path);
            if (int slot = slot_for_video(s, clip_slot_key(path, at), path); slot >= 0) video_open_still(slot, proxy_still_path(path));
            s.video_loaded = true;
        }
        recent_media_push(path, audio ? MediaKind::Audio : is_image_path(path) ? MediaKind::Image : MediaKind::Video);
    }
    history_push(s, in.what);
}

// Custom and body effects change the clip they are dropped on.
bool apply_to_clip(View& v, const ImGuiPayload& p, int row, float at) {
    AppState& s = v.s;
    const bool body = p.IsDataType("FX_BODY");
    if (!body && !p.IsDataType("FX_RUNTIME")) return false;
    const int ti = row < v.tracks() ? row : -1;
    int ci = -1;
    if (ti >= 0 && !s.tracks[(size_t)ti].locked)
        for (int i = 0; i < (int)s.tracks[(size_t)ti].clips.size() && ci < 0; ++i) {
            const Clip& c = s.tracks[(size_t)ti].clips[(size_t)i];
            if ((body ? c.clip_type == ClipType::Video : clip_is_videolike_type(c.clip_type)) && at >= c.start && at < c.end) ci = i;
        }
    if (ci < 0) {
        pill(v.dl, {v.mouse.x + 16.f, v.mouse.y - 8.f}, "Drop it on a video clip", kit::color::overlay, kit::color::text);
        return true;
    }
    if (Box b; clip_box(v, ti, ci, b)) {
        v.dl->AddRectFilled({b.x0, b.y0}, {b.x1, b.y1}, kit::fade(kit::color::accent, 0.25f), 5.f);
        v.dl->AddRect({b.x0, b.y0}, {b.x1, b.y1}, kit::color::accent, 5.f, 0, 2.f);
    }
    if (!p.IsDelivery()) return true;
    if (body) {
        const BodyFXType type = (BodyFXType)*(const int*)p.Data;
        const BodyFXInfo* info = body_fx_find_info(type);
        if (!info) return true;
        const Clip& host = s.tracks[(size_t)ti].clips[(size_t)ci];
        Clip c;
        c.clip_type = ClipType::BodyFX;
        c.start = host.start;
        c.end = host.end;
        c.source_id = host.source_id;
        c.body_fx_type = type;
        for (int i = 0; i < 4; ++i) c.body_fx_params[i] = i < info->n_params ? info->params[i].default_val : 0.5f;
        const bool mask = host.bg_remove_mask_dir.empty() || host.bg_remove_status != BgRemoveStatus::Ready;
        s.tracks[(size_t)ti].clips.push_back(std::move(c));
        if (mask) bg_remove_start(s, ti, ci);
        select_only(s, ti, (int)s.tracks[(size_t)ti].clips.size() - 1);
        history_push(s, std::string("Add body effect: ") + info->title);
    } else {
        const int i = *(const int*)p.Data;
        const auto& defs = runtime_fx_list();
        if (i < 0 || i >= (int)defs.size() || defs[(size_t)i].program == 0) return true;
        const RuntimeFXDef& def = defs[(size_t)i];
        Clip& c = s.tracks[(size_t)ti].clips[(size_t)ci];
        c.runtime_fx_id = def.id;
        c.runtime_fx_params.clear();
        for (auto& q : def.params) c.runtime_fx_params.push_back(q.default_val);
        c.runtime_fx_amount = 1.f;
        select_only(s, ti, ci);
        history_push(s, "Add custom effect: " + def.name);
    }
    return true;
}

}  // namespace

void library_drops(View& v) {
    static bool guided = false;
    if (guided) { snap_guide_set(nullptr); guided = false; }
    const ImGuiPayload* p = ImGui::GetDragDropPayload();
    if (!p || v.y1 <= v.y0) return;
    if (!ImGui::BeginDragDropTargetCustom({{v.x0, v.y0}, {v.x1, v.y1}}, ImGui::GetID("##library_drop"))) return;
    AppState& s = v.s;
    const int row = v.row_at(v.mouse.y);
    const float at = snap_to_frame(s, snap_time(v, std::max(0.f, v.t(v.mouse.x)), snap_points(v, WithPlayhead | WithMarkers | WithBeats)));
    guided = true;
    const ImGuiPayload* got = ImGui::AcceptDragDropPayload(p->DataType, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
    if (got && !apply_to_clip(v, *got, row, at)) {
        if (std::optional<Incoming> in = incoming(s, *got, at)) {
            const bool lyric = in->clip.clip_type == ClipType::Lyrics;
            const Track* t = row < v.tracks() ? &s.tracks[(size_t)row] : nullptr;
            int gap = -1;
            for (int i = 0; i <= v.tracks() && v.tracks() > 0; ++i) if (std::fabs(v.mouse.y - v.row_y(i)) < 5.f) gap = i;
            const char* no = nullptr;
            if (gap < 0 && t) {
                if (is_group_head(*t))                      no = "Drop it on a track of the group";
                else if (t->locked)                         no = "This track is locked";
                else if (is_lyrics_track(*t) != lyric)      no = lyric ? "Lyrics need their own track: drop below" : "Only lyrics go on this track";
            }
            const bool fresh = gap >= 0 || !t;
            if (no) pill(v.dl, {v.mouse.x + 16.f, v.mouse.y - 8.f}, no, kit::color::danger, kit::color::floor);
            else {
                if (!fresh) {
                    make_room(*t, in->clip);
                    ghost_draw(v, row, in->clip.start, in->clip.end, true);
                } else if (gap >= 0) {
                    const float y = v.row_y(gap);
                    v.dl->AddRectFilled({v.x0, y - 1.f}, {v.x1, y + 1.f}, kit::color::accent);
                    pill(v.dl, {v.mouse.x + 16.f, y - 9.f}, "New track", kit::color::accent, kit::color::on_accent);
                } else {
                    ghost_draw(v, v.tracks(), in->clip.start, in->clip.end, true);
                }
                if (got->IsDelivery()) place(v, std::move(*in), fresh ? -1 : row, gap);
            }
        }
    }
    ImGui::EndDragDropTarget();
}

}  // namespace tl
