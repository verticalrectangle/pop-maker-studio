#include <unordered_map>
#include "ipc_server.h"
#ifdef __APPLE__
#include "metal_render.h"   // metal_render_fx_debug for the fx_debug command
#endif
#include "audio.h"
#include "perf.h"
#include "recorder.h"
#include "video_recorder.h"
#include "face_track.h"
#include "face_cache.h"
#include "face_filters.h"
#include "arkit_face.h"     // g_face_overlay (face_overlay command)
#include "agent_harness.h"
#include "makeup/makeup.h"
#include "render.h"
#include "bg_presets.h"
#include "bg_remove.h"
#include "history.h"
#include "runtime_fx.h"
#include "engine_seams.h"
#include "project.h"
#include "audio_analysis.h"
#include "beat_detect.h"
#include "scene_detect.h"
#include "paths.h"
#include "vision_caption.h"
#include "video.h"
#include "proxy.h"
#include "skin_segment.h"
#include "transcribe.h"
#include "face_cache.h"
#include "script_clip.h"
#include "script_runtime.h"
#include "script_face.h"
#include "generated/fx_clip_set_dispatch.h"
#include "generated/fx_type_list.h"
#include "json.hpp"
#include <fstream>
#include <iterator>

static const char* k_gen_fx_names[] = {
#include "generated/fx_gen_names.h"
};

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <chrono>
#include <unordered_set>
#include <fstream>
#include <filesystem>
#include <limits>

using json = nlohmann::json;

// ── Static state ──────────────────────────────────────────────────────────────

static struct {
    std::atomic<bool> running{false};
    std::atomic<bool> done{false};
    std::atomic<float> progress{0.f};
    std::string stage;
    std::mutex mu;  // guards result/error/cache_path/source below
    AudioAnalysis result;
    bool ok = false;
    std::string error;
    std::string cache_path;
    std::string source;
} s_audio_analysis;
// Completed v2 analysis awaiting UI-thread publish into AppState.
static std::mutex s_aa_pub_mu;
static std::shared_ptr<const AudioAnalysis> s_aa_pub;

// Publish the cached analysis for (apath, opt) synchronously — returns true —
// or start the background run (progress via get_audio_analysis; the result is
// cached and handed to the UI thread through s_aa_pub).
static bool analysis_start(AppState& state, const std::string& apath, const AudioAnalysisOptions& opt) {
    const std::string cache = audio_analysis_cache_file(apath, opt);
    {
        AudioAnalysis cached;
        std::string lerr;
        if (audio_analysis_load_json(cache, cached, &lerr) &&
            cached.source == std::filesystem::absolute(apath).string()) {
            auto a = std::make_shared<AudioAnalysis>(std::move(cached));
            state.audio_analysis = a;
            state.beats.assign(a->beats.begin(), a->beats.end());
            state.beat_bpm = a->bpm;
            return true;
        }
    }
    s_audio_analysis.running.store(true);
    s_audio_analysis.done.store(false);
    s_audio_analysis.progress.store(0.f);
    {
        std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
        s_audio_analysis.stage.clear();
        s_audio_analysis.ok = false;
        s_audio_analysis.error.clear();
        s_audio_analysis.cache_path = cache;
        s_audio_analysis.source = apath;
    }
    std::thread([apath, opt, cache]() {
        AudioAnalysis a;
        std::string aerr;
        bool ok = audio_analysis_run(
            apath, opt, a,
            [](float p, const char* s) {
                s_audio_analysis.progress.store(p);
                std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
                s_audio_analysis.stage = s ? s : "";
            },
            &aerr);
        {
            std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
            if (ok) {
                audio_analysis_save_json(a, cache, nullptr);
                s_audio_analysis.result = std::move(a);
                s_audio_analysis.ok = true;
            } else {
                s_audio_analysis.error = aerr;
                s_audio_analysis.ok = false;
            }
        }
        // Hand to the UI thread for the AppState publish (never write AppState
        // from this worker); ipc_server_poll drains it.
        if (ok) {
            std::lock_guard<std::mutex> lk(s_aa_pub_mu);
            std::lock_guard<std::mutex> lk2(s_audio_analysis.mu);
            s_aa_pub = std::make_shared<const AudioAnalysis>(s_audio_analysis.result);
        }
        s_audio_analysis.done.store(true);
        s_audio_analysis.running.store(false);
    }).detach();
    return false;
}

static struct {
    std::atomic<bool> running{false};
    std::atomic<bool> done{false};
    std::string       sidecar_path;
    std::string       error;
    bool              is_batch = false;   // paths[] run → results aggregated in `batch`
    nlohmann::json    batch;              // [{path, frames|error, capped}]
    // Live progress for the canvas banner (a static singleton, never copied).
    std::atomic<int>  vid_idx{0}, vid_total{0};     // current / total videos (1-based)
    std::atomic<int>  frame_idx{0}, frame_total{0}; // captioned / total in this video
} s_scene_analysis;

// Live scene-analysis (describe_video) progress for the canvas banner. Returns
// true while a run is active and fills the counts (any may be null).
bool scene_analysis_progress(int* vid_idx, int* vid_total, int* frame_idx, int* frame_total) {
    if (!s_scene_analysis.running.load()) return false;
    if (vid_idx)     *vid_idx     = s_scene_analysis.vid_idx.load();
    if (vid_total)   *vid_total   = s_scene_analysis.vid_total.load();
    if (frame_idx)   *frame_idx   = s_scene_analysis.frame_idx.load();
    if (frame_total) *frame_total = s_scene_analysis.frame_total.load();
    return true;
}
// ── th/perf bench driver state (main-loop owned) ──────────────────────────────
// bench_scrub/bench_play stash their schedule here; bench_tick() (called from
// ipc_server_poll, i.e. once per UI frame) advances it.
static std::vector<float> s_bench_seeks;
static std::vector<double> s_bench_lat;    // seek-to-present latency samples (ms)
static std::vector<double> s_bench_frames; // UI frame-time samples (ms)
static int s_bench_kind = 0;       // 0 = scrub, 1 = play
static double s_bench_interval = 0.0; // scrub: seconds between seeks; play: duration
static double s_bench_next = 0.0;  // next scheduled seek (bench clock s)
static int s_bench_fd = -1;
static std::string s_bench_id;
static int s_bench_remaining = 0;  // seeks left to issue (scrub)
static double s_bench_last_frame_t = 0.0;
static double s_bench_last_present_t = 0.0;  // bench_now_s() of last present (guard input)
static double s_bench_t0_wall = 0.0;         // bench start for the no-present guard
double bench_now_s() {
    using clock = std::chrono::steady_clock;
    static const auto t0 = clock::now();
    return std::chrono::duration<double>(clock::now() - t0).count();
}
static double now_s() { return bench_now_s(); }
static void bench_tick(AppState& state);

static int  g_srv_fd   = -1;
static std::string g_sock_path;

struct Client {
    int  fd = -1;
    std::string rbuf;  // accumulates partial reads
};
static std::vector<Client> g_clients;

// Batch state: explicit batch wraps multiple edits into one undo step.
// Auto-batch: single mutations without an explicit batch get one automatically.
static bool        g_in_batch    = false;
static bool        g_auto_batched = false;   // true when batch was opened implicitly
static std::string g_batch_label;

std::string action_words(const std::string& method) {
    static const std::unordered_map<std::string, const char*> words = {
        {"fx", "effect"}, {"brick", "clip"}, {"multifx", "effect chain"}, {"prop", "setting"}, {"props", "settings"},
        {"kf", "keyframe"}, {"srt", "subtitles"}, {"bg", "background"}, {"lut", "color file"}, {"bpm", "tempo"},
        {"glsl", "effect code"}, {"dir", "folder"}, {"info", "details"}, {"perf", "speed"}};
    std::string out, word;
    auto flush = [&] {
        if (word.empty()) return;
        auto it = words.find(word);
        if (!out.empty()) out += ' ';
        out += it != words.end() ? it->second : word;
        word.clear();
    };
    for (char c : method) if (c == '_') flush(); else word += c;
    flush();
    if (!out.empty()) out[0] = (char)std::toupper((unsigned char)out[0]);
    return out;
}

// The same, as an entry of the undo history.
static std::string action_label(const std::string& method) {
    std::string w = action_words(method);
    if (!w.empty()) w[0] = (char)std::tolower((unsigned char)w[0]);
    return "Agent: " + w;
}
static AppState*   g_batch_state = nullptr;
// Pre-batch snapshot captured at begin_batch so abort_batch can roll the
// state back to exactly where the batch started (same fields history.cpp's
// capture/restore covers) without pushing a history entry.
static TimelineSnapshot g_batch_snapshot;
static bool             g_batch_has_snapshot = false;

static void batch_snapshot_capture(const AppState& state) {
    g_batch_snapshot                = TimelineSnapshot{};
    g_batch_snapshot.tracks         = state.tracks;
    g_batch_snapshot.selected_track = state.selected_track;
    g_batch_snapshot.selected_clip  = state.selected_clip;
    g_batch_snapshot.subtitle_mode  = state.subtitle_mode;
    g_batch_snapshot.subtitle_n     = state.subtitle_n;
    g_batch_snapshot.style          = state.style;
    g_batch_snapshot.font_weight    = state.font_weight;
    g_batch_snapshot.format         = state.format;
    g_batch_snapshot.lyrics_edits   = state.lyrics_edits;
    g_batch_has_snapshot            = true;
}

static void batch_snapshot_restore(AppState& state) {
    state.tracks         = g_batch_snapshot.tracks;
    state.selected_track = g_batch_snapshot.selected_track;
    state.selected_clip  = g_batch_snapshot.selected_clip;
    state.subtitle_mode  = g_batch_snapshot.subtitle_mode;
    state.subtitle_n     = g_batch_snapshot.subtitle_n;
    state.style          = g_batch_snapshot.style;
    state.font_weight    = g_batch_snapshot.font_weight;
    state.format         = g_batch_snapshot.format;
    state.lyrics_edits   = g_batch_snapshot.lyrics_edits;
}

// ── Async progress streaming ──────────────────────────────────────────────────
// Long-running ops mark the client fd "busy", stream {"type":"progress"} lines,
// then send the final {"id":…,"result":…} line and clear busy.
// process_client() skips busy fds so it doesn't interleave reads.

static std::mutex           g_busy_mtx;
static std::unordered_set<int> g_busy_fds;

static void fd_mark_busy(int fd) { std::lock_guard<std::mutex> lk(g_busy_mtx); g_busy_fds.insert(fd); }
static void fd_mark_free(int fd) { std::lock_guard<std::mutex> lk(g_busy_mtx); g_busy_fds.erase(fd); }
static bool fd_is_busy  (int fd) { std::lock_guard<std::mutex> lk(g_busy_mtx); return g_busy_fds.count(fd) > 0; }

// ── Agent activity indicator ──────────────────────────────────────────────────
// Tracks which AppState to clear when a non-batch IPC call finishes.
// Batch calls manage agent_active themselves via begin_batch/end_batch.
static std::atomic<AppState*> g_agent_ptr{nullptr};

static void agent_begin(AppState& state, const std::string& method) {
    if (g_in_batch) return;
    g_agent_ptr.store(&state);
    state.agent_active = true;
    state.agent_msg    = method;
}

static void agent_done() {
    if (g_in_batch) return;
    AppState* s = g_agent_ptr.exchange(nullptr);
    if (s) { s->agent_active = false; s->agent_msg.clear(); }
}

// ── Socket helpers ────────────────────────────────────────────────────────────

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

// Client sockets are non-blocking: write the whole reply, waiting for the
// peer to drain its buffer (a single write() used to truncate replies larger
// than the socket buffer — e.g. get_media_face — and the client then waited
// forever for the newline). Gives up after 10 s without progress.
static void send_json(int fd, const json& j) {
    std::string s = j.dump() + "\n";
    const char* p = s.data();
    size_t left = s.size();
    while (left > 0) {
        ssize_t n = send(fd, p, left, MSG_NOSIGNAL);
        if (n > 0) {
            p += n;
            left -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{fd, POLLOUT, 0};
            if (poll(&pfd, 1, 10000) > 0 && !(pfd.revents & (POLLERR | POLLHUP))) continue;
        }
        return;  // peer gone or stalled
    }
}

// id will be added by the caller at dispatch time
static void send_ok_id(int fd, const std::string& id, const json& result = json::object()) {
    json r; r["id"] = id; r["result"] = result;
    send_json(fd, r);
}

static void send_err_id(int fd, const std::string& id, const std::string& msg) {
    json r; r["id"] = id; r["error"] = msg;
    send_json(fd, r);
}

static void send_progress(int fd, const std::string& id, float progress, const std::string& message = "") {
    json j;
    j["id"]       = id;
    j["type"]     = "progress";
    j["progress"] = progress;
    if (!message.empty()) j["message"] = message;
    send_json(fd, j);
}

// MCP sends numeric values as JSON strings when the schema type is "{}".
// These helpers coerce either form to the target type.
static float jval_float(const json& v) {
    if (v.is_number()) return v.get<float>();
    if (v.is_string()) return std::stof(v.get<std::string>());
    return 0.f;
}
static int jval_int(const json& v) {
    if (v.is_number()) return v.get<int>();
    if (v.is_string()) return std::stoi(v.get<std::string>());
    return 0;
}
// snap_to_frame / snap_end_to_frame defined in ui/studio_shared.h
static bool jval_bool(const json& v) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number())  return v.get<int>() != 0;
    if (v.is_string()) { auto s = v.get<std::string>(); return s=="true"||s=="1"; }
    return false;
}

// ── AppState → JSON serialization ─────────────────────────────────────────────

static std::string clip_type_str(ClipType t) {
    switch (t) {
        case ClipType::Audio:      return "audio";
        case ClipType::Video:      return "video";
        case ClipType::Text:       return "text";
        case ClipType::Lyrics:     return "lyrics";
        case ClipType::Subtitle:   return "subtitle";
        case ClipType::Effect:     return "effect";
        case ClipType::Background: return "background";
        case ClipType::BodyFX:     return "body_fx";
        case ClipType::MultiFX:    return "multi_fx";
        case ClipType::AudioMultiFX: return "audio_multi_fx";
        case ClipType::Record:     return "record";
        case ClipType::VideoRecord: return "video_record";
        case ClipType::Bus:        return "bus";
        case ClipType::Shape:      return "shape";
        case ClipType::Script:     return "script";
        default: break;
    }
    return "unknown";
}

// Compact ASCII timeline so the agent can SEE the track-layering system (Z-order)
// + clip timing + overlaps WITHOUT a vision model. Track 0 is the top layer.
static std::string build_timeline_ascii(const AppState& state) {
    if (state.tracks.empty()) return "(no tracks yet)";
    float dur = state.duration;
    for (auto& t : state.tracks)
        for (auto& c : t.clips) if (c.end > dur) dur = c.end;
    if (dur <= 0.f) dur = 1.f;

    const int W = 48;
    std::string out =
        "Track 0 is the TOP layer and composites OVER the tracks below it. An "
        "FX/adjustment/background brick affects everything below it on the timeline. "
        "Managed tracks (lyrics/subtitles, generated FX) are rebuilt by the "
        "typography/FX system — change them via set_typography_preset, not by editing "
        "clips directly.\n";
    char head[64];
    snprintf(head, sizeof(head), "    (0s --> %.1fs, each cell ~%.2fs)\n",
             dur, dur / (float)W);
    out += head;

    std::string legend;
    int nt = (int)state.tracks.size();
    for (int ti = 0; ti < nt && ti < 24; ++ti) {
        const Track& t = state.tracks[ti];
        std::string bar((size_t)W, '.');
        for (int ci = 0; ci < (int)t.clips.size() && ci < 62; ++ci) {
            const Clip& c = t.clips[ci];
            int a = (int)(c.start / dur * W);
            int b = (int)(c.end   / dur * W);
            if (a < 0) a = 0; if (a > W - 1) a = W - 1;
            if (b <= a) b = a + 1; if (b > W) b = W;
            char ch = ci < 10 ? char('0' + ci)
                    : ci < 36 ? char('a' + ci - 10) : char('A' + ci - 36);
            for (int x = a; x < b; ++x) bar[(size_t)x] = ch;
            std::string lbl = !c.text.empty() ? c.text : c.source_id;
            size_t sl = lbl.find_last_of('/');
            if (sl != std::string::npos) lbl = lbl.substr(sl + 1);
            if (lbl.size() > 28) lbl = lbl.substr(0, 27) + "...";
            char le[224];
            snprintf(le, sizeof(le), "   %c = T%d.%d %-9s %.1f-%.1fs %s\n",
                     ch, ti, ci, clip_type_str(c.clip_type).c_str(),
                     c.start, c.end, lbl.c_str());
            legend += le;
        }
        const char* tag = (ti == 0) ? "  <- top"
                        : (ti == nt - 1) ? "  <- bottom" : "";
        std::string nm = t.name.size() > 9 ? t.name.substr(0, 9) : t.name;
        char line[128];
        snprintf(line, sizeof(line), "T%-2d %-9s |%s|%s%s\n",
                 ti, nm.c_str(), bar.c_str(), t.managed ? " managed" : "", tag);
        out += line;
    }
    if (!legend.empty()) out += "legend:\n" + legend;
    return out;
}

// Caption one video into a frames json (auto scene keyframes), reusing a fresh
// .pms_scene.json sidecar when present. Returns {frames:[...], capped} or {error}.
// Shared by single describe_video and the paths[] batch path.
static nlohmann::json caption_video_to_json(const std::string& path, bool force,
                                            const std::function<void(int,int)>& on_frame = {}) {
    namespace fs = std::filesystem;
    std::string sp = path + ".pms_scene.json";
    std::error_code ec;
    if (!force && fs::exists(sp, ec) &&
        fs::last_write_time(sp, ec) >= fs::last_write_time(path, ec)) {
        try {
            std::ifstream f(sp); nlohmann::json sc; f >> sc;
            nlohmann::json r;
            r["frames"] = sc.value("frames", nlohmann::json::array());
            r["capped"] = sc.value("capped", false);
            return r;
        } catch (...) {}
    }
    bool capped = false;
    std::vector<KeyFrame> frames = extract_keyframes(path, 60, &capped);
    if (frames.empty()) {
        nlohmann::json r; r["error"] = "keyframe extraction failed or no scene changes"; return r;
    }
    nlohmann::json sidecar;
    sidecar["source"] = path; sidecar["model"] = "moondream2"; sidecar["capped"] = capped;
    nlohmann::json frames_arr = nlohmann::json::array();
    for (size_t i = 0; i < frames.size(); ++i) {
        if (on_frame) on_frame((int)i, (int)frames.size());
        SceneResult res = caption_frame(frames[i].jpeg_path);
        nlohmann::json e;
        e["timestamp"]   = frames[i].timestamp;
        e["description"] = res.ok ? res.description : "";
        frames_arr.push_back(e);
    }
    sidecar["frames"] = frames_arr;
    { std::ofstream f(sp); f << sidecar.dump(2); }
    nlohmann::json r; r["frames"] = frames_arr; r["capped"] = capped; return r;
}

static AnimStyle parse_anim_style(const std::string& s) {
    if (s == "fade")       return AnimStyle::Fade;
    if (s == "glitch")     return AnimStyle::Glitch;
    if (s == "typewriter") return AnimStyle::Typewriter;
    if (s == "bounce")     return AnimStyle::Bounce;
    if (s == "scale")      return AnimStyle::Scale;
    if (s == "slide")      return AnimStyle::Slide;
    if (s == "stack")      return AnimStyle::Stack;
    if (s == "block")      return AnimStyle::Block;
    if (s == "wave")       return AnimStyle::WaveText;
    if (s == "jitter")     return AnimStyle::Jitter;
    if (s == "explode")    return AnimStyle::Explode;
    if (s == "gravity")    return AnimStyle::Gravity;
    if (s == "scratch")    return AnimStyle::ScratchFilm;
    if (s == "scratch-raw") return AnimStyle::ScratchRaw;
    return AnimStyle::None;
}

static FXType parse_fx_type(const std::string& s) {
    if (s == "grade")      return FXType::Grade;
    if (s == "blur")       return FXType::Blur;
    if (s == "vignette")   return FXType::Vignette;
    if (s == "glitch")     return FXType::Glitch;
    if (s == "zoom_punch") return FXType::ZoomPunch;
    if (s == "lut")        return FXType::LUT;
    if (s == "light_leak") return FXType::LightLeak;
    if (s == "vhs")        return FXType::VHS;
    if (s == "datamosh")   return FXType::Datamosh;
    if (s == "chroma_key") return FXType::ChromaKey;
    if (s == "chroma_melt") return FXType::ChromaMelt;
    if (s == "chroma_echo") return FXType::ChromaEcho;
    if (s == "chroma_frame") return FXType::ChromaFrame;
    if (s == "ken_burns")  return FXType::KenBurns;
    if (s == "audio_autotune") return FXType::AudioAutotune;
    if (s == "audio_pitch")    return FXType::AudioPitch;
    if (s == "audio_formant")  return FXType::AudioFormant;
    if (s == "audio_delay")    return FXType::AudioDelay;
    if (s == "audio_reverb")   return FXType::AudioReverb;
    for (int i = 0; i < k_gen_fx_count; ++i)
        if (s == k_gen_fx_names[i]) return k_gen_fx_types[i];
    return FXType::Grade;
}

// Set fx-specific params on an Effect clip from a string-keyed params object.
// fx_id is the snake_case type name (e.g. "mirror_tunnel") used to dispatch shader params.
static bool apply_effect_params(Clip& cl, const json& params,
                                const std::string& fx_id, std::string& err) {
    for (auto& [k, v] : params.items()) {
        if (!v.is_number()) { err = "param '" + k + "' must be a number"; return false; }
        float fv = v.get<float>();
        // Grade
        if      (k == "brightness")              { cl.fx_color_on = true; cl.fx_brightness  = fv; }
        else if (k == "contrast")                { cl.fx_color_on = true; cl.fx_contrast    = fv; }
        else if (k == "saturation")              { cl.fx_color_on = true; cl.fx_saturation  = fv; }
        else if (k == "hue")                     { cl.fx_color_on = true; cl.fx_hue         = fv; }
        // Blur
        else if (k == "blur")                    { cl.fx_blur_on  = true; cl.fx_blur        = fv; }
        // Vignette
        else if (k == "vignette")                { cl.fx_vignette_on = true; cl.fx_vignette = fv; }
        // Text override
        else if (k == "opacity_mul")             { cl.fx_text_on = true; cl.fx_opacity_mul  = fv; }
        else if (k == "scale_mul")               { cl.fx_text_on = true; cl.fx_scale_mul    = fv; }
        // Glitch
        else if (k == "glitch_chroma")           { cl.fx_glitch_chroma           = fv; }
        else if (k == "glitch_jitter")           { cl.fx_glitch_jitter           = fv; }
        else if (k == "glitch_corruption")       { cl.fx_glitch_corruption       = fv; }
        else if (k == "glitch_corruption_bleed") { cl.fx_glitch_corruption_bleed = fv; }
        // ZoomPunch
        else if (k == "zoom_strength")           { cl.fx_zoom_strength = fv; }
        else if (k == "zoom_decay")              { cl.fx_zoom_decay    = fv; }
        else if (k == "zoom_shake")              { cl.fx_zoom_shake    = fv; }
        // LightLeak
        else if (k == "leak_intensity")          { cl.fx_leak_intensity = fv; }
        else if (k == "leak_speed")              { cl.fx_leak_speed     = fv; }
        // VHS
        else if (k == "vhs_noise")               { cl.fx_vhs_noise    = fv; }
        else if (k == "vhs_bleed")               { cl.fx_vhs_bleed    = fv; }
        else if (k == "vhs_tracking")            { cl.fx_vhs_tracking = fv; }
        // Datamosh
        else if (k == "datamosh_intensity")      { cl.fx_datamosh_intensity = fv; }
        else if (k == "datamosh_spread")         { cl.fx_datamosh_spread    = fv; }
        // ChromaKey
        else if (k == "chroma_key_r")            { cl.fx_chroma_key_r         = fv; }
        else if (k == "chroma_key_g")            { cl.fx_chroma_key_g         = fv; }
        else if (k == "chroma_key_b")            { cl.fx_chroma_key_b         = fv; }
        else if (k == "chroma_key_threshold")    { cl.fx_chroma_key_threshold = fv; }
        else if (k == "chroma_key_softness")     { cl.fx_chroma_key_softness  = fv; }
        // ChromaMelt
        else if (k == "chroma_melt_r")           { cl.fx_chroma_melt_r         = fv; }
        else if (k == "chroma_melt_g")           { cl.fx_chroma_melt_g         = fv; }
        else if (k == "chroma_melt_b")           { cl.fx_chroma_melt_b         = fv; }
        else if (k == "chroma_melt_threshold")   { cl.fx_chroma_melt_threshold = fv; }
        else if (k == "chroma_melt_persist")     { cl.fx_chroma_melt_persist   = fv; }
        // ChromaEcho
        else if (k == "chroma_echo_r")           { cl.fx_chroma_echo_r         = fv; }
        else if (k == "chroma_echo_g")           { cl.fx_chroma_echo_g         = fv; }
        else if (k == "chroma_echo_b")           { cl.fx_chroma_echo_b         = fv; }
        else if (k == "chroma_echo_threshold")   { cl.fx_chroma_echo_threshold = fv; }
        else if (k == "chroma_echo_persist")     { cl.fx_chroma_echo_persist   = fv; }
        // ChromaFrame
        else if (k == "chroma_frame_r")          { cl.fx_chroma_frame_r         = fv; }
        else if (k == "chroma_frame_g")          { cl.fx_chroma_frame_g         = fv; }
        else if (k == "chroma_frame_b")          { cl.fx_chroma_frame_b         = fv; }
        else if (k == "chroma_frame_threshold")  { cl.fx_chroma_frame_threshold = fv; }
        else if (k == "chroma_frame_taps")       { cl.fx_chroma_frame_taps      = fv; }
        else if (k == "chroma_frame_spacing")    { cl.fx_chroma_frame_spacing   = fv; }
        else if (k == "chroma_frame_falloff")    { cl.fx_chroma_frame_falloff   = fv; }
        // All generated shader FX params — dispatched by fx_id + param name
        else if (!fx_clip_set_param(cl, fx_id, k, fv)) {
            err = "unknown param '" + k + "' for fx_type '" + fx_id + "'";
            return false;
        }
    }
    return true;
}

static std::string anim_style_str(AnimStyle s) {
    switch (s) {
        case AnimStyle::None:        return "none";
        case AnimStyle::Fade:        return "fade";
        case AnimStyle::Glitch:      return "glitch";
        case AnimStyle::Typewriter:  return "typewriter";
        case AnimStyle::Bounce:      return "bounce";
        case AnimStyle::Scale:       return "scale";
        case AnimStyle::Slide:       return "slide";
        case AnimStyle::Stack:       return "stack";
        case AnimStyle::Block:       return "block";
        case AnimStyle::WaveText:    return "wave";
        case AnimStyle::Jitter:      return "jitter";
        case AnimStyle::Explode:     return "explode";
        case AnimStyle::Gravity:     return "gravity";
        case AnimStyle::ScratchFilm: return "scratch";
        case AnimStyle::ScratchRaw:  return "scratch-raw";
        default:                     return "unknown";
    }
}

static const char* interp_str(InterpType it) {
    switch (it) {
        case InterpType::Linear:  return "linear";
        case InterpType::EaseIn:  return "ease_in";
        case InterpType::EaseOut: return "ease_out";
        case InterpType::Hold:    return "hold";
        default:                  return "ease_both";
    }
}

static InterpType interp_from_str(const std::string& s) {
    if (s == "linear")   return InterpType::Linear;
    if (s == "ease_in")  return InterpType::EaseIn;
    if (s == "ease_out") return InterpType::EaseOut;
    if (s == "hold")     return InterpType::Hold;
    return InterpType::EaseBoth;
}

// Inverse of parse_fx_type: FXType → the snake_case id string the handlers
// (add_effect_brick, set_clip_fx, add_multifx_brick) accept.
static std::string fx_type_str(FXType t) {
    switch (t) {
        case FXType::Grade:        return "grade";
        case FXType::Blur:         return "blur";
        case FXType::Vignette:     return "vignette";
        case FXType::Glitch:       return "glitch";
        case FXType::ZoomPunch:    return "zoom_punch";
        case FXType::LUT:          return "lut";
        case FXType::LightLeak:    return "light_leak";
        case FXType::VHS:          return "vhs";
        case FXType::Datamosh:     return "datamosh";
        case FXType::ChromaKey:    return "chroma_key";
        case FXType::ChromaMelt:   return "chroma_melt";
        case FXType::ChromaEcho:   return "chroma_echo";
        case FXType::ChromaFrame:  return "chroma_frame";
        case FXType::KenBurns:     return "ken_burns";
        case FXType::AudioAutotune:     return "audio_autotune";
        case FXType::AudioPitch:        return "audio_pitch";
        case FXType::AudioFormant:      return "audio_formant";
        case FXType::AudioDelay:        return "audio_delay";
        case FXType::AudioReverb:       return "audio_reverb";
        case FXType::AudioVoiceConvert: return "audio_voice_convert";
        default: break;
    }
    for (int i = 0; i < k_gen_fx_count; ++i)
        if (k_gen_fx_types[i] == t) return k_gen_fx_names[i];
    return "unknown";
}

static const char* format_str(OutputFormat f) {
    switch (f) {
        case OutputFormat::Horizontal: return "horizontal";
        case OutputFormat::Square:     return "square";
        default:                       return "vertical";
    }
}

// Inverse of apply_effect_params: emit the current param values of an Effect
// clip as {name: value}, using exactly the names apply_effect_params /
// set_clip_fx accept — so a client can round-trip fx bricks losslessly.
static json effect_params_to_json(const Clip& c, const std::string& fx_id) {
    json p = json::object();
    switch (c.fx_type) {
        case FXType::Grade:
            p["brightness"] = c.fx_brightness;
            p["contrast"]   = c.fx_contrast;
            p["saturation"] = c.fx_saturation;
            p["hue"]        = c.fx_hue;
            break;
        case FXType::Blur:     p["blur"]     = c.fx_blur;     break;
        case FXType::Vignette: p["vignette"] = c.fx_vignette; break;
        case FXType::Glitch:
            p["glitch_chroma"]           = c.fx_glitch_chroma;
            p["glitch_jitter"]           = c.fx_glitch_jitter;
            p["glitch_corruption"]       = c.fx_glitch_corruption;
            p["glitch_corruption_bleed"] = c.fx_glitch_corruption_bleed;
            break;
        case FXType::ZoomPunch:
            p["zoom_strength"] = c.fx_zoom_strength;
            p["zoom_decay"]    = c.fx_zoom_decay;
            p["zoom_shake"]    = c.fx_zoom_shake;
            break;
        case FXType::LUT: break;   // LUT file path rides in the clip, not params
        case FXType::LightLeak:
            p["leak_intensity"] = c.fx_leak_intensity;
            p["leak_speed"]     = c.fx_leak_speed;
            break;
        case FXType::VHS:
            p["vhs_noise"]    = c.fx_vhs_noise;
            p["vhs_bleed"]    = c.fx_vhs_bleed;
            p["vhs_tracking"] = c.fx_vhs_tracking;
            break;
        case FXType::Datamosh:
            p["datamosh_intensity"] = c.fx_datamosh_intensity;
            p["datamosh_spread"]    = c.fx_datamosh_spread;
            break;
        case FXType::ChromaKey:
            p["chroma_key_r"]         = c.fx_chroma_key_r;
            p["chroma_key_g"]         = c.fx_chroma_key_g;
            p["chroma_key_b"]         = c.fx_chroma_key_b;
            p["chroma_key_threshold"] = c.fx_chroma_key_threshold;
            p["chroma_key_softness"]  = c.fx_chroma_key_softness;
            break;
        case FXType::ChromaMelt:
            p["chroma_melt_r"]         = c.fx_chroma_melt_r;
            p["chroma_melt_g"]         = c.fx_chroma_melt_g;
            p["chroma_melt_b"]         = c.fx_chroma_melt_b;
            p["chroma_melt_threshold"] = c.fx_chroma_melt_threshold;
            p["chroma_melt_persist"]   = c.fx_chroma_melt_persist;
            break;
        case FXType::ChromaEcho:
            p["chroma_echo_r"]         = c.fx_chroma_echo_r;
            p["chroma_echo_g"]         = c.fx_chroma_echo_g;
            p["chroma_echo_b"]         = c.fx_chroma_echo_b;
            p["chroma_echo_threshold"] = c.fx_chroma_echo_threshold;
            p["chroma_echo_persist"]   = c.fx_chroma_echo_persist;
            break;
        case FXType::ChromaFrame:
            p["chroma_frame_r"]         = c.fx_chroma_frame_r;
            p["chroma_frame_g"]         = c.fx_chroma_frame_g;
            p["chroma_frame_b"]         = c.fx_chroma_frame_b;
            p["chroma_frame_threshold"] = c.fx_chroma_frame_threshold;
            p["chroma_frame_taps"]      = c.fx_chroma_frame_taps;
            p["chroma_frame_spacing"]   = c.fx_chroma_frame_spacing;
            p["chroma_frame_falloff"]   = c.fx_chroma_frame_falloff;
            break;
        // Audio FX bricks: the creation-param names add_effect_brick accepts.
        case FXType::AudioAutotune:
            p["key"]      = c.audio_fx.autotune_key;
            p["scale"]    = c.audio_fx.autotune_scale;
            p["speed_ms"] = c.audio_fx.autotune_speed;
            p["dry_wet"]  = c.audio_fx.mix;
            break;
        case FXType::AudioPitch:
            p["semitones"] = c.audio_fx.pitch_semitones;
            p["dry_wet"]   = c.audio_fx.mix;
            break;
        case FXType::AudioFormant:
            p["shift"]   = c.audio_fx.formant_shift;
            p["dry_wet"] = c.audio_fx.mix;
            break;
        case FXType::AudioDelay:
            p["time"]     = c.audio_fx.delay_time;
            p["feedback"] = c.audio_fx.delay_feedback;
            p["mix"]      = c.audio_fx.delay_mix;
            p["dry_wet"]  = c.audio_fx.mix;
            break;
        case FXType::AudioReverb:
            p["room"]    = c.audio_fx.reverb_room;
            p["damp"]    = c.audio_fx.reverb_damp;
            p["mix"]     = c.audio_fx.reverb_mix;
            p["dry_wet"] = c.audio_fx.mix;
            break;
        default: {
            // Generated shader FX: registry fields are named fx_<id>_<param>.
            // Verify each suffix against fx_clip_set_param on a scratch clip so
            // an id that happens to prefix another id's fields can't leak params.
            static Clip probe;
            const std::string prefix = "fx_" + fx_id + "_";
            for (int i = 0; i < kClipKfFieldCount; ++i) {
                const char* n = kClipKfFields[i].name;
                if (strncmp(n, prefix.c_str(), prefix.size()) != 0) continue;
                std::string pname = n + prefix.size();
                if (!fx_clip_set_param(probe, fx_id, pname, 0.f)) continue;
                p[pname] = c.*(kClipKfFields[i].f);
            }
            break;
        }
    }
    return p;
}

static json clip_to_json_slim(int idx, const Clip& c) {
    json j;
    j["index"]    = idx;
    j["type"]     = clip_type_str(c.clip_type);
    j["start"]    = c.start;
    j["end"]      = c.end;
    j["duration"] = c.end - c.start;
    j["in_point"] = c.in_point;
    if (!c.source_id.empty()) j["source"] = c.source_id;
    if (!c.text.empty())      j["text"]   = c.text;
    if ((c.clip_type == ClipType::Video || c.clip_type == ClipType::Record ||
         c.clip_type == ClipType::VideoRecord) && !c.text.empty()) {
        std::string perr = proxy_failure(c.text);
        if (!perr.empty()) j["proxy_error"] = perr;
    }
    if (c.clip_type == ClipType::Record ||
        c.clip_type == ClipType::VideoRecord) {
        j["takes"]         = c.rec_takes;
        j["selected_take"] = c.rec_take_sel;
        if (c.clip_type == ClipType::VideoRecord) j["photo_mode"] = c.rec_photo;
    }
    // Only when set, so a plain clip stays short.
    if (c.transition_type != TransitionType::None) {
        static constexpr const char* names[] = {"none", "dissolve", "fade_black", "dip_white", "shake"};
        j["transition"] = {{"type", names[(int)c.transition_type]}, {"before", c.transition_pre}, {"after", c.transition_post}};
    }
    if (c.group_id)   j["group"] = c.group_id;
    if (c.muted)      j["muted"] = true;
    if (c.fx_coupled) j["attached"] = true;
    for (auto& e : c.fx_chain) j["effects"].push_back({{"start", e.rel_start}, {"end", e.rel_end}});
    for (auto& [prop, track] : c.ktracks)
        for (auto& k : track.keys) j["keys"][prop].push_back({k.time, k.value});
    if (c.clip_type == ClipType::Script) {
        j["path"] = c.script_path;
        if (!c.script_params.empty()) j["params"] = c.script_params;
    }
    if (c.clip_type == ClipType::Effect && fx_type_is_audio_fx(c.fx_type)) {
        json a;
        a["autotune_on"] = c.audio_fx.autotune_on;
        a["pitch_on"]    = c.audio_fx.pitch_on;
        a["pitch_semitones"] = c.audio_fx.pitch_semitones;
        a["formant_on"]  = c.audio_fx.formant_on;
        a["delay_on"]    = c.audio_fx.delay_on;
        a["reverb_on"]   = c.audio_fx.reverb_on;
        j["audio_fx"]    = a;
    }
    return j;
}

static json clip_to_json(int idx, const Clip& c) {
    json j;
    j["index"]       = idx;
    j["type"]        = clip_type_str(c.clip_type);
    j["start"]       = c.start;
    j["end"]         = c.end;
    j["text"]        = c.text;
    j["in_point"]    = c.in_point;
    j["duration"]    = c.end - c.start;
    j["volume"]      = c.volume;
    j["speed"]       = c.speed;
    j["opacity"]     = c.opacity;
    j["muted"]       = c.muted;
    // Canvas transform + crop + flips (base values; keyframes project separately
    // under "keyframes"). The iOS canvas surface round-trips these via
    // set_clip_prop(s), so the verbose projection must carry them.
    j["pos_x"]       = c.pos_x;
    j["pos_y"]       = c.pos_y;
    j["scale_x"]     = c.scale_x;
    j["scale_y"]     = c.scale_y;
    j["rotation"]    = c.rotation;
    j["crop_l"]      = c.crop_l;
    j["crop_t"]      = c.crop_t;
    j["crop_r"]      = c.crop_r;
    j["crop_b"]      = c.crop_b;
    j["flip_h"]      = c.flip_h;
    j["flip_v"]      = c.flip_v;
    // Preview proxy state for video sources: "proxy_error" is non-empty when
    // the preview could not be built (corrupt/unreadable source) and stays so
    // until the source file is replaced.
    if ((c.clip_type == ClipType::Video || c.clip_type == ClipType::Record ||
         c.clip_type == ClipType::VideoRecord) && !c.text.empty()) {
        std::string perr = proxy_failure(c.text);
        if (!perr.empty()) j["proxy_error"] = perr;
    }
    j["clip_style"]  = anim_style_str(c.clip_style);
    j["font_size"]   = c.font_size;
    j["karaoke"]     = c.karaoke;
    j["sub_pos"]     = c.sub_pos;
    j["sub_pos_x"]   = c.sub_pos_x;
    j["sub_pos_y"]   = c.sub_pos_y;
    j["sub_anchor_h"]= c.sub_anchor_h;
    j["sub_wrap_w"]  = c.sub_wrap_w;
    j["sub_color"]   = {c.sub_color[0], c.sub_color[1], c.sub_color[2], c.sub_color[3]};
    j["karaoke_highlight_color"] = {c.karaoke_highlight_color[0], c.karaoke_highlight_color[1],
                                    c.karaoke_highlight_color[2], c.karaoke_highlight_color[3]};
    // TextStyle
    json ts;
    ts["shadow_enabled"] = c.ts.shadow_enabled;
    ts["shadow_ox"]      = c.ts.shadow_ox;
    ts["shadow_oy"]      = c.ts.shadow_oy;
    ts["shadow_col"]     = {c.ts.shadow_col[0], c.ts.shadow_col[1], c.ts.shadow_col[2], c.ts.shadow_col[3]};
    ts["stroke_enabled"] = c.ts.stroke_enabled;
    ts["stroke_w"]       = c.ts.stroke_w;
    ts["stroke_col"]     = {c.ts.stroke_col[0], c.ts.stroke_col[1], c.ts.stroke_col[2], c.ts.stroke_col[3]};
    ts["glow_enabled"]   = c.ts.glow_enabled;
    ts["glow_r"]         = c.ts.glow_r;
    ts["glow_col"]       = {c.ts.glow_col[0], c.ts.glow_col[1], c.ts.glow_col[2], c.ts.glow_col[3]};
    ts["bg_enabled"]     = c.ts.bg_enabled;
    ts["bg_col"]         = {c.ts.bg_col[0], c.ts.bg_col[1], c.ts.bg_col[2], c.ts.bg_col[3]};
    ts["bg_pad_x"]       = c.ts.bg_pad_x;
    ts["bg_pad_y"]       = c.ts.bg_pad_y;
    ts["bg_corner"]      = c.ts.bg_corner;
    j["text_style"]      = ts;

    // Callout overlay fields
    j["callout_style"] = c.callout_style;
    j["callout_arrow"] = c.callout_arrow;
    j["arrow_tx"]      = c.arrow_tx;
    j["arrow_ty"]      = c.arrow_ty;

    if (!c.source_id.empty())
        j["source"] = c.source_id;

    if (!c.runtime_fx_id.empty()) {
        j["runtime_fx_id"]     = c.runtime_fx_id;
        j["runtime_fx_amount"] = c.runtime_fx_amount;
    }
    if (c.clip_type == ClipType::BodyFX) {
        const BodyFXInfo* info = body_fx_find_info(c.body_fx_type);
        j["body_fx_type"]          = info ? info->name : "None";
        j["body_fx_amount"]        = c.body_fx_amount;
        j["body_fx_params"]        = {c.body_fx_params[0], c.body_fx_params[1],
                                      c.body_fx_params[2], c.body_fx_params[3]};
    }
    if (c.clip_type == ClipType::Shape) {
        json path;
        path["closed"] = c.shape_path.closed;
        json pts = json::array();
        for (auto& p : c.shape_path.pts)
            pts.push_back({{"x", p.x}, {"y", p.y}, {"w", p.width}});
        path["points"] = pts;
        j["shape_path"] = path;
        const ShapeStyle& s = c.shape_style;
        json style;
        style["fill_col"]    = {s.fill_col[0], s.fill_col[1], s.fill_col[2], s.fill_col[3]};
        style["fill_on"]     = s.fill_on;
        style["stroke_col"]  = {s.stroke_col[0], s.stroke_col[1], s.stroke_col[2], s.stroke_col[3]};
        style["stroke_on"]   = s.stroke_on;
        style["stroke_width"]= s.stroke_width;
        style["grad_mode"]   = s.grad_mode;
        style["grad_col2"]   = {s.grad_col2[0], s.grad_col2[1], s.grad_col2[2], s.grad_col2[3]};
        style["grad_angle"]  = s.grad_angle;
        style["glow_col"]    = {s.glow_col[0], s.glow_col[1], s.glow_col[2], s.glow_col[3]};
        style["glow_on"]     = s.glow_on;
        style["glow_radius"] = s.glow_radius;
        style["glow_intensity"] = s.glow_intensity;
        j["shape_style"]     = style;
        j["shape_stroke_length"]    = c.shape_stroke_length;
        j["shape_stroke_width_mul"] = c.shape_stroke_width_mul;
        j["shape_mirror_fold"]      = c.shape_mirror_fold;
        j["shape_mirror_reflect"]   = c.shape_mirror_reflect;
        if (!c.shape_color_tracks.empty()) {
            json cts = json::object();
            for (auto& [prop, ct] : c.shape_color_tracks) {
                if (ct.empty()) continue;
                json arr = json::array();
                for (auto& k : ct.keys)
                    arr.push_back({{"t", k.time},
                                   {"v", {k.v[0], k.v[1], k.v[2], k.v[3]}},
                                   {"interp", interp_str(k.interp)}});
                cts[prop] = std::move(arr);
            }
            if (!cts.empty()) j["shape_color_keyframes"] = std::move(cts);
        }
        if (!c.shape_path_keys.empty()) {
            json keys = json::array();
            for (auto& k : c.shape_path_keys.keys) {
                json kp;
                kp["t"] = k.time;
                json kpts = json::array();
                for (auto& p : k.path.pts)
                    kpts.push_back({{"x", p.x}, {"y", p.y}, {"w", p.width}});
                kp["points"] = kpts;
                kp["closed"] = k.path.closed;
                kp["interp"] = interp_str(k.interp);
                keys.push_back(kp);
            }
            j["shape_path_keys"] = keys;
        }
    }
    if (c.grade_brightness != 0.f || c.grade_contrast != 1.f ||
        c.grade_saturation != 1.f || c.grade_hue      != 0.f) {
        j["grade_brightness"] = c.grade_brightness;
        j["grade_contrast"]   = c.grade_contrast;
        j["grade_saturation"] = c.grade_saturation;
        j["grade_hue"]        = c.grade_hue;
    }
    if (!c.ktracks.empty()) {
        json kfs = json::object();
        for (auto& [prop, pt] : c.ktracks) {
            if (pt.empty()) continue;
            json arr = json::array();
            for (auto& k : pt.keys)
                arr.push_back({{"t", k.time}, {"v", k.value},
                               {"interp", interp_str(k.interp)}});
            kfs[prop] = std::move(arr);
        }
        if (!kfs.empty()) j["keyframes"] = std::move(kfs);
    }
    if (c.clip_type == ClipType::Record ||
        c.clip_type == ClipType::VideoRecord) {
        j["takes"]         = c.rec_takes;
        j["selected_take"] = c.rec_take_sel;
        if (c.clip_type == ClipType::VideoRecord) j["photo_mode"] = c.rec_photo;
    }
    // FX projection — WHICH effect an Effect brick holds + its params, so a
    // client (iOS projection) can hydrate/rebuild the brick losslessly.
    if (c.clip_type == ClipType::Effect) {
        std::string fid = fx_type_str(c.fx_type);
        j["fx_type"]   = fid;
        j["fx_params"] = effect_params_to_json(c, fid);
        if (fx_type_is_audio_fx(c.fx_type)) {
            json a;
            a["autotune_on"]     = c.audio_fx.autotune_on;
            a["pitch_on"]        = c.audio_fx.pitch_on;
            a["pitch_semitones"] = c.audio_fx.pitch_semitones;
            a["formant_on"]      = c.audio_fx.formant_on;
            a["delay_on"]        = c.audio_fx.delay_on;
            a["reverb_on"]       = c.audio_fx.reverb_on;
            j["audio_fx"]        = a;
        }
    }
    if (c.clip_type == ClipType::MultiFX || c.clip_type == ClipType::AudioMultiFX) {
        json chain = json::array();
        for (const Clip& se : c.fx_chain) {
            json e;
            e["rel_start"] = se.rel_start;
            e["rel_end"]   = se.rel_end;
            if (se.clip_type == ClipType::BodyFX) {
                const BodyFXInfo* info = body_fx_find_info(se.body_fx_type);
                e["fx_type"]        = "body_fx";
                e["body_fx_type"]   = info ? info->name : "None";
                e["body_fx_amount"] = se.body_fx_amount;
                e["body_fx_params"] = {se.body_fx_params[0], se.body_fx_params[1],
                                       se.body_fx_params[2], se.body_fx_params[3]};
            } else {
                std::string fid = fx_type_str(se.fx_type);
                e["fx_type"]   = fid;
                e["fx_params"] = effect_params_to_json(se, fid);
            }
            chain.push_back(e);
        }
        j["fx_chain"] = chain;
    }
    if (c.clip_type == ClipType::Script) {
        j["path"] = c.script_path;
        j["params"] = c.script_params;
    }
    if (c.fx_coupled) j["coupled"] = true;
    return j;
}
static json state_to_json_slim(const AppState& state) {
    json j;
    j["duration"]         = state.duration;
    j["fps"]              = state.fps;
    j["bpm"]              = state.beat_bpm;
    j["audio_path"]       = state.audio_path;
    j["project_path"]     = state.project_path;
    j["transcript_ready"] = !state.words_json_path.empty() &&
                            (bool)std::ifstream(state.words_json_path);
    j["playhead"]         = state.playhead;
    j["format"]           = format_str(state.format);
    json tracks_arr = json::array();
    for (int ti = 0; ti < (int)state.tracks.size(); ++ti) {
        const Track& t = state.tracks[ti];
        json tj;
        tj["index"]      = ti;
        tj["name"]       = t.name;
        tj["muted"]      = t.muted;
        tj["locked"]     = t.locked;
        tj["clip_count"] = (int)t.clips.size();
        tracks_arr.push_back(tj);
    }
    j["tracks"] = tracks_arr;
    json markers_arr = json::array();
    for (int mi = 0; mi < (int)state.markers.size(); ++mi) {
        const auto& m = state.markers[mi];
        char hex[12];
        snprintf(hex, sizeof(hex), "#%06X", m.color & 0x00FFFFFFu);
        json mj;
        mj["index"] = mi; mj["time"] = m.time;
        mj["label"] = m.label; mj["color"] = hex;
        markers_arr.push_back(mj);
    }
    j["markers"] = markers_arr;
    // Project bin — paths available to the project (not necessarily on the
    // timeline). New media goes here on multi-file drops or via add_to_bin.
    // Use add_clip with text=<path> to actually place a bin item.
    json bin_arr = json::array();
    for (auto& p : state.bin) bin_arr.push_back(p);
    j["bin"] = bin_arr;
    return j;
}

static json state_to_json(const AppState& state) {
    json j;
    j["duration"]        = state.duration;
    j["fps"]             = state.fps;
    j["bpm"]             = state.beat_bpm;
    j["audio_path"]      = state.audio_path;
    j["project_path"]    = state.project_path;
    j["transcript_ready"] = !state.words_json_path.empty() &&
                            (bool)std::ifstream(state.words_json_path);
    j["playhead"]        = state.playhead;
    j["format"]          = format_str(state.format);

    // Beats (truncated to 3 decimal places)
    json beats_arr = json::array();
    for (float b : state.beats) {
        float rounded = (float)((int)(b * 1000 + 0.5f)) / 1000.f;
        beats_arr.push_back(rounded);
    }
    j["beats"] = beats_arr;

    json tracks_arr = json::array();
    for (int ti = 0; ti < (int)state.tracks.size(); ++ti) {
        const Track& t = state.tracks[ti];
        json tj;
        tj["index"]  = ti;
        tj["name"]   = t.name;
        tj["muted"]  = t.muted;
        tj["locked"] = t.locked;
        json clips_arr = json::array();
        for (int ci = 0; ci < (int)t.clips.size(); ++ci)
            clips_arr.push_back(clip_to_json(ci, t.clips[ci]));
        tj["clips"] = clips_arr;
        tracks_arr.push_back(tj);
    }
    j["tracks"] = tracks_arr;

    // Chapter markers
    json markers_arr = json::array();
    for (int mi = 0; mi < (int)state.markers.size(); ++mi) {
        const auto& m = state.markers[mi];
        char hex[12];
        snprintf(hex, sizeof(hex), "#%06X", m.color & 0x00FFFFFFu);
        json mj;
        mj["index"] = mi;
        mj["time"]  = m.time;
        mj["label"] = m.label;
        mj["color"] = hex;
        markers_arr.push_back(mj);
    }
    j["markers"] = markers_arr;

    // Project bin
    json bin_arr = json::array();
    for (auto& p : state.bin) bin_arr.push_back(p);
    j["bin"] = bin_arr;

    return j;
}

// Read-only project summary: parse the .pms at `path` into a TEMPORARY
// AppState (project_load only parses — no audio/video/render teardown, unlike
// open_project_path) and report card-level metadata. Shared by
// get_project_summary and list_recent_projects.
static json project_summary_json(const std::string& path, std::string& err) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) { err = "cannot stat " + path; return {}; }
    AppState tmp;
    if (!project_load(tmp, path)) { err = "project_load failed for " + path; return {}; }
    float dur = tmp.duration;
    int clip_count = 0, fx_count = 0;
    const Clip* cover = nullptr;   // earliest video clip, for a list thumbnail
    for (const auto& t : tmp.tracks) {
        for (const auto& c : t.clips) {
            if (c.clip_type == ClipType::Video && (!cover || c.start < cover->start)) cover = &c;
            if (c.end > dur) dur = c.end;
            if (c.clip_type == ClipType::Effect  || c.clip_type == ClipType::MultiFX ||
                c.clip_type == ClipType::AudioMultiFX || c.clip_type == ClipType::BodyFX)
                ++fx_count;
            else
                ++clip_count;
        }
    }
    json r;
    r["path"]          = path;
    r["name"]          = std::filesystem::path(path).stem().string();
    r["duration"]      = dur;
    r["fps"]           = tmp.fps;
    r["format"]        = format_str(tmp.format);
    r["clip_count"]    = clip_count;
    r["fx_count"]      = fx_count;
    r["modified_unix"] = (int64_t)st.st_mtime;
    if (cover) r["cover"] = {{"path", cover->text}, {"time", cover->in_point}};
    return r;
}

// ── ClipType parsing ──────────────────────────────────────────────────────────

static ClipType parse_clip_type(const std::string& s) {
    if (s == "audio")      return ClipType::Audio;
    if (s == "video")      return ClipType::Video;
    if (s == "text")       return ClipType::Text;
    if (s == "lyrics")     return ClipType::Lyrics;
    if (s == "subtitle")   return ClipType::Subtitle;
    if (s == "effect")     return ClipType::Effect;
    if (s == "background") return ClipType::Background;
    if (s == "body_fx")   return ClipType::BodyFX;
    if (s == "record")    return ClipType::Record;
    if (s == "bus")       return ClipType::Bus;
    if (s == "shape")     return ClipType::Shape;
    if (s == "script")    return ClipType::Script;
    return ClipType::Text;
}

// Background clips render nothing unless text is a valid preset id, so reject
// bad ids at creation instead of acking an invisible clip. On success, copy
// the preset's default speed/colors — same as the UI creation paths.
static bool apply_bg_preset(Clip& cl, const std::string& text, std::string& err) {
    if (cl.clip_type != ClipType::Background) return true;
    const BgPreset* pr = bg_preset_by_id(text.c_str());
    if (!pr) {
        std::string ids;
        for (int i = 0; i < g_n_bg_presets; ++i) {
            if (i) ids += ", ";
            ids += g_bg_presets[i].id;
        }
        err = (text.empty()
                   ? std::string("background clips need text = a preset id")
                   : "unknown background preset '" + text + "'") +
              ". For a flat color use 'solid', then set_clip_prop "
              "bg_c1=[r,g,b,a]. Valid ids: " + ids;
        return false;
    }
    cl.bg_speed = pr->default_speed;
    memcpy(cl.bg_c1, pr->dc1, sizeof cl.bg_c1);
    memcpy(cl.bg_c2, pr->dc2, sizeof cl.bg_c2);
    memcpy(cl.bg_c3, pr->dc3, sizeof cl.bg_c3);
    return true;
}

static bool clip_is_fx(const Clip& c) {
    return c.clip_type == ClipType::Effect ||
           c.clip_type == ClipType::MultiFX ||
           c.clip_type == ClipType::BodyFX;
}

// FX bricks never stack: overlapping effects belong in one MultiFX chain.
// Same invariant the timeline enforces with weld-or-bounce; FX over content
// stays legal (glass bricks ride over video). skip_ci: the clip being moved
// or trimmed, -1 when adding. Returns true and sets err on collision.
static bool fx_overlap_on_track(const AppState& state, int ti,
                                float start, float end, int skip_ci,
                                std::string& err) {
    for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci) {
        if (ci == skip_ci) continue;
        const Clip& oc = state.tracks[ti].clips[ci];
        if (!clip_is_fx(oc)) continue;
        if (start < oc.end && end > oc.start) {
            char buf[224];
            snprintf(buf, sizeof(buf),
                     "FX bricks cannot overlap on a track: requested "
                     "[%.3fs \xe2\x80\x93 %.3fs] collides with FX clip %d "
                     "[%.3fs \xe2\x80\x93 %.3fs]. Combine the effects in one "
                     "add_multifx_brick chain, or use another track or time range.",
                     start, end, ci, oc.start, oc.end);
            err = buf;
            return true;
        }
    }
    return false;
}

// One row, one stream: content (video/audio/background/record) and text
// (text/subtitle/lyrics) clips each occupy the timeline exclusively — no two
// of them may overlap on the same track. FX/adjustment bricks are exempt
// (they ride over content and have fx_overlap_on_track above). The 1 ms slack
// keeps frame-adjacent clips (touching at a boundary) legal under snap
// rounding. skip_ci: the clip being moved/trimmed, -1 when adding. This is
// the ONE overlap rule for every IPC mutation (add/add_sequence/move/trim) —
// it used to live only in add_clip, so the other paths let agents stack
// clips the UI would have rejected.
static bool clip_type_is_text_kind(ClipType t) {
    return t == ClipType::Text || t == ClipType::Subtitle || t == ClipType::Lyrics;
}
static bool clip_type_occupies_row(ClipType t) {
    // Shape is content: it occupies its row like video/audio/text. The only
    // legal overlap in the app is an FX brick welding onto a host (FX types
    // are absent from this list by design).
    return clip_type_is_text_kind(t) ||
           t == ClipType::Video  || t == ClipType::Audio ||
           t == ClipType::Background ||
           t == ClipType::Shape ||
           t == ClipType::Script ||
           t == ClipType::VideoRecord || t == ClipType::Record;
}
static bool row_overlap_on_track(const AppState& state, int ti, ClipType ct,
                                 float start, float end, int skip_ci,
                                 std::string& err) {
    if (!clip_type_occupies_row(ct)) return false;
    for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci) {
        if (ci == skip_ci) continue;
        const Clip& oc = state.tracks[ti].clips[ci];
        if (!clip_type_occupies_row(oc.clip_type)) continue;
        if (start < oc.end - 1e-3f && end > oc.start + 1e-3f) {
            if (clip_type_is_text_kind(ct) != clip_type_is_text_kind(oc.clip_type)) {
                err = "text and content can't share a track — put the text "
                      "on its own track (it still renders on top)";
            } else {
                char buf[224];
                snprintf(buf, sizeof(buf),
                         "clip overlap: [%.3fs \xe2\x80\x93 %.3fs] collides with clip %d "
                         "[%.3fs \xe2\x80\x93 %.3fs] on this track. Clips on one track "
                         "can't overlap — choose a free slot, trim/move the existing "
                         "clip, or use another track.",
                         start, end, ci, oc.start, oc.end);
                err = buf;
            }
            return true;
        }
    }
    return false;
}

// ── Bounds checking helpers ───────────────────────────────────────────────────

static bool check_track(const AppState& state, int ti, std::string& err) {
    if (ti < 0 || ti >= (int)state.tracks.size()) { err = "track index out of range"; return false; }
    return true;
}
static bool check_clip(const AppState& state, int ti, int ci, std::string& err) {
    if (!check_track(state, ti, err)) return false;
    if (ci < 0 || ci >= (int)state.tracks[ti].clips.size()) { err = "clip index out of range"; return false; }
    return true;
}
// Resolve track by name (track_name param) or integer index (track param).
static int track_by_name_or_index(const AppState& state, const json& params) {
    if (params.contains("track_name") && params["track_name"].is_string()) {
        const std::string name = params["track_name"].get<std::string>();
        for (int i = 0; i < (int)state.tracks.size(); ++i)
            if (state.tracks[i].name == name) return i;
        return -1;
    }
    return params.value("track", -1);
}

// Auto-couple a freshly added video FX brick to the best-overlap content
// clip on its track — agents get the coupled end-state instantly (the UI's
// 1.5 s ring is a human affordance). Returns the brick's resulting index.
static int ipc_autocouple_fx(AppState& state, int ti, int ci) {
    auto& clips = state.tracks[ti].clips;
    if (ci < 0 || ci >= (int)clips.size()) return ci;
    Clip& c = clips[(size_t)ci];
    if (c.fx_coupled || !(fx_brick_is_video(c) || fx_brick_is_audio_kind(c)))
        return ci;
    const bool audio_kind = fx_brick_is_audio_kind(c);
    int best = -1; float bov = 0.05f;
    for (int k = 0; k < (int)clips.size(); ++k) {
        if (k == ci) continue;
        const Clip& hc = clips[(size_t)k];
        bool hostable = audio_kind
            ? (hc.clip_type == ClipType::Audio ||
               hc.clip_type == ClipType::Record ||
               hc.clip_type == ClipType::Video ||
               hc.clip_type == ClipType::VideoRecord)
            : (clip_is_videolike_type(hc.clip_type) ||
               hc.clip_type == ClipType::Background);
        if (!hostable) continue;
        float ov = fminf(c.end, hc.end) - fmaxf(c.start, hc.start);
        if (ov > bov) { bov = ov; best = k; }
    }
    if (best < 0) return ci;
    return timeline_couple_fx_brick(state, ti, ci, best);
}

// ── Synthetic mouse input (ui_input) ──────────────────────────────────────────
// Agents can't reach the canvas handles through any structured IPC method —
// transform handles are pure mouse interactions. ui_input queues scripted
// mouse steps; the main loop feeds exactly one per frame into ImGui (after
// the GLFW backend's events, so an injected position wins the frame). Used
// for agent-driven UI testing; everything runs on the main thread.
struct InputStep { float x = 0, y = 0; bool has_pos = false; int btn = -1; float wheel = 0; int mouse = 0; };  // btn: 0 down, 1 up; mouse: 0 left, 1 right
static std::deque<InputStep> g_input_steps;

static MakeupStudioCommands g_makeup_studio;
void ipc_set_makeup_studio(MakeupStudioCommands f) { g_makeup_studio = std::move(f); }

void ipc_debug_input_tick() {
    if (g_input_steps.empty()) return;
    InputStep s = g_input_steps.front();
    g_input_steps.pop_front();
    ImGuiIO& io = ImGui::GetIO();
    if (s.has_pos)     io.AddMousePosEvent(s.x, s.y);
    if (s.btn == 0)    io.AddMouseButtonEvent(s.mouse, true);
    else if (s.btn == 1) io.AddMouseButtonEvent(s.mouse, false);
    if (s.wheel != 0.f)  io.AddMouseWheelEvent(0.f, s.wheel);
}

// ── Command dispatch ──────────────────────────────────────────────────────────

static json dispatch(AppState& state, const std::string& method, const json& params, std::string& err,
                     int client_fd, const std::string& req_id);

// Close an implicitly opened batch: one mutation = one undo step. The socket
// path does this in process_client; in-process callers (pms_command, the
// agent harness) come through engine_command, which must close it too or the
// first mutation leaves a stale open batch (undo never advances, and the next
// explicit begin_batch errors out).
// A call that failed changed nothing, so it leaves no step behind.
static void close_auto_batch(AppState& state, bool failed = false) {
    if (!(g_auto_batched && g_in_batch)) return;
    if (!failed) history_push(state, g_batch_label);
    g_in_batch     = false;
    g_auto_batched = false;
    g_batch_label.clear();
    g_batch_state  = nullptr;
}

std::string engine_command(AppState& state, const std::string& json_request) {
    json reply;
    try {
        json req = json::parse(json_request);
        std::string method = req.value("method", "");
        json params = req.value("params", json::object());
        std::string err;
        json result;
        try {
            result = dispatch(state, method, params, err, /*client_fd=*/-1,
                              req.value("id", std::string("engine")));
        } catch (...) {
            close_auto_batch(state);
            throw;
        }
        close_auto_batch(state, !err.empty());
        if (!err.empty()) reply = {{"id", req.value("id", "engine")}, {"error", err}};
        else              reply = {{"id", req.value("id", "engine")}, {"result", result}};
    } catch (const std::exception& e) {
        reply = {{"id", "engine"}, {"error", std::string("JSON parse error: ") + e.what()}};
    }
    return reply.dump();
}

static json dispatch(AppState& state, const std::string& method, const json& params, std::string& err,
                     int client_fd = -1, const std::string& req_id = "") {
    // ── Log to agent activity panel ───────────────────────────────────────────
    {
        std::string detail;
        auto try_path = [&](const char* key) {
            if (detail.empty() && params.contains(key)) {
                std::string p = params[key].get<std::string>();
                auto pos = p.find_last_of("/\\");
                detail = (pos == std::string::npos) ? p : p.substr(pos + 1);
            }
        };
        try_path("src"); try_path("path"); try_path("media_path");
        if (detail.empty() && params.contains("query")) {
            detail = params["query"].get<std::string>();
            if (detail.size() > 28) detail = detail.substr(0, 25) + "...";
        }
        if (detail.empty() && params.contains("text")) {
            detail = params["text"].get<std::string>();
            if (detail.size() > 28) detail = detail.substr(0, 25) + "...";
        }
        state.agent_log.push_front({method, detail});
        if (state.agent_log.size() > 6) state.agent_log.pop_back();
    }

    // ── Read-only: no batch required ─────────────────────────────────────────
    if (method == "get_project") {
        bool verbose = params.value("verbose", false);
        json r = verbose ? state_to_json(state) : state_to_json_slim(state);
        r["timeline"] = build_timeline_ascii(state);
        r["can_undo"]    = history_can_undo();
        r["can_redo"]    = history_can_redo();
        r["history_pos"] = history_pos();
        return r;
    }
    // ── th/perf: preview-stage timers + scrub/playback bench ───────────────────

    if (method == "get_perf_stats") {
        json r, stages = json::object();
        for (int s = 0; s < perf::S_COUNT; ++s) {
            perf::StageStats st;
            perf::stage_stats((perf::Stage)s, st);
            json j;
            j["last_ms"] = st.last; j["ema_ms"] = st.ema;
            j["max_ms"] = st.max;   j["n"] = st.n;
            stages[perf::stage_name((perf::Stage)s)] = j;
        }
        r["stages"] = stages;
        double p50, p95, p99, mx;
        perf::frame_percentiles(p50, p95, p99, mx);
        r["ui_frame_ms"] = {{"p50", p50}, {"p95", p95}, {"p99", p99}, {"max", mx}};
        r["playhead"] = state.playhead;
        r["playing"] = state.playing;
        return r;
    }

    if (method == "bench_scrub") {
        // Drive seek_to from the main loop: {pattern: random|sweep|jitter,
        // seconds, rate_hz}. Returns UI frame-time percentiles + time until
        // the correct frame is on screen (seek-to-present latency).
        std::string pattern = params.value("pattern", "random");
        double seconds = params.value("seconds", 5.0);
        double rate_hz = params.value("rate_hz", 10.0);
        if (seconds <= 0.0 || seconds > 120.0) { err = "seconds must be 0..120"; return {}; }
        if (rate_hz <= 0.0 || rate_hz > 120.0) { err = "rate_hz must be 0..120"; return {}; }
        if (state.bench_running) { err = "bench already running"; return {}; }
        if (state.duration <= 0.f) { err = "empty timeline — nothing to scrub"; return {}; }
        if (client_fd < 0) { err = "bench_scrub needs a socket client"; return {}; }
        // Build the seek schedule now (deterministic seed): the main loop
        // consumes one target per tick at rate_hz.
        int n = (int)(seconds * rate_hz + 0.5);
        if (n < 1) n = 1;
        if (n > 4096) n = 4096;
        uint32_t rng = 12345u;
        auto rnd = [&]() { rng = rng * 1664525u + 1013904223u; return (double)(rng >> 8) / (double)(1 << 24); };
        float lo = 0.1f, hi = state.duration - 0.1f;
        if (hi <= lo) hi = lo + 0.1f;
        s_bench_seeks.clear();
        s_bench_seeks.reserve((size_t)n);
        if (pattern == "sweep") {
            for (int i = 0; i < n; ++i)
                s_bench_seeks.push_back(n == 1 ? lo : lo + (hi - lo) * (float)i / (float)(n - 1));
        } else if (pattern == "jitter") {
            float base = (lo + hi) * 0.5f;
            for (int i = 0; i < n; ++i)
                s_bench_seeks.push_back(fmaxf(lo, fminf(hi, base + (float)(rnd() * 2.0 - 1.0))));
        } else if (pattern == "random") {
            for (int i = 0; i < n; ++i)
                s_bench_seeks.push_back(lo + (float)rnd() * (hi - lo));
        } else { err = "pattern must be random|sweep|jitter"; return {}; }
        s_bench_lat.clear();
        s_bench_frames.clear();
        s_bench_kind = 0;
        s_bench_interval = 1.0 / rate_hz;
        s_bench_next = 0.0;
        s_bench_fd = client_fd;
        s_bench_id = req_id;
        s_bench_remaining = n;
        state.bench_running = true;
        state.bench_frames = 0;
        state.bench_t0 = now_s();
        state.pending_seek = -1.f;
        // th/perf-finish: arm the no-present guard (bench_tick fails loudly if
        // the canvas never presents, instead of returning zeroed stats).
        s_bench_t0_wall = state.bench_t0;
        s_bench_last_present_t = state.last_shown_t;
        perf::frame_reset();
        fd_mark_busy(client_fd);
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    if (method == "bench_play") {
        // Play `seconds` of the timeline, then report UI frame percentiles +
        // dropped-frame estimate (playhead advance vs wall clock).
        double seconds = params.value("seconds", 5.0);
        if (seconds <= 0.0 || seconds > 120.0) { err = "seconds must be 0..120"; return {}; }
        if (state.bench_running) { err = "bench already running"; return {}; }
        if (state.duration <= 0.f) { err = "empty timeline — nothing to play"; return {}; }
        if (client_fd < 0) { err = "bench_play needs a socket client"; return {}; }
        s_bench_lat.clear();
        s_bench_frames.clear();
        s_bench_kind = 1;
        s_bench_interval = seconds;
        s_bench_next = 0.0;
        s_bench_fd = client_fd;
        s_bench_id = req_id;
        s_bench_remaining = 0;
        state.bench_running = true;
        state.bench_frames = 0;
        state.bench_t0 = now_s();
        state.bench_play_t0 = state.playhead;
        if (!state.playing) {
            state.playing = true;
            state.play_start_wall = std::chrono::steady_clock::now();
            state.play_start_pos = state.playhead;
            audio_seek(state.playhead);
            audio_play();
        }
        // th/perf-finish: arm the no-present guard (see bench_scrub).
        s_bench_t0_wall = state.bench_t0;
        s_bench_last_present_t = state.last_shown_t;
        perf::frame_reset();
        fd_mark_busy(client_fd);
        json sentinel; sentinel["__async"] = true; return sentinel;
    }


    if (method == "get_project_summary") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path is required"; return {}; }
        return project_summary_json(path, err);
    }

    if (method == "list_recent_projects") {
        json arr = json::array();
        for (const auto& p : recent_projects_list()) {
            std::string serr;
            json s = project_summary_json(p, serr);
            if (!serr.empty()) {   // unreadable entry: visible, not silently dropped
                json bad; bad["path"] = p; bad["error"] = serr;
                arr.push_back(std::move(bad));
            } else {
                arr.push_back(std::move(s));
            }
        }
        json r; r["projects"] = arr;
        return r;
    }

    if (method == "get_clips") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        json arr = json::array();
        for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci)
            arr.push_back(clip_to_json_slim(ci, state.tracks[ti].clips[ci]));
        return arr;
    }

    if (method == "get_all_clips") {
        json arr = json::array();
        for (int ti = 0; ti < (int)state.tracks.size(); ++ti) {
            const Track& t = state.tracks[ti];
            json tj;
            tj["index"]  = ti;
            tj["name"]   = t.name;
            if (t.locked)   tj["locked"]  = true;
            if (t.muted)    tj["muted"]   = true;
            if (!t.visible) tj["hidden"]  = true;
            if (t.group_children > 0) tj["group_tracks"] = t.group_children;
            json clips = json::array();
            for (int ci = 0; ci < (int)t.clips.size(); ++ci)
                clips.push_back(clip_to_json_slim(ci, t.clips[ci]));
            tj["clips"] = clips;
            arr.push_back(tj);
        }
        return arr;
    }

    if (method == "get_export_status") {
        json r;
        r["running"]      = state.render.running;
        r["progress"]     = state.render.progress;
        r["frame"]        = state.render.frame;
        r["total_frames"] = state.render.total_frames;
        r["eta_secs"]     = state.render.eta_secs;
        r["stage"]        = state.render.stage;
        r["output"]       = state.out_mp4;
        return r;
    }

    if (method == "cancel_export") {
        render_cancel();
        return json::object();
    }

    if (method == "cancel_search") {
        transcribe_cancel();
        return json::object();
    }

    if (method == "trigger_export") {
        if (state.render.running) { err = "export already running"; return {}; }

        // Single-format default: the current canvas. Multi-format: render each
        // requested canvas in sequence ("9:16" -> <name>_9x16.mp4, "16:9" ->
        // <name>_16x9.mp4, "1:1" -> <name>_1x1.mp4), then restore the canvas.
        // Script clips lay themselves out from the canvas size each pass, so
        // they reflow per format; ordinary clips keep canvas-fraction positions.
        std::vector<OutputFormat> formats;
        if (params.contains("formats") && params["formats"].is_array()) {
            for (auto& f : params["formats"]) {
                std::string fs = f.is_string() ? f.get<std::string>() : "";
                if      (fs == "vertical"   || fs == "9:16") formats.push_back(OutputFormat::Vertical);
                else if (fs == "horizontal" || fs == "16:9") formats.push_back(OutputFormat::Horizontal);
                else if (fs == "square"     || fs == "1:1")  formats.push_back(OutputFormat::Square);
                else { err = "unknown format in formats: " + fs +
                             " (use vertical/9:16, horizontal/16:9, square/1:1)"; return {}; }
            }
        }
        // Resolve output path (base name; per-format suffixes derive from it)
        std::string base_path;
        if (params.contains("output_path") && !params["output_path"].get<std::string>().empty()) {
            base_path = params["output_path"].get<std::string>();
        } else if (!state.out_mp4.empty()) {
            base_path = state.out_mp4;
        } else {
            // Default: {project_dir}/{stem}.mp4 or ~/Videos/pop_maker_export.mp4
            std::string base;
            if (!state.project_path.empty()) {
                size_t sep  = state.project_path.rfind('/');
                std::string dir  = (sep != std::string::npos) ? state.project_path.substr(0, sep) : ".";
                std::string name = (sep != std::string::npos) ? state.project_path.substr(sep + 1) : state.project_path;
                size_t dot  = name.rfind('.');
                base = dir + "/" + (dot != std::string::npos ? name.substr(0, dot) : name);
            } else {
                const char* h = std::getenv("HOME");
                base = std::string(h ? h : ".") + "/Videos/pop_maker_export";
            }
            base_path = base + ".mp4";
        }

        // Optional render settings. platform= selects a validated CRF /
        // maxrate-cap / profile / audio recipe, which then governs the export
        // (manual crf applies when platform=custom). Canvas mismatches warn.
        RenderPlatform plat = state.render_settings.platform;
        if (params.contains("platform") && params["platform"].is_string()) {
            if (!render_platform_from_id(params["platform"].get<std::string>(), plat)) {
                err = "unknown platform (use custom, x, tiktok, instagram_reels, youtube_shorts, youtube)";
                return {};
            }
            state.render_settings.platform = plat;
        }
        if (params.contains("crf"))    state.render_settings.crf          = params["crf"].get<int>();
        if (params.contains("preset")) state.render_settings.preset       = params["preset"].get<std::string>();
        if (params.contains("gif"))    state.render_settings.gif_export   = params["gif"].get<bool>();

        std::string first_out = base_path;
        if (!formats.empty()) {
            state.export_saved_format = state.format;
            state.export_queue        = formats;
            state.export_queue_idx    = 0;
            state.format              = formats[0];
            state.export_out_path     = export_format_path(base_path, formats[0]);
            first_out = state.export_out_path;
        } else {
            state.export_queue.clear();
            state.export_queue_idx = 0;
            state.export_out_path = base_path;
        }
        if (std::string w = render_platform_check(state); !w.empty())
            fprintf(stderr, "[export] platform warning: %s\n", w.c_str());

        state.export_request = true;

        if (client_fd < 0) { json r; r["output"] = first_out; return r; }
        fd_mark_busy(client_fd);
        std::string out_path = first_out;
        std::thread([client_fd, req_id, out_path, base_path, formats, &state]() {
            // Wait for GL thread to pick up the request and start rendering
            for (int i = 0; i < 100 && !state.render.running; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            // Multi-format: passes run back-to-back on the GL thread; wait
            // until the queue drains (not just the first pass stopping).
            for (;;) {
                bool busy = state.render.running || !state.export_queue.empty();
                if (!busy) break;
                send_progress(client_fd, req_id, state.render.progress, state.render.stage);
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            json r;
            const std::string& stage = state.render.stage;
            bool ok = !stage.empty() &&
                      stage.rfind("Error", 0) == std::string::npos &&
                      stage != "Building\xe2\x80\xa6";   // UTF-8 ellipsis
            // Report every output, not just the first pass's.
            json outs = json::array();
            if (!formats.empty()) {
                for (auto f : formats) outs.push_back(export_format_path(base_path, f));
            } else {
                outs.push_back(out_path);
            }
            r["done"]    = true;
            r["output"]  = outs.size() == 1 ? outs[0] : outs;
            r["outputs"] = outs;
            r["stage"]   = stage;
            r["success"] = ok;
            send_ok_id(client_fd, req_id, r);
            agent_done();
            fd_mark_free(client_fd);
        }).detach();
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    if (method == "get_beats") {
        json j;
        j["bpm"] = state.beat_bpm;
        json ba = json::array();
        for (float b : state.beats) ba.push_back(b);
        j["beats"] = ba;
        return j;
    }

    if (method == "get_pipeline_status") {
        json j;
        auto stage_str = [](PipelineStage s) -> std::string {
            switch (s) {
                case PipelineStage::Idle:       return "idle";
                case PipelineStage::Extract:    return "extract";
                case PipelineStage::Transcribe: return "transcribe";
                case PipelineStage::Align:      return "align";
                case PipelineStage::Done:       return "done";
                case PipelineStage::Error:      return "error";
                default:                        return "unknown";
            }
        };
        j["stage"]    = stage_str(state.pipeline.stage);
        j["progress"] = state.pipeline.progress;
        j["message"]  = state.pipeline.message;
        j["error"]    = state.pipeline.error;
        // When the pipeline lands on done, point callers at the managed lyrics
        // path. Suppress the hint if a Lyrics track already exists for the
        // current audio so re-polls during further edits aren't noisy.
        if (state.pipeline.stage == PipelineStage::Done && !state.audio_path.empty()) {
            bool lyrics_present = false;
            for (auto& t : state.tracks) {
                for (auto& c : t.clips)
                    if (c.clip_type == ClipType::Lyrics && c.source_id == state.audio_path)
                        { lyrics_present = true; break; }
                if (lyrics_present) break;
            }
            if (!lyrics_present)
                j["next_action_hint"] = "Transcript is ready. To lay lyric clips, call set_typography_preset(preset='flash'|'apple'|'spotify'|'karaoke'|'headline'|...). For raw word access without bricks, call get_transcript.";
        }
        return j;
    }

    // Publish an analysis v2 JSON (docs/AUDIO_ANALYSIS.md) as the live analysis —
    // fixtures, cached results, or analyses produced outside the app.
    if (method == "load_audio_analysis") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        auto a = std::make_shared<AudioAnalysis>();
        std::string lerr;
        if (!audio_analysis_load_json(path, *a, &lerr)) { err = lerr; return {}; }
        state.audio_request.active = true;
        state.audio_request.from_json = true;
        state.audio_request.json_path = path;
        state.audio_request.audio_path.clear();
        state.audio_request.lyrics.clear();
        state.audio_request.has_range = false;
        state.audio_request.separate = true;
        state.audio_request.stems_dir.clear();
        state.audio_analysis = std::move(a);
        const AudioAnalysis& la = *state.audio_analysis;
        return {{"beats", la.beats.size()}, {"downbeats", la.downbeats.size()},
                {"words", la.words.size()}, {"duration", la.duration}};
    }

    // ── Script clips (docs/SCRIPT_API.md §8) ───────────────────────────────────
    if (method == "add_script_clip") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float duration = params.value("duration", 2.f);
        float end = snap_end_to_frame(start + duration, state.fps);
        Clip cl;
        cl.clip_type = ClipType::Script;
        cl.start = start; cl.end = end;
        cl.script_path = path;
        if (params.contains("params")) cl.script_params = params["params"].dump();
        if (row_overlap_on_track(state, ti, cl.clip_type, cl.start, cl.end, -1, err))
            return {};
        state.tracks[ti].clips.push_back(cl);
        int new_ci = (int)state.tracks[ti].clips.size() - 1;
        clip_flash(state, ti, new_ci, /*reveal=*/true);
        history_push(state, "Add script clip");
        json r; r["clip"] = new_ci;
        return r;
    }

    if (method == "set_script_clip") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Script) { err = "not a script clip"; return {}; }
        if (params.contains("path")) cl.script_path = params.value("path", cl.script_path);
        if (params.contains("params")) cl.script_params = params["params"].dump();
        script_clip_invalidate(script_clip_key(ti, ci));
        history_push(state, "Set script clip");
        return json::object();
    }

    if (method == "get_script_errors") {
        auto report_json = [](const ScriptClipReport& rep) {
            json e;
            e["clip"] = rep.key;
            json lst = json::array();
            for (const ScriptError& er : rep.errors)
                lst.push_back({{"message", er.message}, {"file", er.file}, {"line", er.line}});
            e["errors"] = lst;
            e["log"] = rep.log;
            e["render_ms"] = rep.render_ms;
            e["flush_ms"] = rep.flush_ms;
            e["builds"] = rep.builds;
            return e;
        };
        std::string only;
        if (params.contains("clip") || params.contains("track")) {
            int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
            if (!check_clip(state, ti, ci, err)) return {};
            only = script_clip_key(ti, ci);
        }
        json arr = json::array();
        for (const ScriptClipReport& rep : script_clip_reports(state))
            if (only.empty() || rep.key == only) arr.push_back(report_json(rep));
        json out;
        out["clips"] = arr;
        return out;
    }

    if (method == "get_media_face") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        bool wait = params.value("wait", false);
        face_cache_request(path, 0);
        float prog = 0.f;
        FaceCacheStatus st = face_cache_status(path, &prog);
        if (wait && st != FaceCacheStatus::Ready) {
            bool ok = face_cache_ensure_sync(path, 0, nullptr);
            st = face_cache_status(path, &prog);
            if (!ok || st != FaceCacheStatus::Ready) {
                json r;
                r["status"] = "failed";
                r["progress"] = prog;
                return r;
            }
        }
        if (st != FaceCacheStatus::Ready) {
            json r;
            r["status"] = st == FaceCacheStatus::Failed ? "failed" : "building";
            r["progress"] = prog;
            return r;
        }
        std::string dump, derr;
        if (!face_track_dump_json(path, 0, dump, &derr)) {
            json r; r["status"] = "failed"; r["progress"] = 1.f; r["error"] = derr;
            return r;
        }
        json r = json::parse(dump);
        r["status"] = "ready";
        r["progress"] = 1.f;
        return r;
    }

    if (method == "render_still") {
        float t = params.value("t", state.playhead);
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        if (params.contains("format")) {
            std::string fmt = params.value("format", "");
            if      (fmt == "vertical"   || fmt == "9:16") state.format = OutputFormat::Vertical;
            else if (fmt == "horizontal" || fmt == "16:9") state.format = OutputFormat::Horizontal;
            else if (fmt == "square"     || fmt == "1:1")  state.format = OutputFormat::Square;
            else { err = "unknown format"; return {}; }
        }
        // Sync GL snapshot needs the draw thread (IPC runs on its own
        // thread): route through the request flag serviced in draw_preview,
        // which renders straight to `path`.
        state.playhead = t;
        state.snapshot_out_path = path;
        state.snapshot_done = false;
        state.snapshot_done_path.clear();
        state.snapshot_done_err.clear();
        state.snapshot_request = true;
        state.snapshot_source_canvas = false;
        state.snapshot_source_ui = false;
        if (client_fd >= 0) {
            // Async: the GL thread fulfills the request in draw_preview;
            // poll get_snapshot_status, then copy to `path`.
            fd_mark_busy(client_fd);
            AppState* stp = &state;
            std::thread([client_fd, req_id, stp]() {
                AppState& st = *stp;
                for (int i = 0; i < 600; ++i) {
                    // snapshot_done is written by the GL thread; poll it.
                    // (Unsynchronised cross-thread read — matches the
                    // existing take_snapshot/get_snapshot_status pattern.)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    if (!st.snapshot_done) continue;
                    json r;
                    if (!st.snapshot_done_err.empty()) {
                        send_err_id(client_fd, req_id, st.snapshot_done_err);
                    } else {
                        r["path"] = st.snapshot_done_path;
                        send_ok_id(client_fd, req_id, r);
                    }
                    agent_done();
                    fd_mark_free(client_fd);
                    return;
                }
                send_err_id(client_fd, req_id, "render_still timed out");
                agent_done();
                fd_mark_free(client_fd);
            }).detach();
            json sentinel; sentinel["__async"] = true; return sentinel;
        }
        json r2; r2["status"] = "started"; return r2;
    }

    // analyze_audio: v2 analysis (docs/AUDIO_ANALYSIS.md) in the background.
    // Params: {path, lyrics?: string[], separate?: bool, stems_dir?}.
    // Cached in the media cache dir (never next to the user's file), keyed
    // so a changed file/lyrics re-analyses; published to
    // AppState::audio_analysis on the UI thread (see ipc_server_poll).
    // get_audio_analysis returns {status, progress?, analysis?} with the v2
    // JSON. Legacy beat fields (beats/bpm) stay committed to project state
    // so get_beats keeps working.
    if (method == "analyze_audio") {
        std::string apath = params.value("path", "");
        if (apath.empty()) { err = "path required"; return {}; }
        if (s_audio_analysis.running.load()) { err = "analysis already running"; return {}; }
        AudioAnalysisOptions opt;
        opt.separate_stems = params.value("separate", true);
        opt.stems_dir = params.value("stems_dir", "");
        if (params.contains("range") && params["range"].is_array() && params["range"].size() == 2) {
            double rt0 = params["range"][0].get<double>(), rt1 = params["range"][1].get<double>();
            if (rt1 > rt0 && rt0 >= 0.0) {
                opt.has_range = true;
                opt.range_t0 = rt0;
                opt.range_t1 = rt1;
            }
        }
        if (params.contains("lyrics") && params["lyrics"].is_array())
            for (auto& l : params["lyrics"]) {
                LyricLine ll;
                if (l.is_string()) {
                    ll.text = l.get<std::string>();
                } else if (l.is_object()) {
                    ll.text = l.value("text", "");
                    if (l.contains("t0") && l.contains("t1")) {
                        double t0 = l.value("t0", 0.0), t1 = l.value("t1", 0.0);
                        if (t1 > t0) {
                            ll.has_window = true;
                            ll.w0 = t0;
                            ll.w1 = t1;
                        }
                    }
                }
                if (!ll.text.empty()) opt.lyrics.push_back(std::move(ll));
            }
        // Record the request for .pms v72 persistence (republished on load).
        state.audio_request.active = true;
        state.audio_request.from_json = false;
        state.audio_request.audio_path = apath;
        state.audio_request.json_path.clear();
        state.audio_request.lyrics = opt.lyrics;
        state.audio_request.has_range = opt.has_range;
        state.audio_request.range_t0 = opt.range_t0;
        state.audio_request.range_t1 = opt.range_t1;
        state.audio_request.separate = opt.separate_stems;
        state.audio_request.stems_dir = opt.stems_dir;
        if (analysis_start(state, apath, opt)) {
            json r;
            r["status"] = "done";
            r["cached"] = true;
            r["analysis"] = json::parse(audio_analysis_to_json(*state.audio_analysis));
            return r;
        }
        if (client_fd >= 0) {
            // Streaming socket: hold the reply until the worker finishes
            // (matches the old beat_detect blocking behaviour MCP expects),
            // polling the done flag so other clients stay responsive.
            fd_mark_busy(client_fd);
            std::thread([client_fd, req_id]() {
                for (int i = 0; i < 36000; ++i) {
                    if (s_audio_analysis.done.load()) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                json r;
                std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
                if (!s_audio_analysis.done.load()) {
                    r["status"] = "running";
                    r["progress"] = s_audio_analysis.progress.load();
                } else if (!s_audio_analysis.ok) {
                    r["status"] = "error";
                    r["message"] = s_audio_analysis.error;
                } else {
                    r["status"] = "done";
                    r["analysis"] = json::parse(audio_analysis_to_json(s_audio_analysis.result));
                }
                send_ok_id(client_fd, req_id, r);
                agent_done();
                fd_mark_free(client_fd);
            }).detach();
            json sentinel; sentinel["__async"] = true; return sentinel;
        }
        json r; r["status"] = "started"; return r;
    }

    if (method == "get_audio_analysis") {
        json r;
        if (s_audio_analysis.running.load()) {
            r["status"] = "running";
            r["progress"] = s_audio_analysis.progress.load();
            std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
            if (!s_audio_analysis.stage.empty()) r["stage"] = s_audio_analysis.stage;
            return r;
        }
        // Prefer the live AppState analysis (covers cache-hit + load paths);
        // else the last background result.
        if (state.audio_analysis) {
            r["status"] = "done";
            r["analysis"] = json::parse(audio_analysis_to_json(*state.audio_analysis));
            return r;
        }
        std::lock_guard<std::mutex> lk(s_audio_analysis.mu);
        if (!s_audio_analysis.done.load()) { r["status"] = "idle"; return r; }
        if (!s_audio_analysis.ok) {
            r["status"] = "error";
            r["message"] = s_audio_analysis.error;
            return r;
        }
        r["status"] = "done";
        r["analysis"] = json::parse(audio_analysis_to_json(s_audio_analysis.result));
        return r;
    }

    if (method == "describe_video") {
        // Vision models ship with the release — there is no runtime download.
        if (!std::filesystem::exists(app_models_dir() + "/moondream-decoder.onnx")) {
            err = "vision models missing — reinstall the release (models/ folder "
                  "must include the moondream files)";
            return {};
        }

        // ── Batch: paths[] captions many videos in ONE call (cached sidecars
        // reused). Get the lot back with a single get_video_description. ───────
        if (params.contains("paths") && params["paths"].is_array()) {
            if (s_scene_analysis.running.load()) {
                err = "scene analysis already running — wait for get_video_description.";
                return {};
            }
            std::vector<std::string> paths;
            for (auto& p : params["paths"])
                if (p.is_string() && !p.get<std::string>().empty())
                    paths.push_back(p.get<std::string>());
            if (paths.empty()) { err = "paths array is empty"; return {}; }
            if (paths.size() > 64) paths.resize(64);
            bool force = params.value("force", false);
            s_scene_analysis.running.store(true);
            s_scene_analysis.done.store(false);
            s_scene_analysis.error.clear();
            s_scene_analysis.is_batch = true;
            s_scene_analysis.batch = json::array();
            s_scene_analysis.vid_total.store((int)paths.size());
            s_scene_analysis.vid_idx.store(0);
            s_scene_analysis.frame_idx.store(0);
            s_scene_analysis.frame_total.store(0);
            std::thread([paths, force]() {
                json batch = json::array();
                for (size_t vi = 0; vi < paths.size(); ++vi) {
                    s_scene_analysis.vid_idx.store((int)vi + 1);
                    json one = caption_video_to_json(paths[vi], force, [](int fi, int ft) {
                        s_scene_analysis.frame_idx.store(fi);
                        s_scene_analysis.frame_total.store(ft);
                    });
                    json entry; entry["path"] = paths[vi];
                    if (one.contains("error")) entry["error"] = one["error"];
                    else { entry["frames"] = one["frames"]; entry["capped"] = one.value("capped", false); }
                    batch.push_back(entry);
                }
                s_scene_analysis.batch = batch;
                s_scene_analysis.done.store(true);
                s_scene_analysis.running.store(false);
            }).detach();
            json r; r["status"] = "started"; r["count"] = (int)paths.size(); return r;
        }

        std::string path = params.value("path", "");
        if (path.empty()) { err = "path or paths[] required"; return {}; }
        s_scene_analysis.is_batch = false;
        if (s_scene_analysis.running.load()) {
            err = "scene analysis already running — describe_video is ONE AT A TIME. "
                  "Call get_video_description to finish the current video, then start "
                  "the next. Don't fire describe_video on multiple clips at once.";
            return {};
        }
        // Optional times[]: caption exactly these timestamps instead of
        // auto-detected scene changes — the text-mode contact sheet for
        // agents without vision. Capped like make_contact_sheet.
        std::vector<float> req_times;
        if (params.contains("times") && params["times"].is_array())
            for (auto& t : params["times"]) {
                req_times.push_back(t.get<float>());
                if (req_times.size() >= 48) break;
            }
        // Captioning costs ~10 s per scene — reuse a fresh sidecar instead of
        // recomputing. Custom-times runs never reuse or write the scene
        // sidecar. force=true bypasses the cache.
        if (req_times.empty() && !params.value("force", false)) {
            std::string sp = path + ".pms_scene.json";
            std::error_code ec;
            if (std::filesystem::exists(sp, ec) &&
                std::filesystem::last_write_time(sp, ec) >=
                std::filesystem::last_write_time(path, ec)) {
                s_scene_analysis.error.clear();
                s_scene_analysis.sidecar_path = sp;
                s_scene_analysis.done.store(true);
                s_scene_analysis.running.store(false);
                json r; r["status"] = "cached";
                r["hint"] = "sidecar already exists — get_video_description returns it immediately";
                return r;
            }
        }
        s_scene_analysis.running.store(true);
        s_scene_analysis.done.store(false);
        s_scene_analysis.error.clear();
        s_scene_analysis.sidecar_path.clear();
        s_scene_analysis.vid_idx.store(1);
        s_scene_analysis.vid_total.store(1);
        s_scene_analysis.frame_idx.store(0);
        s_scene_analysis.frame_total.store(0);
        std::thread([path, req_times]() {
            bool capped = false;
            std::vector<KeyFrame> frames = req_times.empty()
                ? extract_keyframes(path, 60, &capped)
                : extract_frames_at(path, req_times);
            if (frames.empty()) {
                s_scene_analysis.error = req_times.empty()
                    ? "keyframe extraction failed or no scene changes detected"
                    : "frame extraction failed — are the times within the video?";
                s_scene_analysis.done.store(true);
                s_scene_analysis.running.store(false);
                return;
            }
            // Caption each frame
            json sidecar;
            sidecar["source"] = path;
            sidecar["model"]  = "moondream2";
            sidecar["capped"] = capped;
            json frames_arr = json::array();
            for (size_t i = 0; i < frames.size(); ++i) {
                s_scene_analysis.frame_idx.store((int)i);
                s_scene_analysis.frame_total.store((int)frames.size());
                SceneResult res = caption_frame(frames[i].jpeg_path);
                json entry;
                entry["timestamp"]   = frames[i].timestamp;
                entry["description"] = res.ok ? res.description : "";
                frames_arr.push_back(entry);
            }
            sidecar["frames"] = frames_arr;
            std::string sidecar_path = path +
                (req_times.empty() ? ".pms_scene.json" : ".pms_times.json");
            {
                std::ofstream f(sidecar_path);
                f << sidecar.dump(2);
            }
            s_scene_analysis.sidecar_path = sidecar_path;
            s_scene_analysis.done.store(true);
            s_scene_analysis.running.store(false);
        }).detach();
        json r; r["status"] = "started";
        return r;
    }

    if (method == "get_video_description") {
        if (s_scene_analysis.running.load()) { json r; r["status"] = "running"; return r; }
        if (!s_scene_analysis.done.load())   { json r; r["status"] = "idle"; return r; }
        if (!s_scene_analysis.error.empty()) {
            json r; r["status"] = "error"; r["message"] = s_scene_analysis.error; return r;
        }
        // Batch run → every video's descriptions in one shot.
        if (s_scene_analysis.is_batch) {
            json r; r["status"] = "done"; r["results"] = s_scene_analysis.batch; return r;
        }
        // Read sidecar JSON and return it
        std::string sp = s_scene_analysis.sidecar_path;
        if (sp.empty()) { json r; r["status"] = "error"; r["message"] = "no sidecar path"; return r; }
        try {
            std::ifstream f(sp);
            json sc; f >> sc;
            json r;
            r["status"]  = "done";
            r["sidecar"] = sp;
            r["frames"]  = sc.value("frames", json::array());
            r["capped"]  = sc.value("capped", false);
            return r;
        } catch (...) {
            json r; r["status"] = "error"; r["message"] = "failed to read sidecar"; return r;
        }
    }

    if (method == "extract_clip_segment") {
        std::string src = params.value("src", "");
        std::string dst = params.value("dst", "");
        double start    = params.value("start", 0.0);
        double end      = params.value("end", 0.0);
        if (src.empty()) { err = "src required"; return {}; }
        if (dst.empty()) { err = "dst required"; return {}; }
        if (end <= start) { err = "end must be greater than start"; return {}; }
        bool audio_only = params.value("audio_only", false);
        std::string extract_err = video_extract_segment(src, start, end, dst, audio_only);
        if (!extract_err.empty()) { err = extract_err; return {}; }
        json r;
        r["dst"]      = dst;
        r["duration"] = end - start;
        return r;
    }

    if (method == "get_search_status") {
        SearchStatus s = transcribe_search_status();
        json r;
        r["running"]     = s.running;
        r["progress"]    = s.progress;
        r["current_sec"] = s.current_sec;
        r["total_sec"]   = s.total_sec;
        r["message"]     = s.message;
        r["found"]       = s.found;
        r["start"]       = s.start;
        r["end"]         = s.end;
        r["excerpt"]     = s.excerpt;
        r["error"]       = s.error;
        // Top-N closest fuzzy matches when found=false.  Empty when found=true
        // or the accumulated transcript was too sparse to score candidates.
        json cands = json::array();
        for (const auto& c : s.candidates) {
            json cc;
            cc["start"]   = c.start;
            cc["end"]     = c.end;
            cc["score"]   = c.score;
            cc["excerpt"] = c.excerpt;
            cands.push_back(cc);
        }
        r["candidates"] = cands;
        return r;
    }

    if (method == "search_transcript") {
        std::string path = params.value("path", "");
        float buffer_sec = params.value("buffer_sec", 60.f);
        if (path.empty()) { err = "path required"; return {}; }
        auto qj = params.value("query_words", json::array());
        std::vector<std::string> qw;
        for (auto& w : qj) if (w.is_string()) qw.push_back(w.get<std::string>());
        if (qw.empty()) { err = "query_words required"; return {}; }
        if (transcribe_search_running()) { err = "search already running"; return {}; }
        transcribe_search_start(path, qw, buffer_sec);
        json res; res["status"] = "started"; return res;
    }

    if (method == "set_audio_path") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        state.audio_path = path;
        return json::object();
    }

    if (method == "get_media_info") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        MediaFileInfo mi = video_probe_file(path);
        if (!mi.error.empty()) { err = mi.error; return {}; }
        json r;
        r["duration"]    = mi.duration;
        r["width"]       = mi.width;
        r["height"]      = mi.height;
        r["fps"]         = mi.fps;
        r["has_video"]   = mi.has_video;
        r["has_audio"]   = mi.has_audio;
        r["video_codec"] = mi.video_codec;
        r["audio_codec"] = mi.audio_codec;
        r["sample_rate"] = mi.sample_rate;
        r["channels"]    = mi.channels;
        r["rotation"]    = mi.rotation;
        r["live_photo"]  = mi.live_photo;
        return r;
    }

    if (method == "list_dir") {
        namespace fs = std::filesystem;
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path required"; return {}; }
        std::string kind_filter = params.value("kind", std::string("all")); // all|media|video|audio|image
        bool recursive = params.value("recursive", false);

        std::error_code ec;
        fs::path dir(path);
        // Accept a file path too: list its containing folder. The harness usually
        // has a media file path (e.g. audio_path) and wants "the directory it's in".
        if (fs::is_regular_file(dir, ec)) dir = dir.parent_path();
        if (!fs::is_directory(dir, ec)) { err = "not a directory: " + dir.string(); return {}; }

        auto kind_of = [](std::string e) -> const char* {
            for (auto& c : e) c = (char)std::tolower((unsigned char)c);
            static const std::unordered_set<std::string> vid =
                {"mp4","mov","mkv","webm","avi","m4v","mpg","mpeg","wmv","flv","ts","m2ts"};
            static const std::unordered_set<std::string> aud =
                {"flac","wav","mp3","m4a","aac","ogg","opus","aiff","aif","wma","alac"};
            static const std::unordered_set<std::string> img =
                {"png","jpg","jpeg","gif","bmp","webp","tif","tiff","heic","heif","svg"};
            if (vid.count(e)) return "video";
            if (aud.count(e)) return "audio";
            if (img.count(e)) return "image";
            return "other";
        };
        auto want = [&](const std::string& k) {
            if (kind_filter == "all")   return true;
            if (kind_filter == "media") return k == "video" || k == "audio" || k == "image";
            return k == kind_filter;
        };

        std::vector<json> dirs, files;
        const size_t kCap = 1000;
        bool truncated = false;

        auto consider = [&](const fs::directory_entry& e) -> bool {
            if (dirs.size() + files.size() >= kCap) { truncated = true; return false; }
            std::error_code e2;
            std::string name = e.path().filename().string();
            if (name.empty() || name[0] == '.') return true;   // skip hidden/dotfiles
            if (e.is_directory(e2)) {
                json j; j["name"] = name; j["path"] = e.path().string();
                j["is_dir"] = true; j["kind"] = "dir";
                dirs.push_back(std::move(j));
                return true;
            }
            std::string ext = e.path().has_extension()
                ? e.path().extension().string().substr(1) : std::string();
            std::string k = kind_of(ext);
            if (!want(k)) return true;
            json j; j["name"] = name; j["path"] = e.path().string();
            j["is_dir"] = false; j["kind"] = k; j["ext"] = ext;
            uintmax_t sz = e.file_size(e2); if (!e2) j["size_bytes"] = (uint64_t)sz;
            files.push_back(std::move(j));
            return true;
        };

        if (recursive) {
            auto it = fs::recursive_directory_iterator(
                dir, fs::directory_options::skip_permission_denied, ec);
            for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it.depth() > 3) it.disable_recursion_pending();
                if (!consider(*it)) break;
            }
        } else {
            auto it = fs::directory_iterator(
                dir, fs::directory_options::skip_permission_denied, ec);
            for (; !ec && it != fs::directory_iterator(); it.increment(ec))
                if (!consider(*it)) break;
        }

        auto by_name = [](const json& a, const json& b) {
            return a.value("name", std::string()) < b.value("name", std::string());
        };
        std::sort(dirs.begin(),  dirs.end(),  by_name);
        std::sort(files.begin(), files.end(), by_name);

        json entries = json::array();
        for (auto& d : dirs)  entries.push_back(d);   // subfolders first, for navigation
        for (auto& f : files) entries.push_back(f);

        json r;
        r["dir"]     = dir.string();
        r["entries"] = entries;
        r["n_dirs"]  = (int)dirs.size();
        r["n_files"] = (int)files.size();
        if (truncated) r["truncated"] = true;
        return r;
    }

    // Canonical cache path in the shared cache dir (matches the pipeline writer).
    auto words_cache_path_for = [](const std::string& audio_path) -> std::filesystem::path {
        if (audio_path.empty()) return {};
        return cache_path(audio_path, "_words.json");
    };
    // Search cache (windowed find_and_add_clip). Fallback when the canonical
    // full-pipeline cache hasn't been produced yet.
    auto search_words_path_for = [](const std::string& audio_path) -> std::filesystem::path {
        if (audio_path.empty()) return {};
        return cache_path(audio_path, "_words_search.json");
    };

    if (method == "get_transcript") {
        json r;
        std::string ext_path = params.value("path", std::string());
        std::filesystem::path src;
        std::string provenance = "canonical";
        if (!ext_path.empty()) {
            src = words_cache_path_for(ext_path);
            if (!std::filesystem::exists(src)) {
                auto fallback = search_words_path_for(ext_path);
                if (std::filesystem::exists(fallback)) {
                    src        = fallback;
                    provenance = "search";
                }
            }
        }
        else if (!state.words_json_path.empty()) src = state.words_json_path;
        else { r["status"] = "idle"; return r; }

        if (!std::filesystem::exists(src)) { r["status"] = "idle"; return r; }
        std::ifstream f(src.string());
        if (!f.is_open()) { r["status"] = "idle"; return r; }
        try {
            json words = json::parse(f);
            r["status"]     = "ready";
            r["words"]      = words;
            r["path"]       = src.string();
            r["provenance"] = provenance;  // "canonical" or "search"
            // Which audio these words came from: "vocals" (MDX-Net stem, lyrics-
            // grade), "raw" (original mix / subtitles path), or "" (legacy cache).
            // Lets a lyrics request detect a raw cache and re-run on the vocals.
            r["source"]     = transcript_source(src.string());
        } catch (...) {
            r["status"]  = "error";
            r["message"] = "failed to parse words JSON";
        }
        return r;
    }

    if (method == "set_transcript") {
        if (!params.contains("words") || !params["words"].is_array()) {
            err = "words array required: [{word, start, end}, ...]"; return {};
        }
        if (state.audio_path.empty()) {
            err = "no audio source on project — add an audio clip first so the transcript has a target"; return {};
        }
        auto target = words_cache_path_for(state.audio_path);
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) { err = "failed to create cache dir: " + ec.message(); return {}; }

        json out = json::array();
        int skipped = 0;
        for (auto& w : params["words"]) {
            if (!w.contains("word") || !w.contains("start") || !w.contains("end")) {
                skipped++; continue;
            }
            json entry;
            entry["word"]  = w["word"].get<std::string>();
            entry["start"] = w["start"].get<float>();
            entry["end"]   = w["end"].get<float>();
            out.push_back(entry);
        }

        std::ofstream f(target.string());
        if (!f) { err = "failed to write " + target.string(); return {}; }
        f << out.dump(2);
        f.close();

        state.words_json_path = target.string();
        load_words_cache(state);

        json r;
        r["path"]    = target.string();
        r["count"]   = (int)state.words_cache.size();
        r["skipped"] = skipped;
        r["next_action_hint"] = "Custom transcript installed at " + target.string()
            + ". Call set_typography_preset(preset='flash'|'apple'|'spotify'|...) to lay lyric clips against it.";
        return r;
    }

    if (method == "shift_transcript") {
        if (state.audio_path.empty()) {
            err = "no audio source on project — add an audio clip first"; return {};
        }
        float offset      = params.value("offset", 0.f);
        float range_start = params.value("start", -std::numeric_limits<float>::infinity());
        float range_end   = params.value("end",    std::numeric_limits<float>::infinity());
        std::string sp    = params.value("source_path", std::string());

        std::filesystem::path src_cache;
        if (!sp.empty())                          src_cache = words_cache_path_for(sp);
        else if (!state.words_json_path.empty())  src_cache = state.words_json_path;

        if (src_cache.empty() || !std::filesystem::exists(src_cache)) {
            err = "source transcript not found"
                + std::string(src_cache.empty() ? "" : " at " + src_cache.string())
                + " — run trigger_pipeline first or pass source_path of a previously transcribed file";
            return {};
        }

        std::ifstream f(src_cache.string());
        json src_words;
        try { src_words = json::parse(f); }
        catch (...) { err = "failed to parse source transcript at " + src_cache.string(); return {}; }
        if (!src_words.is_array()) { err = "source transcript is not a JSON array"; return {}; }

        json out = json::array();
        for (auto& w : src_words) {
            if (!w.contains("start") || !w.contains("end") || !w.contains("word")) continue;
            float s = w["start"].get<float>();
            float e = w["end"].get<float>();
            // Range is in SOURCE-file time (pre-shift); keep words that overlap the range
            if (e < range_start || s > range_end) continue;
            json entry;
            entry["word"]  = w["word"].get<std::string>();
            entry["start"] = s + offset;
            entry["end"]   = e + offset;
            out.push_back(entry);
        }

        auto target = words_cache_path_for(state.audio_path);
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) { err = "failed to create cache dir: " + ec.message(); return {}; }

        std::ofstream wf(target.string());
        if (!wf) { err = "failed to write " + target.string(); return {}; }
        wf << out.dump(2);
        wf.close();

        state.words_json_path = target.string();
        load_words_cache(state);

        json r;
        r["path"]   = target.string();
        r["count"]  = (int)state.words_cache.size();
        r["source"] = src_cache.string();
        r["offset"] = offset;
        r["next_action_hint"] = "Transcript shifted/clipped and installed. Call set_typography_preset(preset='flash'|...) to lay lyric clips.";
        return r;
    }

    if (method == "save_project") {
        std::string path = params.value("path", state.project_path);
        if (path.empty()) { err = "no project path — provide 'path' param or save once from UI"; return {}; }
        if (!project_save(state, path)) { err = "project_save failed"; return {}; }
        mark_project_saved(state, path);
        state.project_path = path;   // exports default next to the .pms
        recent_projects_push(path);  // surface on the home/launcher page
        recovery_clear();            // saved → no stale crash-recovery slot
        json r; r["path"] = path;
        return r;
    }

    if (method == "collect_project") {
        std::string path = params.value("path", state.project_path);
        if (path.empty()) { err = "no project path — provide 'path' param"; return {}; }
        std::string e; int copied = 0;
        if (!collect_project(state, path, e, &copied)) { err = e; return {}; }
        recent_projects_push(path);
        recovery_clear();
        json r; r["path"] = path; r["copied"] = copied;
        return r;
    }

    if (method == "seek") {
        float t = params.value("time", 0.f);
        state.playhead = t;
        audio_seek(t);   // keep the audio master clock with the playhead
        return json::object();
    }

    if (method == "ui_input") {
        // steps: [{x, y, down?, up?}] — one consumed per UI frame. A drag is
        // move → down → N moves → up. Holding a position for a frame = a step
        // with the same x/y.
        if (!params.contains("steps") || !params["steps"].is_array()) {
            err = "ui_input needs steps: [{x,y,down?,up?}]"; return {};
        }
        for (auto& st : params["steps"]) {
            InputStep s;
            if (st.contains("x") && st.contains("y")) {
                s.x = st.value("x", 0.f); s.y = st.value("y", 0.f);
                s.has_pos = true;
            }
            if (st.value("down", false))     s.btn = 0;
            else if (st.value("up", false))  s.btn = 1;
            s.mouse  = st.value("right", false) ? 1 : 0;
            s.wheel = st.value("wheel", 0.f);
            g_input_steps.push_back(s);
        }
        json r; r["queued"] = (int)g_input_steps.size();
        return r;
    }

    if (method == "select_clip") {
        // Set the canvas selection (the clip whose transform handles show).
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (ci < 0) { state.selected_track = state.selected_clip = -1; return json::object(); }
        if (!check_clip(state, ti, ci, err)) return {};
        state.selected_track = ti;
        state.selected_clip  = ci;
        return json::object();
    }

    if (method == "get_timeline_geometry") {
        // Screen-px rects of clips, their FX disclosure triangles, and expanded
        // FX lanes from the last drawn frame — pairs with ui_input.
        const TLGeom& g = tl_geom();
        json r, ca = json::array(), la = json::array();
        for (auto& c : g.clips) {
            json j; j["track"]=c.track; j["clip"]=c.clip;
            j["x0"]=c.x0; j["y0"]=c.y0; j["x1"]=c.x1; j["y1"]=c.y1;
            j["has_fx"]=c.has_fx; j["expanded"]=c.expanded;
            j["disc_x"]=c.disc_cx; j["disc_y"]=c.disc_cy;
            ca.push_back(j);
        }
        for (auto& l : g.lanes) {
            json j; j["track"]=l.track; j["clip"]=l.clip; j["lane"]=l.idx;
            j["x0"]=l.x0; j["y0"]=l.y0; j["x1"]=l.x1; j["y1"]=l.y1;
            j["audio"]=l.audio;
            la.push_back(j);
        }
        r["clips"]=ca; r["lanes"]=la;
        return r;
    }

    if (method == "get_canvas_geometry") {
        // Transform-handle geometry from the last drawn frame (screen px) —
        // pairs with ui_input so agents can hit the handles deterministically.
        CanvasHandleGeom g = canvas_handle_geom();
        json r;
        r["valid"] = g.valid;
        if (g.valid) {
            r["bbox"]     = {g.bx0, g.by0, g.bx1, g.by1};
            r["rotate_knob"] = {g.rot_x, g.rot_y};
            r["center"]   = {g.cx, g.cy};
        }
        r["selected_track"] = state.selected_track;
        r["selected_clip"]  = state.selected_clip;
        if (state.selected_track >= 0 && state.selected_track < (int)state.tracks.size() &&
            state.selected_clip >= 0 &&
            state.selected_clip < (int)state.tracks[state.selected_track].clips.size()) {
            Clip& sc = state.tracks[state.selected_track].clips[state.selected_clip];
            r["rotation"] = sc.rotation;
            r["scale_x"]  = sc.scale_x;
            r["pos_x"]    = sc.pos_x;
            r["pos_y"]    = sc.pos_y;
        }
        r["pending_input_steps"] = (int)g_input_steps.size();
        return r;
    }

    if (method == "get_live_peaks") {
        // Debug: the live-recording waveform exactly as the timeline sees it.
        int n = params.value("n", 64);
        if (n < 1 || n > 4096) n = 64;
        std::vector<float> pk((size_t)n, 0.f);
        bool ok = recorder_live_peaks(n, pk.data());
        json r; r["active"] = ok;
        if (ok) r["peaks"] = pk;
        return r;
    }

    if (method == "decouple_fx_brick") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        if (!state.tracks[ti].clips[(size_t)ci].fx_coupled) {
            err = "clip is not a coupled FX brick"; return {};
        }
        // Lift onto a fresh track just below the content — clean movable brick.
        decouple_fx_to_new_track(state, ti, ci);
        return json::object();
    }

    // (Old global bus IPC — set_track_bus / set_bus / get_buses — removed with
    // the global bus system. Bus bricks are plain clips: add_clip(type="bus"),
    // set_clip_prop(volume=gain), placed on a track to group the tracks below.)

    if (method == "get_fx_segments") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        auto segs = collect_audio_fx_segments(state, ti, state.tracks[ti].clips[(size_t)ci]);
        json arr = json::array();
        for (auto& sg : segs) {
            json e; e["t0"] = sg.t0; e["t1"] = sg.t1;
            e["pitch_on"] = sg.fx.pitch_on; e["semitones"] = sg.fx.pitch_semitones;
            e["reverb_on"] = sg.fx.reverb_on; e["delay_on"] = sg.fx.delay_on;
            e["autotune_on"] = sg.fx.autotune_on;
            arr.push_back(e);
        }
        json r; r["segments"] = arr;
        // Coupling diagnostics for every FX brick on the track
        json bricks = json::array();
        for (int k = 0; k < (int)state.tracks[ti].clips.size(); ++k) {
            const Clip& bc = state.tracks[ti].clips[(size_t)k];
            if (bc.clip_type != ClipType::AudioMultiFX &&
                bc.clip_type != ClipType::MultiFX) continue;
            json b;
            b["index"]   = k;
            b["type"]    = clip_type_str(bc.clip_type);
            b["coupled"] = bc.fx_coupled;
            b["host_sid"] = bc.fx_host_sid;
            b["resolved_host"] = fx_coupled_host(state, ti, bc);
            json ents = json::array();
            for (auto& se : bc.fx_chain) {
                json e; e["fx_type"] = (int)se.fx_type;
                e["pitch_on"] = se.audio_fx.pitch_on;
                e["rel0"] = se.rel_start; e["rel1"] = se.rel_end;
                ents.push_back(e);
            }
            b["entries"] = ents;
            bricks.push_back(b);
        }
        r["bricks"] = bricks;
        return r;
    }

    if (method == "dump_face_input") {
        bool ok = face_track_dump_last("/tmp/face_input.ppm");
        json r; r["ok"] = ok;
        return r;
    }

    // Blink acceptance probe: per-frame table for a video take from the face
    // cache (built synchronously here): eyeOpen (geometric ratio), blendshape
    // blink (mean eyeBlinkL/R), unified blink = max(blend, 1-eyeOpen/baseline)
    // with the running high-percentile baseline. Returns
    // {frames: [{i, eye_open, blend_blink, blink, src_time}], n}. Blocking
    // (cache build + full track); call from the MCP layer, never the UI thread.
    if (method == "get_face_blink") {
        std::string path = params.value("path", "");
        int rot_q = params.value("rot_q", 0);
        if (path.empty()) { err = "path required"; return {}; }
        rot_q = ((rot_q % 4) + 4) % 4;
        if (!face_track_available()) {
            err = "face models not found (models/face/*.onnx)"; return {};
        }
        auto prog = [&](float q) {
            if (client_fd >= 0) send_progress(client_fd, req_id, q * 0.9f, "tracking");
        };
        if (!face_cache_ensure_sync(path, rot_q, prog)) {
            err = "face cache build failed for: " + path; return {};
        }
        int n = face_cache_frame_count(path, rot_q);
        if (n <= 0) { err = "face cache empty for: " + path; return {}; }
        FaceOpenBaseline base;
        json frames = json::array();
        for (int fi = 0; fi < n; ++fi) {
            FaceObs o;
            double st = 0.0;
            json f; f["i"] = fi;
            if (!face_cache_frame(path, rot_q, fi, o, &st)) {
                f["eye_open"] = 0.0; f["blend_blink"] = 0.0; f["blink"] = 0.0;
                f["src_time"] = st; f["face"] = false;
                frames.push_back(std::move(f));
                continue;
            }
            const float bb = o.has_blend
                ? 0.5f * (o.blend[FB_EYE_BLINK_L] + o.blend[FB_EYE_BLINK_R]) : 0.f;
            base.update(o.eye_open);
            f["eye_open"] = o.eye_open;
            f["blend_blink"] = bb;
            f["blink"] = face_blink_signal(bb, o.eye_open, base.baseline());
            f["src_time"] = st;
            f["face"] = true;
            frames.push_back(std::move(f));
        }
        json r; r["frames"] = std::move(frames); r["n"] = n;
        return r;
    }

    if (method == "get_face_track") {
        FaceObs obs;
        bool ok = face_track_latest(obs);
        json r;
        r["available"] = face_track_available();
        r["valid"]     = ok;
        {
            extern std::atomic<int> g_dbg_flip180, g_dbg_since_detect, g_dbg_detects;
            r["flip180"]      = g_dbg_flip180.load();
            r["since_detect"] = g_dbg_since_detect.load();
            r["detects"]      = g_dbg_detects.load();
        }
        if (ok) {
            r["score"] = obs.score;
            r["frame"] = {obs.w, obs.h};
            r["nose"]  = {obs.pts[1][0], obs.pts[1][1]};      // mesh nose tip
            r["chin"]  = {obs.pts[152][0], obs.pts[152][1]};  // mesh chin
            r["eye_open"] = obs.eye_open;  // geometric ratio (stable behind glasses)
            // Unified blink: max(blendshape, geometric). eye_blink stays the
            // raw blendshape mean for diagnostics; consumers use eye_blink_u.
            const float bb = obs.has_blend
                ? 0.5f * (obs.blend[FB_EYE_BLINK_L] + obs.blend[FB_EYE_BLINK_R])
                : 0.f;
            if (obs.has_blend) {
                r["jaw_open"]  = obs.blend[FB_JAW_OPEN];
                r["smile"]     = (obs.blend[FB_MOUTH_SMILE_L] +
                                  obs.blend[FB_MOUTH_SMILE_R]) * 0.5f;
                r["eye_blink"] = bb;
            }
            r["eye_blink_u"] = face_blink_of(obs);
            r["eyeA"]  = {obs.pts[468][0], obs.pts[468][1]};   // iris centers
            r["eyeB"]  = {obs.pts[473][0], obs.pts[473][1]};
            if (params.value("full", false)) {
                json pts = json::array();
                for (int k = 0; k < FT_NPTS; ++k)
                    pts.push_back({obs.pts[k][0], obs.pts[k][1]});
                r["pts"] = pts;
            }
        }
        // Mirror overlay debug: quad geometry + raw-frame landmarks exactly
        // as the doggy overlay consumes them (post rotation remap).
        MirrorDebugGeom mg = mirror_debug_geom();
        if (mg.valid) {
            json m;
            m["center"]  = {mg.cx, mg.cy};
            m["half"]    = {mg.hw, mg.hh};
            m["rot_deg"] = mg.rot_deg;
            m["cam"]     = {mg.cam_w, mg.cam_h};
            m["face_valid"] = mg.face_valid;
            if (mg.face_valid && params.value("full", false)) {
                json pts = json::array();
                for (int k = 0; k < FT_NPTS; ++k)
                    pts.push_back({mg.pts[k][0], mg.pts[k][1]});
                m["pts"] = pts;
            }
            r["mirror"] = m;
        }
        return r;
    }

    if (method == "debug_fx_tone") {
        // DSP self-test: 2 s of 440 Hz through process_audio_fx with the
        // given params; returns Goertzel powers so divergence between the
        // collection layer and the DSP layer is attributable in one call.
        AudioFX fx;
        fx.pitch_on        = true;
        fx.pitch_semitones = params.value("semitones", 12.f);
        const int sr = 44100, n = sr * 2;
        std::vector<float> raw((size_t)n * 2);
        for (int i = 0; i < n; ++i) {
            float v = 0.5f * sinf(2.f * 3.14159265f * 440.f * (float)i / sr);
            raw[(size_t)i*2] = raw[(size_t)i*2+1] = v;
        }
        std::vector<float> proc = process_audio_fx(raw, fx, (float)sr);
        auto goertzel = [&](const std::vector<float>& b, float freq) {
            double k = 2.0 * 3.14159265358979 * freq / sr, s0, s1 = 0, s2 = 0;
            for (size_t i = b.size()/2; i + 1 < b.size(); i += 2) {
                s0 = b[i] + 2.0*cos(k)*s1 - s2; s2 = s1; s1 = s0;
            }
            return s1*s1 + s2*s2 - 2.0*cos(k)*s1*s2;
        };
        json r;
        r["in_440"]   = goertzel(raw, 440.f);
        r["out_440"]  = goertzel(proc, 440.f);
        r["out_880"]  = goertzel(proc, 880.f);
        return r;
    }

    if (method == "set_monitor") {
        // Live mic monitoring controls — parity with the record panel's
        // "Hear yourself" / "Hear effects" / gate toggles.
        bool on = params.value("on", true);
        if (on && !audio_capture_start()) { err = "mic open failed"; return {}; }
        audio_monitor_set(on);
        if (params.contains("hear_fx"))
            audio_monitor_fx_set(params.value("hear_fx", false));
        if (params.contains("gate"))
            audio_gate_set(params.value("gate", true));
        if (!on && !recorder_active()) audio_capture_stop();
        return json::object();
    }

    if (method == "get_audio_perf") {
        // Low-latency duplex (performance mode) health — see audio.h.
        json r;
        r["perf_mode"]     = audio_perf_mode();
        r["xruns"]         = audio_perf_xruns();
        r["out_latency_s"] = audio_latency();
        r["in_latency_s"]  = audio_capture_latency();
        r["monitor"]       = audio_monitor_get();
        r["gate"]          = audio_gate_get();
        r["hear_fx"]       = audio_monitor_fx_get();
        r["chain_active"]  = audio_monitor_chain_active();
        // External capture injection (audio_capture_push / pms_submit_mic_block):
        // post-resample frames accepted into / rejected by the injected ring.
        r["capture_injected_frames"] = audio_capture_injected_frames();
        r["capture_dropped_frames"]  = audio_capture_dropped_frames();
        return r;
    }

    if (method == "set_virtual_mic") {
        bool on = params.value("on", true);
        if (!audio_vmic_set(on)) {
            err = "virtual mic unavailable — needs PipeWire (build flag HAVE_PIPEWIRE + a running PipeWire session)";
            return {};
        }
        return {{"on", audio_vmic_get()}};
    }

    if (method == "set_camera_monitor") {
        bool on = params.value("on", true);
        vrecorder_monitor_set(on);
        json r; r["monitor"] = vrecorder_monitor_get();
        return r;
    }

    if (method == "vrecord_start") {
        int ti = params.value("track", -1);
        int ci = params.value("clip", -1);
        if (!vrecorder_start(state, ti, ci)) { err = "vrecord_start failed (not a camera brick / too short / capture failed)"; return {}; }
        json r; r["status"] = "recording";
        r["test_pattern"] = vrecorder_using_test_pattern();
        return r;
    }
    if (method == "vrecord_stop") {
        vrecorder_stop(state);
        json r; r["takes"] = vrecorder_take_count();
        return r;
    }
    if (method == "capture_photo") {
        int ti = params.value("track", -1);
        int ci = params.value("clip", -1);
        bool ok = vrecorder_capture_photo(state, ti, ci);
        json r;
        r["captured"]     = ok;
        r["warming"]      = !ok && vrecorder_error().empty() == false;
        r["test_pattern"] = vrecorder_using_test_pattern();
        if (ok && ti >= 0 && ti < (int)state.tracks.size() &&
            ci >= 0 && ci < (int)state.tracks[ti].clips.size())
            r["take"] = state.tracks[ti].clips[ci].text;
        if (!ok && !vrecorder_error().empty()) r["message"] = vrecorder_error();
        return r;
    }

    if (method == "play") {
        // Mirror toggle_play: without audio_play() the audio engine never
        // started for agent-driven playback (playhead ran on the wall-clock
        // fallback, output stream stayed corked).
        if (!state.playing) {
            state.playing = true;
            state.play_start_wall = std::chrono::steady_clock::now();
            state.play_start_pos  = state.playhead;
            audio_seek(state.playhead);
            audio_play();
        }
        return json::object();
    }

    if (method == "pause") {
        state.playing = false;
        audio_pause();
        return json::object();
    }

    if (method == "set_live_fx") {
        // Store the ordered render-time FX stack; the Metal backend parses it each
        // frame via pms_render (platform-agnostic here — no Metal call).
        bool has = params.contains("fx") && params["fx"].is_array();
        state.live_fx_json = has ? params["fx"].dump() : std::string();
        return json{{"ok", true}, {"count", has ? params["fx"].size() : 0}};
    }

    if (method == "list_body_fx") {
        // The BodyFXInfo table (body_fx.h) as a manifest: names/taglines/
        // categories/param defs only — frag_body (GLSL) and accent (ImU32)
        // are renderer/UI internals and are deliberately not exposed.
        auto slug = [](const char* label) {
            std::string s;
            for (const char* p = label; *p; ++p) {
                char c = *p;
                if (c >= 'A' && c <= 'Z') s.push_back((char)(c - 'A' + 'a'));
                else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                    s.push_back(c);
                else if (!s.empty() && s.back() != '_') s.push_back('_');
            }
            while (!s.empty() && s.back() == '_') s.pop_back();
            return s;
        };
        json effects = json::array();
        const BodyFXInfo* infos = body_fx_info_list();
        int n = body_fx_info_count();
        for (int i = 0; i < n; ++i) {
            const BodyFXInfo& fx = infos[i];
            json ps = json::array();
            for (int pi = 0; pi < fx.n_params && pi < 4; ++pi) {
                const BodyFXParamDef& pd = fx.params[pi];
                ps.push_back({{"name", slug(pd.label)}, {"label", pd.label},
                              {"min", pd.min_val}, {"max", pd.max_val},
                              {"default", pd.default_val}});
            }
            effects.push_back({{"name", fx.name}, {"tagline", fx.tagline},
                               {"category", fx.category}, {"params", ps}});
        }
        json r; r["effects"] = effects;
        return r;
    }

    if (method == "fx_debug") {          // FX-runner state (manifest/stack/pso) — iOS only
#ifdef __APPLE__
        return json::parse(metal_render_fx_debug());
#else
        return json::object();
#endif
    }

    if (method == "clear_layer_frames") {   // record mode: un-shadow the camera path
#ifdef __APPLE__
        metal_render_clear_layers();
#endif
        return json{{"ok", true}};
    }

    if (method == "face_overlay") {     // debug landmark overlay toggle
        g_face_overlay = params.value("on", false);
        return json{{"ok", true}, {"on", g_face_overlay}};
    }

    // ── Makeup looks (docs/MAKEUP.md) ─────────────────────────────────────────
    if (method == "makeup_schema") return makeup::schema_json();
    if (method == "makeup_list") {
        json looks = json::array();
        for (const makeup::LookInfo& l : makeup::list())
            looks.push_back({{"id", l.id}, {"name", l.name}, {"builtin", l.builtin}, {"dirty", l.dirty},
                             {"tags", l.tags}, {"swatches", l.swatches}});
        return json{{"looks", std::move(looks)}};
    }
    if (method == "makeup_get") {
        const std::string id = params.value("id", "");
        json look;
        if (!makeup::get(id, look)) { err = "no look with id " + id; return {}; }
        return json{{"id", id}, {"look", std::move(look)}, {"revision", makeup::revision(id)}};
    }
    if (method == "makeup_patch" || method == "makeup_put") {
        const bool whole = method == "makeup_put";
        const std::string id = params.value("id", "");
        const char* key = whole ? "look" : "patch";
        if (!params.contains(key)) { err = std::string(key) + " is required"; return {}; }
        if (!(whole ? makeup::put(id, params[key], &err) : makeup::patch(id, params[key], &err))) return {};
        return json{{"revision", makeup::revision(id)}};
    }
    if (method == "makeup_revert") {
        const std::string id = params.value("id", "");
        if (!makeup::revert(id)) { err = "no look with id " + id; return {}; }
        return json{{"revision", makeup::revision(id)}};
    }
    if (method == "makeup_save") {
        const std::string id = makeup::save(params.value("id", ""), params.value("name", ""), &err);
        if (id.empty()) return {};
        return json{{"id", id}};
    }
    if (method == "makeup_rename") {
        const std::string id = params.value("id", "");
        if (!makeup::rename(id, params.value("name", ""))) {
            err = "cannot rename " + id + ": only your own looks, to a name of 1 to 80 characters";
            return {};
        }
        return json::object();
    }
    if (method == "makeup_delete") {
        const std::string id = params.value("id", "");
        if (!makeup::remove(id)) { err = "cannot delete " + id + ": only your own looks can be deleted"; return {}; }
        return json::object();
    }
    if (method == "makeup_picture") {       // where the live face is, 0..1 of the frame
        static ARKitFace3D face;
        json out = json::object();
        if (!arkit_face3d_take(&face) || face.w <= 0 || face.h <= 0) return out;
        for (const char* part : {"face", "eyes", "lips", "cheeks"}) {
            makeup::PictureBox b;
            if (makeup::picture_box(face, part, b))
                out[part] = {b.x0 / (float)face.w, b.y0 / (float)face.h, b.x1 / (float)face.w, b.y1 / (float)face.h};
        }
        return out;
    }
    if (method == "makeup_card") {          // look card from the live camera; ends with a makeup_card event
#ifdef __APPLE__
        const std::string id = params.value("id", ""), path = params.value("path", "");
        json look;
        if (!makeup::get(id, look)) { err = "no look with id " + id; return {}; }
        if (path.empty()) { err = "path is required"; return {}; }
        const char* why = "";
        if (!metal_render_makeup_card(id, params.value("amount", 1.f), params.value("size", 256), path, &why)) {
            err = why;
            return {};
        }
        return json{{"queued", true}};
#else
        err = "makeup_card needs the live camera of the iOS app";
        return {};
#endif
    }
    if (method == "makeup_import") {
        std::string text = params.value("text", "");
        const std::string path = params.value("path", "");
        if (text.empty()) {
            std::ifstream in(path, std::ios::binary);
            if (!in) { err = path.empty() ? "path or text is required" : "cannot read " + path; return {}; }
            text.assign(std::istreambuf_iterator<char>(in), {});
        }
        const std::string id = makeup::import_look(text, &err);
        if (id.empty()) return {};
        return json{{"id", id}};
    }
    if (method == "makeup_export") {
        const std::string id = params.value("id", ""), path = params.value("path", "");
        json look;
        if (!makeup::get(id, look)) { err = "no look with id " + id; return {}; }
        std::ofstream out(path, std::ios::trunc);
        out << look.dump(2) << "\n";
        out.close();
        if (!out) { err = "cannot write " + path; return {}; }
        return json{{"path", path}};
    }
    // The desktop studio around them: what is on screen, playback, the phone.
    if (method == "makeup_studio" || method == "makeup_studio_set" || method == "makeup_studio_undo" ||
        method == "makeup_studio_redo" || method == "makeup_studio_link" || method == "makeup_studio_snapshot") {
        if (!g_makeup_studio) { err = "the makeup studio needs the desktop app"; return {}; }
        return g_makeup_studio(method, params, err);
    }

    if (method == "face_debug") {           // tracker status for the record UI / tests
        extern std::atomic<int> g_dbg_cycle_us, g_dbg_lmk_us, g_dbg_read_age_us;
        FaceObs faces[4];
        int n = face_track_latest_all(faces, 4);
        json j;
        j["models_present"] = face_track_available();
        j["n_faces"]        = n;
        j["valid"]          = n > 0;
        j["score"]          = n > 0 ? faces[0].score : 0.f;
        j["has_blend"]      = n > 0 && faces[0].has_blend;
        j["eye_open"]       = n > 0 ? faces[0].eye_open : 0.f;
        j["eye_blink_u"]    = n > 0 ? face_blink_of(faces[0]) : 0.f;
        j["frame_w"]        = n > 0 ? faces[0].w : 0;
        j["frame_h"]        = n > 0 ? faces[0].h : 0;
        // Latency budget, observable on device (µs → ms).
        j["worker_cycle_ms"] = g_dbg_cycle_us.load() / 1000.0;
        j["landmark_ms"]     = g_dbg_lmk_us.load() / 1000.0;
        j["read_age_ms"]     = g_dbg_read_age_us.load() / 1000.0;
        // Opt-in landmark dump (478 xy pairs in frame pixels) for alignment
        // QA overlays.
        if (params.value("pts", false) && n > 0) {
            json pts = json::array();
            for (int i = 0; i < FT_NPTS; ++i)
                pts.push_back({faces[0].pts[i][0], faces[0].pts[i][1]});
            j["pts"] = std::move(pts);
        }
        return j;
    }

    if (method == "validate_glsl") {
        std::string glsl = params.value("glsl", "");
        std::vector<RuntimeFXParam> ps;
        if (params.contains("params") && params["params"].is_array()) {
            for (auto& p : params["params"]) {
                RuntimeFXParam fp;
                fp.name        = p.value("name",    "p");
                fp.label       = p.value("label",   fp.name);
                fp.min_val     = p.value("min",     0.f);
                fp.max_val     = p.value("max",     1.f);
                fp.default_val = p.value("default", 0.f);
                ps.push_back(fp);
            }
        }
        std::string compile_err = runtime_fx_validate(glsl, ps);
        json r;
        r["ok"] = compile_err.empty();
        if (!compile_err.empty()) r["error"] = compile_err;
        return r;
    }

    // ── Batch control ─────────────────────────────────────────────────────────
    if (method == "begin_batch") {
        if (g_in_batch) { err = "already in a batch"; return {}; }
        g_in_batch    = true;
        g_batch_label = params.value("label", "Agent: edit");
        g_batch_state = &state;
        batch_snapshot_capture(state);   // abort_batch rolls back to here
        state.agent_active = true;
        state.agent_msg    = g_batch_label;
        return json::object();
    }

    if (method == "end_batch") {
        if (!g_in_batch) { err = "not in a batch"; return {}; }
        history_push(state, g_batch_label);
        g_in_batch           = false;
        g_auto_batched       = false;
        g_batch_has_snapshot = false;
        g_batch_label.clear();
        g_batch_state        = nullptr;
        state.agent_active   = false;
        state.agent_msg.clear();
        json r;
        r["duration"]         = state.duration;
        r["project_path"]     = state.project_path;
        r["transcript_ready"] = !state.words_json_path.empty() &&
                                (bool)std::ifstream(state.words_json_path);
        return r;
    }

    if (method == "abort_batch") {
        // Compound-edit failure recovery: roll the state back to the snapshot
        // captured at begin_batch and drop the batch WITHOUT pushing history —
        // as if the batch never happened. Lenient when no batch is open (the
        // failure being recovered from may have been begin_batch itself).
        json r;
        if (!g_in_batch) { r["aborted"] = false; return r; }
        if (g_batch_has_snapshot && g_batch_state == &state)
            batch_snapshot_restore(state);
        g_in_batch           = false;
        g_auto_batched       = false;
        g_batch_has_snapshot = false;
        g_batch_label.clear();
        g_batch_state        = nullptr;
        state.agent_active   = false;
        state.agent_msg.clear();
        r["aborted"] = true;
        return r;
    }

    // ── Snapshot (GL-thread flag — fulfilled by draw_preview) ─────────────────
    // Lightweight UI presence for server-side jobs (e.g. the MCP server's
    // activity scan): refreshes the agent pill with a progress message each
    // call; {"done": true} clears it. No batching, no history — the canvas
    // auto-timeout still reaps a stale flag if the job dies mid-run.
    if (method == "agent_status") {
        if (params.value("done", false)) {
            state.agent_active = false;
            state.agent_msg.clear();
        } else {
            state.agent_active = true;
            state.agent_msg    = params.value("msg", "working…");
        }
        return json::object();
    }

    // ── In-app agent debug surface (AGENT_HARNESS.md) ────────────────────────
    // Not exposed as MCP tools; used to drive/inspect the embedded agent
    // headlessly (tests, debugging). agent_send opens the panel so the
    // activity is visible in the UI.
    if (method == "agent_send") {
        std::string text = params.value("text", "");
        if (text.empty()) { err = "text required"; return {}; }
        if (agent_running()) { err = "agent is already running a turn"; return {}; }
        state.agent_panel_open = true;
        state.terminal_open    = false;  // bottom strip is single-occupancy
        agent_send(text);
        return json::object();
    }

    if (method == "agent_chat_state") {
        json rows = json::array();
        for (auto& r : agent_rows_snapshot()) {
            const char* role =
                r.role == AgentRole::User      ? "user"      :
                r.role == AgentRole::Assistant ? "assistant" :
                r.role == AgentRole::Tool      ? "tool"      :
                r.role == AgentRole::Error     ? "error"     :
                r.role == AgentRole::Image     ? "image"     : "info";
            rows.push_back({{"role", role}, {"text", r.text},
                            {"streaming", r.streaming}});
        }
        return json{{"running", agent_running()}, {"rows", rows}};
    }

    if (method == "take_snapshot") {
        if (params.contains("time"))
            state.playhead = params["time"].get<float>();
        state.snapshot_done      = false;
        state.snapshot_done_path.clear();
        state.snapshot_done_err.clear();
        // "ui" rides the canvas-capture path but grabs the whole window
        // backbuffer — timeline, panels, everything the user is looking at.
        std::string snap_src = params.value("source", "render");
        state.snapshot_source_canvas = (snap_src == "canvas" || snap_src == "ui");
        state.snapshot_source_ui     = (snap_src == "ui");
        state.snapshot_request   = true;
        return json::object();
    }

    if (method == "get_snapshot_status") {
        json r;
        r["done"] = state.snapshot_done;
        if (state.snapshot_done) {
            if (state.snapshot_done_err.empty())
                r["path"] = state.snapshot_done_path;
            else
                r["error"] = state.snapshot_done_err;
        }
        return r;
    }

    // ── Undo / redo ───────────────────────────────────────────────────────────
    if (method == "undo") {
        if (!history_can_undo()) { err = "nothing to undo"; return {}; }
        history_undo(state);
        // history_pos changes on every real step, so repeated undo returns a
        // distinct result — without it, undoing clip-detail edits leaves the slim
        // state identical and the harness repetition guard reads it as no-progress.
        json r = state_to_json_slim(state);
        r["history_pos"] = history_pos();
        return r;
    }

    if (method == "redo") {
        if (!history_can_redo()) { err = "nothing to redo"; return {}; }
        history_redo(state);
        json r = state_to_json_slim(state);
        r["history_pos"] = history_pos();
        return r;
    }

    // ── Background removal / BodyFX mask processing ───────────────────────────
    if (method == "start_body_fx_process") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        const Clip& brick = state.tracks[ti].clips[ci];
        if (brick.clip_type != ClipType::BodyFX) { err = "clip is not a body_fx brick"; return {}; }
        int vci = -1;
        for (int vi = 0; vi < (int)state.tracks[ti].clips.size(); ++vi) {
            const Clip& vc = state.tracks[ti].clips[vi];
            if (vc.clip_type != ClipType::Video) continue;
            if (vc.end <= brick.start || vc.start >= brick.end) continue;
            vci = vi;
            break;
        }
        if (vci < 0) { err = "no video clip found on the same track overlapping the brick"; return {}; }
        // Pre-check proxy: body_fx masks need the same proxy frames bg_remove
        // does. Fail synchronously when the proxy isn't ready instead of
        // parking the clip in WaitingForProxy and spinning the wait loop.
        const Clip& vc_pre = state.tracks[ti].clips[vci];
        if (vc_pre.text.empty() || !proxy_is_ready(vc_pre.text)) {
            err = "video proxy not ready yet — body_fx masks require the MJPEG "
                  "proxy on disk; wait for it to finish generating, then retry";
            return {};
        }
        Clip& vc_mut = state.tracks[ti].clips[vci];
        if (vc_mut.bg_remove_status == BgRemoveStatus::Idle ||
            vc_mut.bg_remove_status == BgRemoveStatus::Error)
            bg_remove_start(state, ti, vci);
        if (client_fd < 0) {
            json r; r["video_track"] = ti; r["video_clip"] = vci; return r;
        }
        fd_mark_busy(client_fd);
        Clip* clip_ptr = &state.tracks[ti].clips[vci];
        int vti = ti;
        std::thread([client_fd, req_id, clip_ptr, vti, vci]() {
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                float           prog = clip_ptr->bg_remove_progress;
                BgRemoveStatus  st   = clip_ptr->bg_remove_status;
                send_progress(client_fd, req_id, prog, "");
                if (st == BgRemoveStatus::Ready || st == BgRemoveStatus::Error) {
                    json r;
                    r["status"]      = (st == BgRemoveStatus::Ready) ? "ready" : "error";
                    r["progress"]    = prog;
                    r["error"]       = clip_ptr->bg_remove_error;
                    r["video_track"] = vti;
                    r["video_clip"]  = vci;
                    send_ok_id(client_fd, req_id, r);
                    agent_done();
                    fd_mark_free(client_fd);
                    return;
                }
            }
        }).detach();
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    if (method == "start_bg_remove") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        const Clip& cl_pre = state.tracks[ti].clips[ci];
        // Camera bricks count: a selected take mirrors its path into `text`,
        // so the mask pipeline reads it like any video clip.
        if (!clip_is_videolike_type(cl_pre.clip_type) || cl_pre.text.empty()) {
            err = "clip is not a video clip (or camera brick with a take)"; return {};
        }
        // Refuse fast when the MJPEG proxy isn't on disk yet — the bg_remove
        // mask pipeline reads frames from the proxy, so without it we'd
        // silently park the clip in WaitingForProxy and the caller's wait loop
        // would spin until proxy generation eventually finishes. Make it an
        // explicit, actionable error so the agent can poll get_pipeline_status
        // / proxy progress and retry.
        if (!proxy_is_ready(cl_pre.text)) {
            err = "video proxy not ready yet — bg_remove requires the MJPEG "
                  "proxy on disk; wait for it to finish generating, then retry";
            return {};
        }
        bg_remove_start(state, ti, ci);
        if (client_fd < 0) { return json::object(); }
        fd_mark_busy(client_fd);
        Clip* clip_ptr = &state.tracks[ti].clips[ci];
        std::thread([client_fd, req_id, clip_ptr]() {
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                float           prog = clip_ptr->bg_remove_progress;
                BgRemoveStatus  st   = clip_ptr->bg_remove_status;
                send_progress(client_fd, req_id, prog, "");
                if (st == BgRemoveStatus::Ready || st == BgRemoveStatus::Error) {
                    json r;
                    r["status"]   = (st == BgRemoveStatus::Ready) ? "ready" : "error";
                    r["progress"] = prog;
                    r["error"]    = clip_ptr->bg_remove_error;
                    send_ok_id(client_fd, req_id, r);
                    agent_done();
                    fd_mark_free(client_fd);
                    return;
                }
            }
        }).detach();
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    if (method == "get_bg_remove_status") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        const Clip& cl = state.tracks[ti].clips[ci];
        json r;
        std::string st;
        switch (cl.bg_remove_status) {
            case BgRemoveStatus::Idle:             st = "idle";              break;
            case BgRemoveStatus::WaitingForProxy:  st = "waiting_for_proxy"; break;
            case BgRemoveStatus::Processing:       st = "processing";        break;
            case BgRemoveStatus::Ready:            st = "ready";             break;
            case BgRemoveStatus::Error:            st = "error";             break;
        }
        r["status"]   = st;
        r["progress"] = cl.bg_remove_progress;
        r["error"]    = cl.bg_remove_error;
        return r;
    }

    // ── Read-only getters that used to live below the auto-batch line: that
    // made the auto-batcher swallow their real payload (replaced by a full
    // state dump) and push a phantom history entry per call.
    if (method == "get_markers") {
        json arr = json::array();
        for (int mi = 0; mi < (int)state.markers.size(); ++mi) {
            const auto& m = state.markers[mi];
            char hex[12];
            snprintf(hex, sizeof(hex), "#%06X", m.color & 0x00FFFFFFu);
            json mj;
            mj["index"] = mi;
            mj["time"]  = m.time;
            mj["label"] = m.label;
            mj["color"] = hex;
            arr.push_back(mj);
        }
        json r; r["markers"] = arr;
        return r;
    }

    if (method == "get_shape_style") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        float t = params.value("t", state.playhead);
        ShapeStyle s = cl.eval_style(t);
        json r;
        r["t"] = t;
        auto put4 = [](const float* c) { return json::array({c[0], c[1], c[2], c[3]}); };
        r["fill_col"]       = put4(s.fill_col);
        r["fill_on"]        = s.fill_on;
        r["stroke_col"]     = put4(s.stroke_col);
        r["stroke_on"]      = s.stroke_on;
        r["stroke_width"]   = s.stroke_width;
        r["grad_mode"]      = s.grad_mode;
        r["grad_col2"]      = put4(s.grad_col2);
        r["grad_angle"]     = s.grad_angle;
        r["glow_col"]       = put4(s.glow_col);
        r["glow_on"]        = s.glow_on;
        r["glow_radius"]    = s.glow_radius;
        r["glow_intensity"] = s.glow_intensity;
        r["mirror_fold"]    = (int)lroundf(cl.eval_prop("shape_mirror_fold", t));
        r["mirror_reflect"] = cl.eval_prop("shape_mirror_reflect", t) >= 0.5f;
        json ckc = json::object();
        for (auto& [prop, ct] : cl.shape_color_tracks)
            ckc[prop] = (int)ct.keys.size();
        r["color_key_counts"] = std::move(ckc);
        return r;
    }

    if (method == "get_shape_path") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        float t = params.value("t", state.playhead);
        ShapePath path = cl.eval_path(t);
        json pts = json::array();
        for (auto& p : path.pts)
            pts.push_back({{"x", p.x}, {"y", p.y}, {"w", p.width}});
        json r;
        r["closed"] = path.closed;
        r["points"] = pts;
        r["key_count"] = (int)cl.shape_path_keys.keys.size();
        return r;
    }

    if (method == "get_stills") {
        if (!params.contains("paths") || !params["paths"].is_array()) {
            err = "paths array required"; return {};
        }
        std::vector<std::string> paths;
        for (auto& p : params["paths"]) paths.push_back(p.get<std::string>());
        if (client_fd < 0) { return json::object(); }
        fd_mark_busy(client_fd);
        std::thread([paths, client_fd, req_id]() {
            json stills = json::array();
            for (const auto& p : paths) {
                proxy_ensure_still(p);
                json entry;
                entry["path"]  = p;
                entry["still"] = proxy_still_path(p);
                entry["ok"]    = std::filesystem::exists(proxy_still_path(p));
                stills.push_back(std::move(entry));
            }
            json r; r["stills"] = stills;
            send_ok_id(client_fd, req_id, r);
            agent_done();
            fd_mark_free(client_fd);
        }).detach();
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    // ── Skin segmentation: selfie_multiclass_256x256 per-class confidence ───
    // segment_image {path, out_dir}: writes out_dir/{background,hair,
    // body_skin,face_skin,clothes,others}.png — single-channel 8-bit PNGs
    // where the value is the softmax confidence (0..255) of that class, NOT
    // a hard argmax mask — at the source image's display resolution. Returns
    // {width, height, classes: {name: path}}. Async with progress (ORT run +
    // per-class upsample/write); the MCP `segment_image` tool documents the
    // same contract. Read-only w.r.t. project state: placed before the
    // auto-batch line so it never opens an undo step.
    if (method == "segment_image") {
        std::string path = params.value("path", "");
        std::string out_dir = params.value("out_dir", "");
        if (path.empty()) { err = "path required"; return {}; }
        if (out_dir.empty()) { err = "out_dir required"; return {}; }
        if (!skin_segment_available()) {
            err = "skin model not found (models/selfie_multiclass_256x256.onnx)"; return {};
        }
        if (client_fd < 0) {
            std::array<std::string, SKIN_NCLASSES> outs;
            int sw = 0, sh = 0;
            std::string serr;
            if (!skin_segment_image(path, out_dir, outs, sw, sh, nullptr, &serr)) {
                err = serr; return {};
            }
            json r, classes = json::object();
            for (int k = 0; k < SKIN_NCLASSES; ++k)
                classes[SKIN_CLASS_NAMES[k]] = outs[(size_t)k];
            r["width"] = sw; r["height"] = sh; r["classes"] = std::move(classes);
            return r;
        }
        fd_mark_busy(client_fd);
        std::thread([path, out_dir, client_fd, req_id]() {
            std::array<std::string, SKIN_NCLASSES> outs;
            int sw = 0, sh = 0;
            std::string serr;
            auto prog = [&](float p) { send_progress(client_fd, req_id, p, ""); };
            bool ok = skin_segment_image(path, out_dir, outs, sw, sh, prog, &serr);
            if (!ok) {
                send_err_id(client_fd, req_id, serr);
            } else {
                json r, classes = json::object();
                for (int k = 0; k < SKIN_NCLASSES; ++k)
                    classes[SKIN_CLASS_NAMES[k]] = outs[(size_t)k];
                r["width"] = sw; r["height"] = sh; r["classes"] = std::move(classes);
                send_ok_id(client_fd, req_id, r);
            }
            agent_done();
            fd_mark_free(client_fd);
        }).detach();
        json sentinel; sentinel["__async"] = true; return sentinel;
    }

    // ── Editing: auto-batch single mutations if not already in a batch ────────
    if (!g_in_batch) {
        g_in_batch     = true;
        g_auto_batched = true;
        g_batch_label  = action_label(method);
        g_batch_state  = &state;
    }

    if (method == "move_clip") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        float dur = cl.end - cl.start;
        if (clip_is_fx(cl) &&
            fx_overlap_on_track(state, ti, start, start + dur, ci, err))
            return {};
        if (row_overlap_on_track(state, ti, cl.clip_type, start, start + dur, ci, err))
            return {};
        cl.start = start;
        cl.end   = start + dur;
        return json::object();
    }

    if (method == "trim_clip") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        {
            float ns = params.contains("start")
                ? snap_to_frame(params["start"].get<float>(), state.fps) : cl.start;
            float ne = params.contains("end")
                ? snap_end_to_frame(params["end"].get<float>(), state.fps) : cl.end;
            if (clip_is_fx(cl) && fx_overlap_on_track(state, ti, ns, ne, ci, err))
                return {};
            if (row_overlap_on_track(state, ti, cl.clip_type, ns, ne, ci, err))
                return {};
        }
        float old_start = cl.start;
        if (params.contains("start")) {
            float ns = snap_to_frame(params["start"].get<float>(), state.fps);
            float delta = ns - old_start;
            // in_point is in source seconds — scale the timeline delta by
            // speed (this used to skip that, desyncing trims of retimed
            // clips), and shift keyframes so they stay put on the timeline.
            cl.in_point = fmaxf(0.f, cl.in_point + delta * fmaxf(0.01f, cl.speed));
            clip_keys_shift(cl, -delta);
            cl.start = ns;
        }
        if (params.contains("end")) cl.end = snap_end_to_frame(params["end"].get<float>(), state.fps);
        return json::object();
    }

    if (method == "split_clip") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};

        // Scalar 'time' or array 'times' — agents making a multi-cut edit get
        // all the cuts in one call instead of burning a model round per cut.
        std::vector<float> times;
        if (params.contains("times") && params["times"].is_array())
            for (auto& v : params["times"])
                if (v.is_number()) times.push_back(v.get<float>());
        if (params.contains("time") && params["time"].is_number())
            times.push_back(params["time"].get<float>());
        if (times.empty()) { err = "missing 'time' or 'times'"; return {}; }
        std::sort(times.begin(), times.end());
        times.erase(std::unique(times.begin(), times.end(),
                                [](float a, float b) { return fabsf(a - b) < 1e-4f; }),
                    times.end());
        // Validate everything against the original bounds before touching the
        // track, so a bad entry can't leave a half-applied multi-split.
        {
            const Clip& cl = state.tracks[ti].clips[ci];
            for (float t : times)
                if (t <= cl.start || t >= cl.end) {
                    char buf[96];
                    snprintf(buf, sizeof(buf),
                             "split time %.3f outside clip range %.3f-%.3f",
                             t, cl.start, cl.end);
                    err = buf;
                    return {};
                }
        }

        // clip_split_at also scales in_point by speed (this path used to forget
        // that, desyncing splits of retimed clips) and remaps keyframe tracks.
        // Split right-to-left so the remaining cut points stay inside clip ci.
        for (int k = (int)times.size() - 1; k >= 0; --k) {
            Clip right = clip_split_at(state.tracks[ti].clips[ci], times[k]);
            state.tracks[ti].clips.insert(
                state.tracks[ti].clips.begin() + ci + 1, std::move(right));
        }
        json r;
        r["left_clip"]  = ci;
        r["right_clip"] = ci + 1;
        if (times.size() > 1) {
            json idx = json::array();
            for (size_t k = 0; k <= times.size(); ++k) idx.push_back(ci + (int)k);
            r["clips"] = idx;  // every piece, leftmost first
        }
        return r;
    }

    if (method == "delete_clip") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        state.tracks[ti].clips.erase(state.tracks[ti].clips.begin() + ci);
        if (state.selected_track == ti && state.selected_clip == ci)
            state.selected_clip = -1;
        // Changing result (remaining count) so deleting clips one-by-one by index
        // doesn't trip the harness repetition guard — see delete_track.
        json r; r["deleted_clip"] = ci;
        r["clips_remaining"] = (int)state.tracks[ti].clips.size();
        return r;
    }

    if (method == "add_clip") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        if (is_group_head(state.tracks[ti])) { err = "that track is a group folder row — it holds no clips; target a member track"; return {}; }
        std::string type_s = params.value("type", "text");
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float end   = snap_end_to_frame(params.value("end", start + 2.f), state.fps);
        std::string text = params.value("text", "");

        Clip cl;
        cl.clip_type = parse_clip_type(type_s);
        cl.start = start;
        cl.end   = end;
        cl.text  = text;
        if (cl.clip_type == ClipType::Script) {
            cl.script_path = params.value("path", text);
            if (params.contains("params"))
                cl.script_params = params["params"].dump();
            if (cl.script_path.empty()) { err = "script path required (path)"; return {}; }
        }
        if (clip_is_fx(cl) && fx_overlap_on_track(state, ti, start, end, -1, err))
            return {};
        if (cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio) {
            cl.source_id = text;
            // Mirror into the bin so any media that ends up on the timeline is
            // also listed in the project — agents calling add_clip with a path
            // they discovered via search or filesystem don't need a separate
            // add_to_bin round-trip.
            if (!text.empty()) bin_add(state, text);
        }
        // Images are ClipType::Video but carry no audio — never let a PNG
        // become the project's audio source (it used to, and even kicked a
        // whisper.cpp transcription on the pixels below).
        bool is_image_clip = cl.clip_type == ClipType::Video && is_image_path(text);
        if ((cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio) &&
            !is_image_clip && state.audio_path.empty())
            state.audio_path = state.vocals_path = text;

        if (row_overlap_on_track(state, ti, cl.clip_type, cl.start, cl.end, -1, err))
            return {};
        state.tracks[ti].clips.push_back(cl);
        int new_ci = (int)state.tracks[ti].clips.size() - 1;
        // Glow + scroll to it so an agent-placed brick is visibly surfaced.
        clip_flash(state, ti, new_ci, /*reveal=*/true);

        // Auto-refresh audio_path when the project's current audio source is no
        // longer on the timeline. Agents adding a *different* audio file as the
        // sole audio clip otherwise hit "transcript already cached" because
        // audio_path stayed pinned to the previous source. Mirrors the UI flow
        // where dropping a new audio file makes that file the project audio.
        if (cl.clip_type == ClipType::Audio && !text.empty() && state.audio_path != text) {
            bool referenced = false;
            for (int tt = 0; tt < (int)state.tracks.size() && !referenced; ++tt) {
                for (int cc = 0; cc < (int)state.tracks[tt].clips.size() && !referenced; ++cc) {
                    if (tt == ti && cc == new_ci) continue;
                    auto& other = state.tracks[tt].clips[cc];
                    if ((other.clip_type == ClipType::Audio || other.clip_type == ClipType::Video)
                        && other.text == state.audio_path) referenced = true;
                }
            }
            if (!referenced) {
                state.audio_path = text;
                state.vocals_path.clear();
                state.words_json_path.clear();
                state.words_cache.clear();
            }
        }

        if (cl.clip_type == ClipType::Video) {
            proxy_start(text);
            state.proxy_scan_needed = true;
        }
#ifndef PMS_HEADLESS   // no media decoder there: it could only fail, in front of the user
        if (cl.clip_type == ClipType::Video && !is_image_clip && !state.audio_path.empty() &&
            state.words_json_path.empty() && !transcribe_running())
            kick_pipeline(state, state.audio_path, PipelineMode::TranscribeOnly);
#endif
        if (cl.clip_type == ClipType::BodyFX) {
            for (int vi = 0; vi < new_ci; ++vi) {
                Clip& vc = state.tracks[ti].clips[vi];
                if (vc.clip_type != ClipType::Video) continue;
                if (vc.end <= cl.start || vc.start >= cl.end) continue;
                // Select the video clip so its existing bg_remove progress bar shows
                state.selected_track = ti;
                state.selected_clip  = vi;
                if (vc.bg_remove_status != BgRemoveStatus::Ready)
                    bg_remove_start(state, ti, vi);
                break;
            }
        }
        json r; r["clip"] = new_ci;

        // Soft-warn when an agent hand-builds a text clip while a fresh
        // transcript is available and no managed Lyrics track exists yet.
        // The managed path (generate_typography) is almost always the right
        // call for lyrics/captions; type='text' should be reserved for one-off
        // labels or callouts. This is a hint only — the clip is still created.
        if (cl.clip_type == ClipType::Text && !state.audio_path.empty()) {
            bool transcript_ready = !state.words_json_path.empty()
                && (bool)std::ifstream(state.words_json_path);
            if (transcript_ready) {
                bool lyrics_present = false;
                for (auto& t : state.tracks) {
                    for (auto& cc : t.clips)
                        if (cc.clip_type == ClipType::Lyrics && cc.source_id == state.audio_path)
                            { lyrics_present = true; break; }
                    if (lyrics_present) break;
                }
                if (!lyrics_present)
                    r["warning"] = "A transcript is ready for this project's audio but no managed Lyrics track exists. For lyric videos / captions, prefer set_typography_preset(preset='flash'|'apple'|'spotify'|...) — it lays styled, idempotent lyric clips on a managed track. type='text' is intended for one-off labels (or use add_callout).";
            }
        }
        return r;
    }

    if (method == "add_to_bin") {
        if (!params.contains("path") || !params["path"].is_string()) {
            err = "path required"; return {};
        }
        std::string path = params["path"].get<std::string>();
        if (path.empty()) { err = "path required"; return {}; }
        bin_add(state, path);
        json r;
        r["path"]     = path;
        r["bin_size"] = (int)state.bin.size();
        return r;
    }

    if (method == "remove_from_bin") {
        if (!params.contains("path") || !params["path"].is_string()) {
            err = "path required"; return {};
        }
        std::string path = params["path"].get<std::string>();
        bin_remove(state, path);
        json r;
        r["path"]     = path;
        r["bin_size"] = (int)state.bin.size();
        return r;
    }

    if (method == "add_clip_sequence") {
        int ti = params.value("track", -1);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        if (is_group_head(state.tracks[ti])) { err = "that track is a group folder row — it holds no clips; target a member track"; return {}; }
        if (!params.contains("clips") || !params["clips"].is_array()) { err = "clips array required"; return {}; }
        json ids = json::array();
        for (auto& entry : params["clips"]) {
            std::string type_s = entry.value("type", "text");
            float start = snap_to_frame(entry.value("start", 0.f), state.fps);
            float end   = snap_end_to_frame(entry.value("end", start + 2.f), state.fps);
            std::string text = entry.value("text", "");
            Clip cl;
            cl.clip_type = parse_clip_type(type_s);
            cl.start = start; cl.end = end; cl.text = text;
            if (!apply_bg_preset(cl, text, err)) return {};
            if (clip_is_fx(cl) && fx_overlap_on_track(state, ti, start, end, -1, err))
                return {};
            // Same one-row-one-stream rule as add_clip. Checked against the
            // track as it grows, so entries within one batch can't stack either
            // (this path had no content check at all — the source of agent-
            // dropped overlapping clips).
            if (row_overlap_on_track(state, ti, cl.clip_type, cl.start, cl.end, -1, err))
                return {};
            if (cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio)
                cl.source_id = text;
            state.tracks[ti].clips.push_back(cl);
            if (cl.clip_type == ClipType::Video) {
                proxy_start(text);
                state.proxy_scan_needed = true;
            }
            ids.push_back((int)state.tracks[ti].clips.size() - 1);
        }
        json r; r["clips"] = ids;
        return r;
    }

    if (method == "set_clip_props") {
        if (!params.contains("ops") || !params["ops"].is_array()) { err = "ops array required"; return {}; }
        for (auto& op : params["ops"]) {
            int ti = op.value("track", -1), ci = op.value("clip", -1);
            std::string prop = op.value("prop", "");
            if (!check_clip(state, ti, ci, err)) return {};
            Clip& cl = state.tracks[ti].clips[ci];
            auto& val = op["value"];
            if      (prop == "volume")    { cl.volume    = jval_float(val); }
            else if (prop == "speed")     {
                // Match the UI speed control: retime the clip's timeline width
                // (and overlapping FX bricks) so the same source span plays at
                // the new speed. Without this a 100x timelapse kept its old
                // width and read source minutes past EOF — invisible in the UI
                // and lethal to exports. retime=false keeps start/end and
                // changes which source range plays instead.
                float ns = fmaxf(0.25f, fminf(100.f, jval_float(val)));
                float ratio = ns / fmaxf(0.01f, cl.speed);
                cl.speed = ns;
                if ((cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio) &&
                    op.value("retime", true))
                    rescale_glass_bricks(state, ti, ci, ratio);
            }
            else if (prop == "opacity")   { cl.opacity   = jval_float(val); }
            else if (prop == "muted")     { cl.muted     = jval_bool(val); }
            else if (prop == "fade_in")   { cl.fade_in   = jval_float(val); }
            else if (prop == "fade_out")  { cl.fade_out  = jval_float(val); }
            else if (prop == "blend_mode"){ cl.blend_mode= jval_int(val); }
            else if (prop == "selected_take") {
                cl.rec_take_sel = std::clamp(jval_int(val), -1,
                                             (int)cl.rec_takes.size() - 1);
            }
            else if (prop == "pos_x")     { cl.pos_x     = jval_float(val); }
            else if (prop == "pos_y")     { cl.pos_y     = jval_float(val); }
            else if (prop == "scale_x")   { cl.scale_x   = jval_float(val); }
            else if (prop == "scale_y")   { cl.scale_y   = jval_float(val); }
            else if (prop == "rotation")  { cl.rotation  = jval_float(val); }
            else if (prop == "face_filter")     { cl.face_filter = (int)jval_float(val); }
            else if (prop == "face_filter_amt") { cl.face_filter_amt = jval_float(val); }
            // Crop: clamp against the opposite side so a sliver stays visible
            else if (prop == "crop_l")    { cl.crop_l = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_r)); }
            else if (prop == "crop_r")    { cl.crop_r = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_l)); }
            else if (prop == "crop_t")    { cl.crop_t = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_b)); }
            else if (prop == "crop_b")    { cl.crop_b = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_t)); }
            else if (prop == "flip_h")    { cl.flip_h = jval_bool(val); }
            else if (prop == "flip_v")    { cl.flip_v = jval_bool(val); }
            else if (prop == "text")      { cl.text      = val.get<std::string>(); }
            else if (prop == "font_size") { cl.font_size = jval_float(val); }
            else if (prop == "sub_pos")   { cl.sub_pos   = jval_int(val); }
            else if (prop == "sub_pos_x") { cl.sub_pos_x = jval_float(val); }
            else if (prop == "sub_pos_y") { cl.sub_pos_y = jval_float(val); }
            else if (prop == "sub_anchor_h") { cl.sub_anchor_h = jval_int(val); }
            else if (prop == "sub_wrap_w"){ cl.sub_wrap_w= jval_float(val); }
            else if (prop == "karaoke")   { cl.karaoke   = jval_bool(val); }
            else if (prop == "karaoke_mode") { cl.karaoke_mode = jval_int(val); }
            else if (prop == "fx_expanded") { cl.fx_expanded = jval_bool(val); }
            else if (prop == "clip_style"){ cl.clip_style= parse_anim_style(val.get<std::string>()); }
            else if (prop == "sub_font")  { cl.sub_font  = val.get<std::string>(); }
            else if (prop == "ease")      { cl.ease      = jval_int(val); }
            else if (prop == "tracking")  { cl.tracking  = jval_float(val); }
            else if (prop == "anim_unit") { cl.anim_unit = jval_int(val); }
            else if (prop == "anim_stagger") { cl.anim_stagger = jval_float(val); }
            else if (prop == "grad_mode") { cl.grad_mode = jval_int(val); }
            else if (prop == "grad_col2") {
                if (!val.is_array() || val.size() != 4) { err = "grad_col2 must be [r,g,b,a]"; return {}; }
                for (int i = 0; i < 4; ++i) cl.grad_col2[i] = jval_float(val[i]);
            }
            else if (prop == "sub_color") {
                if (!val.is_array() || val.size() != 4) { err = "sub_color must be [r,g,b,a]"; return {}; }
                for (int i = 0; i < 4; ++i) cl.sub_color[i] = jval_float(val[i]);
                cl.sub_color_override = true;
            }
            else if (prop == "karaoke_highlight_color") {
                if (!val.is_array() || val.size() != 4) { err = "karaoke_highlight_color must be [r,g,b,a]"; return {}; }
                for (int i = 0; i < 4; ++i) cl.karaoke_highlight_color[i] = jval_float(val[i]);
            }
            else if (prop == "callout_style") { cl.callout_style = jval_int(val); }
            else if (prop == "callout_arrow") { cl.callout_arrow = jval_bool(val); }
            else if (prop == "arrow_tx")      { cl.arrow_tx      = jval_float(val); }
            else if (prop == "arrow_ty")      { cl.arrow_ty      = jval_float(val); }
            else if (prop == "body_fx_type") {
                std::string name = val.get<std::string>();
                int n = body_fx_info_count();
                const BodyFXInfo* infos = body_fx_info_list();
                bool found = false;
                for (int i = 0; i < n; ++i) {
                    if (infos[i].name == name) {
                        cl.body_fx_type = infos[i].type;
                        for (int pi = 0; pi < 4; ++pi)
                            cl.body_fx_params[pi] = pi < infos[i].n_params ? infos[i].params[pi].default_val : 0.5f;
                        found = true; break;
                    }
                }
                if (!found) { err = "unknown body_fx_type: " + name; return {}; }
            }
            else if (prop == "body_fx_amount")  { cl.body_fx_amount     = jval_float(val); }
            else if (prop == "body_fx_param_0") { cl.body_fx_params[0]  = jval_float(val); }
            else if (prop == "body_fx_param_1") { cl.body_fx_params[1]  = jval_float(val); }
            else if (prop == "body_fx_param_2") { cl.body_fx_params[2]  = jval_float(val); }
            else if (prop == "body_fx_param_3") { cl.body_fx_params[3]  = jval_float(val); }
            else if (prop == "grade_brightness") { cl.grade_brightness = jval_float(val); }
            else if (prop == "grade_contrast")   { cl.grade_contrast   = jval_float(val); }
            else if (prop == "grade_saturation") { cl.grade_saturation = jval_float(val); }
            else if (prop == "grade_hue")        { cl.grade_hue        = jval_float(val); }
            else if (prop == "bg_speed")     { cl.bg_speed     = jval_float(val); }
            else if (prop == "bg_intensity") { cl.bg_intensity = jval_float(val); }
            else if (prop == "bg_c1" || prop == "bg_c2" || prop == "bg_c3") {
                if (!val.is_array() || val.size() != 4) { err = prop + " must be [r,g,b,a]"; return {}; }
                float* dst = prop == "bg_c1" ? cl.bg_c1
                           : prop == "bg_c2" ? cl.bg_c2 : cl.bg_c3;
                for (int i = 0; i < 4; ++i) dst[i] = jval_float(val[i]);
            }
            else if (prop == "script_path") { cl.script_path = val.get<std::string>(); }
            else if (prop == "script_params") { cl.script_params = val.dump(); }
        }
        return json::object();
    }

    if (method == "set_clip_keyframes") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        std::string prop = params.value("prop", "");
        if (!check_clip(state, ti, ci, err)) return {};
        Clip* kf_target = &state.tracks[ti].clips[ci];
        // MultiFX/AudioMultiFX brick: FX params live on the chain sub-clip that
        // owns the effect — the render accumulator evals the SUB-CLIP's
        // ktracks (accum_multifx_effects), never the brick's. Route the track
        // there: "amount" or a bare param name on a single-effect chain maps
        // to fx_<id>_<param>; fx_<id>_<param> finds its effect by id.
        if (kf_target->clip_type == ClipType::MultiFX ||
            kf_target->clip_type == ClipType::AudioMultiFX) {
            Clip& brick = *kf_target;
            Clip* sub = nullptr;
            if (prop == "amount" || prop.find("fx_") != 0) {
                if (brick.fx_chain.size() != 1) {
                    err = "prop '" + prop + "' is ambiguous on a multi-effect "
                          "chain — use fx_<id>_<param>";
                    return {};
                }
                sub = &brick.fx_chain[0];
                prop = "fx_" + fx_type_str(sub->fx_type) + "_" + prop;
            } else {
                for (auto& se : brick.fx_chain) {
                    std::string sid = fx_type_str(se.fx_type);
                    if (prop.rfind("fx_" + sid + "_", 0) == 0) { sub = &se; break; }
                }
                if (!sub) {
                    err = "no effect in this brick's chain owns prop '" + prop + "'";
                    return {};
                }
            }
            kf_target = sub;
        } else if (kf_target->clip_type == ClipType::Effect &&
                   (prop == "amount" || prop.find("fx_") != 0)) {
            // Single-effect brick: "amount"/bare param names map onto the
            // effect's own registry fields (fx_<id>_<param>).
            prop = "fx_" + fx_type_str(kf_target->fx_type) + "_" + prop;
        }
        // "amount" on a video FX brick is its runtime-shader intensity slider —
        // accept the natural name (the one set_clip_fx uses) and map it to the
        // real keyframe field so you can ride the Amount knob over time.
        if (prop == "amount" && !kf_target->runtime_fx_id.empty())
            prop = "runtime_fx_amount";
        bool ok_prop = (prop == "opacity");          // opacity is special-cased in eval_prop
        for (int i = 0; !ok_prop && i < kClipKfFieldCount; ++i)
            if (prop == kClipKfFields[i].name) ok_prop = true;
        if (!ok_prop) {
            err = "prop '" + prop + "' is not keyframable";
            return {};
        }
        if (!params.contains("keys") || !params["keys"].is_array()) {
            err = "keys must be an array of {t, v, interp?} (empty array clears)";
            return {};
        }
        Clip& cl = *kf_target;
        PropTrack pt;
        for (auto& k : params["keys"]) {
            if (!k.contains("t") || !k.contains("v")) { err = "each key needs t and v"; return {}; }
            float t = k["t"].get<float>();
            if (t < 0.f || t > cl.end - cl.start + 1e-3f) {
                err = "key t=" + std::to_string(t) + " outside clip duration (t is "
                      "seconds relative to clip start)";
                return {};
            }
            pt.set(t, k["v"].get<float>(),
                   interp_from_str(k.value("interp", "ease_both")));
        }
        if (pt.empty()) cl.ktracks.erase(prop);
        else            cl.ktracks[prop] = std::move(pt);
        json r;
        r["prop"] = prop;
        r["key_count"] = cl.ktracks.count(prop) ? (int)cl.ktracks[prop].keys.size() : 0;
        return r;
    }

    if (method == "set_clip_prop") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        std::string prop = params.value("prop", "");
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];

        auto& val = params["value"];
        // ── A/V props ────────────────────────────────────────────────────────
        if      (prop == "volume")   { cl.volume     = jval_float(val); }
        else if (prop == "speed")    {
            // Same retime semantics as the UI speed control — see set_clip_props.
            float ns = fmaxf(0.25f, fminf(100.f, jval_float(val)));
            float ratio = ns / fmaxf(0.01f, cl.speed);
            cl.speed = ns;
            if ((cl.clip_type == ClipType::Video || cl.clip_type == ClipType::Audio) &&
                params.value("retime", true))
                rescale_glass_bricks(state, ti, ci, ratio);
        }
        else if (prop == "opacity")  { cl.opacity    = jval_float(val); }
        else if (prop == "muted")    { cl.muted      = jval_bool(val); }
        else if (prop == "in_point") {
            // in_point is an internal value, not an agent knob — a human never
            // types it, they drag the brick's edge. Trim/move/split derive it.
            err = "in_point isn't settable directly — trim the brick with trim_clip "
                  "(or make_section), exactly like dragging its edge in the UI.";
            return {};
        }
        else if (prop == "fade_in")  { cl.fade_in    = jval_float(val); }
        else if (prop == "fade_out") { cl.fade_out   = jval_float(val); }
        else if (prop == "blend_mode") { cl.blend_mode = jval_int(val); }
        else if (prop == "selected_take") {
            cl.rec_take_sel = std::clamp(jval_int(val), -1,
                                         (int)cl.rec_takes.size() - 1);
        }
        // ── Transform props ──────────────────────────────────────────────────
        else if (prop == "pos_x")    { cl.pos_x    = jval_float(val); }
        else if (prop == "pos_y")    { cl.pos_y    = jval_float(val); }
        else if (prop == "scale_x")  { cl.scale_x  = jval_float(val); }
        else if (prop == "scale_y")  { cl.scale_y  = jval_float(val); }
        else if (prop == "rotation") { cl.rotation = jval_float(val); }
        else if (prop == "face_filter")     { cl.face_filter = (int)jval_float(val); }
        else if (prop == "face_filter_amt") { cl.face_filter_amt = jval_float(val); }
        // Crop: clamp against the opposite side so a sliver stays visible
        else if (prop == "crop_l")   { cl.crop_l = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_r)); }
        else if (prop == "crop_r")   { cl.crop_r = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_l)); }
        else if (prop == "crop_t")   { cl.crop_t = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_b)); }
        else if (prop == "crop_b")   { cl.crop_b = fmaxf(0.f, fminf(jval_float(val), 0.95f - cl.crop_t)); }
        // Mirror the content — a TRUE flip (UV mirror), not negative scale (which
        // also shrinks the clip). Use these to face/turn an image, not scale_x/y.
        else if (prop == "flip_h")   { cl.flip_h = jval_bool(val); }
        else if (prop == "flip_v")   { cl.flip_v = jval_bool(val); }
        // ── Text props ───────────────────────────────────────────────────────
        else if (prop == "text")       { cl.text      = val.get<std::string>(); }
        else if (prop == "script_path") { cl.script_path = val.get<std::string>(); }
        else if (prop == "script_params") { cl.script_params = val.dump(); }
        else if (prop == "font_size")  { cl.font_size = jval_float(val); }
        else if (prop == "sub_pos")    { cl.sub_pos   = jval_int(val); }
        else if (prop == "sub_pos_x")  { cl.sub_pos_x = jval_float(val); }
        else if (prop == "sub_pos_y")  { cl.sub_pos_y = jval_float(val); }
        else if (prop == "sub_anchor_h") { cl.sub_anchor_h = jval_int(val); }
        else if (prop == "sub_wrap_w") { cl.sub_wrap_w = jval_float(val); }
        else if (prop == "karaoke")    { cl.karaoke   = jval_bool(val); }
        else if (prop == "fx_expanded") { cl.fx_expanded = jval_bool(val); }
        else if (prop == "clip_style") { cl.clip_style = parse_anim_style(val.get<std::string>()); }
        else if (prop == "sub_color") {
            if (!val.is_array() || val.size() != 4) { err = "sub_color must be [r,g,b,a]"; return {}; }
            for (int i = 0; i < 4; ++i) cl.sub_color[i] = jval_float(val[i]);
            cl.sub_color_override = true;
        }
        else if (prop == "karaoke_highlight_color") {
            if (!val.is_array() || val.size() != 4) { err = "karaoke_highlight_color must be [r,g,b,a]"; return {}; }
            for (int i = 0; i < 4; ++i) cl.karaoke_highlight_color[i] = jval_float(val[i]);
        }
        // ── Callout props ────────────────────────────────────────────────────
        else if (prop == "callout_style") { cl.callout_style = jval_int(val); }
        else if (prop == "callout_arrow") { cl.callout_arrow = jval_bool(val); }
        else if (prop == "arrow_tx")      { cl.arrow_tx      = jval_float(val); }
        else if (prop == "arrow_ty")      { cl.arrow_ty      = jval_float(val); }
        // ── BodyFX props ─────────────────────────────────────────────────────
        else if (prop == "body_fx_type") {
            std::string name = val.get<std::string>();
            int n = body_fx_info_count();
            const BodyFXInfo* infos = body_fx_info_list();
            bool found = false;
            for (int i = 0; i < n; ++i) {
                if (infos[i].name == name) {
                    cl.body_fx_type = infos[i].type;
                    for (int pi = 0; pi < 4; ++pi)
                        cl.body_fx_params[pi] = pi < infos[i].n_params ? infos[i].params[pi].default_val : 0.5f;
                    found = true; break;
                }
            }
            if (!found) { err = "unknown body_fx_type: " + name; return {}; }
        }
        else if (prop == "body_fx_amount")  { cl.body_fx_amount     = jval_float(val); }
        else if (prop == "body_fx_param_0") { cl.body_fx_params[0]  = jval_float(val); }
        else if (prop == "body_fx_param_1") { cl.body_fx_params[1]  = jval_float(val); }
        else if (prop == "body_fx_param_2") { cl.body_fx_params[2]  = jval_float(val); }
        else if (prop == "body_fx_param_3") { cl.body_fx_params[3]  = jval_float(val); }
        else if (prop == "grade_brightness") { cl.grade_brightness = jval_float(val); }
        else if (prop == "grade_contrast")   { cl.grade_contrast   = jval_float(val); }
        else if (prop == "grade_saturation") { cl.grade_saturation = jval_float(val); }
        else if (prop == "grade_hue")        { cl.grade_hue        = jval_float(val); }
        // ── Background props (ClipType::Background) ──────────────────────────
        else if (prop == "bg_speed")     { cl.bg_speed     = jval_float(val); }
        else if (prop == "bg_intensity") { cl.bg_intensity = jval_float(val); }
        else if (prop == "bg_c1" || prop == "bg_c2" || prop == "bg_c3") {
            if (!val.is_array() || val.size() != 4) { err = prop + " must be [r,g,b,a]"; return {}; }
            float* dst = prop == "bg_c1" ? cl.bg_c1
                       : prop == "bg_c2" ? cl.bg_c2 : cl.bg_c3;
            for (int i = 0; i < 4; ++i) dst[i] = jval_float(val[i]);
        }
        else {
            // Registry fallback: any keyframable scalar field (kClipKfFields)
            // also sets statically — the static value is eval_prop's fallback
            // when the prop has no keys. Covers newer props (shape_mirror_fold,
            // FX params, …) without a dedicated branch each.
            bool found = false;
            for (int i = 0; i < kClipKfFieldCount; ++i) {
                if (prop == kClipKfFields[i].name) {
                    cl.*(kClipKfFields[i].f) = jval_float(val);
                    found = true; break;
                }
            }
            if (!found) { err = "unknown prop: " + prop; return {}; }
        }
        return json::object();
    }

    if (method == "add_track") {
        std::string name = params.value("name", "Track");
        int pos = params.value("position", 0);
        if (pos < 0) pos = 0;
        if (pos > (int)state.tracks.size()) pos = (int)state.tracks.size();
        Track t;
        t.name = name;
        state.tracks.insert(state.tracks.begin() + pos, t);
        json r; r["track"] = pos;
        return r;
    }

    if (method == "move_track") {
        // Reorder the layer stack: track index IS canvas z-order (0 = top lane
        // = frontmost; the scene composites bottom-to-top). {from, to} are
        // indices in the current order; the track lands AT index `to`.
        int from = params.value("from", -1);
        int to   = params.value("to",   -1);
        if (!check_track(state, from, err)) return {};
        if (to < 0) to = 0;
        if (to >= (int)state.tracks.size()) to = (int)state.tracks.size() - 1;
        if (from != to) {
            Track moved = std::move(state.tracks[(size_t)from]);
            state.tracks.erase(state.tracks.begin() + from);
            state.tracks.insert(state.tracks.begin() + to, std::move(moved));
            // Re-map indices that address tracks by position.
            auto remap = [&](int ti) {
                if (ti == from) return to;
                if (from < to  && ti > from && ti <= to) return ti - 1;
                if (to  < from && ti >= to  && ti < from) return ti + 1;
                return ti;
            };
            state.selected_track  = remap(state.selected_track);
            state.crop_edit_track = remap(state.crop_edit_track);
            for (auto& tr : state.tracks)
                for (auto& cl : tr.clips)
                    if (cl.beat_src_track >= 0) cl.beat_src_track = remap(cl.beat_src_track);
        }
        json r; r["track"] = to;
        r["order"] = json::array();
        for (auto& tr : state.tracks) r["order"].push_back(tr.name);
        return r;
    }

    if (method == "delete_track") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        {
            int gh = group_head_of(state, ti);
            if (gh >= 0) --state.tracks[(size_t)gh].group_children;
        }
        state.tracks.erase(state.tracks.begin() + ti);
        if (state.selected_track == ti) { state.selected_track = -1; state.selected_clip = -1; }
        // Return the new count so peeling tracks one-by-one (always track:0)
        // yields a changing result — a constant {} ack reads as no-progress and
        // trips the harness repetition guard even though each call deletes a
        // different track.
        json r; r["deleted_track"] = ti;
        r["tracks_remaining"] = (int)state.tracks.size();
        return r;
    }

    if (method == "add_marker") {
        // Markers live on the frame grid like the playhead — never mid-frame.
        float mtime  = snap_to_frame(state, fmaxf(0.f, params.value("time", 0.f)));
        std::string mlabel = params.value("label", "");
        uint32_t mcolor = 0xFF4A90E2u;
        if (params.contains("color") && params["color"].is_string()) {
            std::string cs = params["color"].get<std::string>();
            if (!cs.empty() && cs[0] == '#') cs = cs.substr(1);
            mcolor = (uint32_t)std::stoul(cs, nullptr, 16) | 0xFF000000u;
        }
        Marker m;
        m.time  = mtime;
        m.label = mlabel;
        m.color = mcolor;
        auto it = state.markers.begin();
        while (it != state.markers.end() && it->time <= mtime) ++it;
        int idx = (int)(it - state.markers.begin());
        state.markers.insert(it, m);
        json r; r["index"] = idx;
        return r;
    }

    if (method == "set_loop_region") {
        // Arm/disarm the transport loop and optionally set the brace region.
        // Omit start/end (or pass end<=start) to loop the whole timeline.
        state.loop_play = params.value("enabled", true);
        if (params.contains("start") && params.contains("end")) {
            // Snap the brace to the frame grid so the loop never wraps mid-frame.
            float s = snap_to_frame(state, params.value("start", 0.f));
            float e = snap_to_frame(state, params.value("end", 0.f));
            if (e > s) { state.loop_in = s; state.loop_out = e; }
            else       { state.loop_in = -1.f; state.loop_out = -1.f; }
        } else {
            state.loop_in = -1.f; state.loop_out = -1.f;
        }
        json r;
        r["loop_play"] = state.loop_play;
        r["loop_in"]   = state.loop_in;
        r["loop_out"]  = state.loop_out;
        return r;
    }

    if (method == "remove_marker") {
        int mi = params.value("index", -1);
        if (mi < 0 || mi >= (int)state.markers.size()) { err = "invalid marker index"; return {}; }
        state.markers.erase(state.markers.begin() + mi);
        return json::object();
    }

    if (method == "trigger_pipeline") {
        std::string mode_s = params.value("mode", "both");
        PipelineMode mode = PipelineMode::Both;
        // transcribe_only is retired for tool callers: every agent-triggered
        // transcription separates vocals first (Kim_Vocal_2 gives clean voices on
        // any source), so a legacy mode='transcribe_only' now falls through to Both.
        if (mode_s == "separate_only") mode = PipelineMode::SeparateOnly;
        std::string src = params.value("path", "");
        if (!src.empty()) state.audio_path = src;
        if (state.audio_path.empty()) { err = "no audio file loaded"; return {}; }
        // Optional preset chosen up front so the completion callback lays the
        // FINAL styled lyric bricks in one shot, the way the UI does.
        std::string preset = params.value("preset", "");
        std::string pending_preset = preset;
        // Lay lyrics exactly like the UI's "Generate Lyrics" button: from the
        // pipeline-done callback (screen_studio fires it the instant the pipeline
        // reaches Done), while the audio brick is still where it was at transcribe
        // time — so the timeline offset (clip.start - clip.in_point) is exact.
        // The agent used to lay lyrics in a SEPARATE, later generate_typography
        // call after it had added/trimmed clips, which drifted the first words
        // into the intro. Only auto-lay when this audio is actually a clip on the
        // timeline and the mode produces a transcript; a detached transcript fetch
        // (path = a file not on the timeline) leaves the timeline clean as before.
        bool on_timeline = false;
        float clip_in = 0.f, clip_dur = 0.f;
        for (auto& t : state.tracks) {
            for (auto& c : t.clips)
                if ((c.clip_type == ClipType::Audio || c.clip_type == ClipType::Video) &&
                    c.source_id == state.audio_path) {
                    clip_in = c.in_point; clip_dur = c.end - c.start;
                    on_timeline = true; break;
                }
            if (on_timeline) break;
        }

        // Procedural guard against redundant re-transcription: a transcript is
        // source-relative (do_transcribe adds clip_in back), so trimming the brick
        // never invalidates it. If a cached transcript already COVERS this brick's
        // region, skip the heavy separation+whisper and just (re-)lay the lyrics
        // with the chosen preset — re-running after a trim or a preset swap then
        // costs ~nothing (the agent does exactly this on a misread). _words.span
        // records the source-relative range each transcript covers. force=true
        // forces a real re-run.
        bool force = params.value("force", false);
        if (!force && mode != PipelineMode::SeparateOnly && on_timeline &&
            std::filesystem::exists(cache_path(state.audio_path, "_words.json"))) {
            std::ifstream sp(cache_path(state.audio_path, "_words.span"));
            float lo = 0.f, hi = -1.f;
            if (sp && (sp >> lo >> hi) &&
                clip_in >= lo - 0.05f && clip_in + clip_dur <= hi + 0.05f) {
                load_words_cache(state);
                lay_typography_script(state, pending_preset.empty() ? "flash" : pending_preset, {}, err);
                if (!err.empty()) { err.clear(); }
                json r;
                r["stage"]             = "done";
                r["reused_transcript"] = true;
                r["next_action_hint"]  = "Reused the cached transcript (a trim doesn't invalidate it) and re-laid the lyrics with the preset — no re-transcription. Pass force:true only to truly re-run separation+transcription.";
                return r;
            }
        }

        if (mode != PipelineMode::SeparateOnly && on_timeline) {
            std::string done_preset = pending_preset.empty() ? "flash" : pending_preset;
            state.pipeline_on_done = [done_preset](AppState& st) {
                std::string e;
                lay_typography_script(st, done_preset, {}, e);
            };
        } else
            state.pipeline_on_done = {};
        kick_pipeline(state, state.audio_path, mode);
        // Non-blocking: return immediately with stage=running so the caller can
        // poll get_pipeline_status. The pipeline runs in the background thread
        // launched by kick_pipeline.
        json r;
        r["stage"]    = "running";
        r["progress"] = state.pipeline.progress;
        r["next_action_hint"] = (mode != PipelineMode::SeparateOnly && on_timeline)
            ? "Poll get_pipeline_status every 2-3s until stage='done'. The styled lyric bricks are laid AUTOMATICALLY on completion — do NOT call set_typography_preset to place them (only to swap presets, and only if the audio brick has not moved since). Never hand-roll add_clip(type='text') for lyrics."
            : "Poll get_pipeline_status every 2-3s until stage='done'. No audio clip is on the timeline for this source, so no lyric bricks are laid — read get_transcript for the words.";
        return r;
    }

    // Typography is one Script clip (`pms:typography/<id>`, params = Tune
    // overrides) spanning the words' time range. generate_typography is the
    // legacy alias: same behaviour, current-or-given preset.
    if (method == "set_typography_preset" || method == "generate_typography") {
        std::string preset = params.value("preset", "");
        if (preset.empty()) {
            preset = active_typography_preset(state);
            if (preset.empty()) preset = "flash";
        }
        std::string params_json = "{}";
        if (params.contains("params")) params_json = params["params"].dump();
        if (!lay_typography_script(state, preset, params_json, err)) return {};
        json r; r["preset"] = preset; return r;
    }

    if (method == "load_project") {
        std::string path = params.value("path", "");
        if (path.empty()) { err = "path is required"; return {}; }
        // Same path the Home screen and Open menu use — full teardown/reboot,
        // async slot opens (progress bar, no freeze) and in_studio=true so the
        // human UI follows the agent into the loaded project. The old inline
        // version skipped all of that: audio kept playing the previous
        // project, the window stayed on Home, and its proxy_scan_needed flag
        // triggered the SYNCHRONOUS all-sources slot sweep on the next studio
        // frame — a multi-second freeze.
        if (!open_project_path(state, path)) { err = "project_load failed"; return {}; }
        json r; r["path"] = path;
        return r;
    }

    if (method == "set_text_style") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        TextStyle& ts = state.tracks[ti].clips[ci].ts;
        auto get4 = [&](const char* key, float* dst) {
            if (params.contains(key) && params[key].is_array() && params[key].size() == 4)
                for (int i = 0; i < 4; ++i) dst[i] = params[key][i].get<float>();
        };
        if (params.contains("shadow_enabled")) ts.shadow_enabled = params["shadow_enabled"].get<bool>();
        if (params.contains("shadow_ox"))      ts.shadow_ox      = params["shadow_ox"].get<float>();
        if (params.contains("shadow_oy"))      ts.shadow_oy      = params["shadow_oy"].get<float>();
        get4("shadow_col", ts.shadow_col);
        if (params.contains("stroke_enabled")) ts.stroke_enabled = params["stroke_enabled"].get<bool>();
        if (params.contains("stroke_w"))       ts.stroke_w       = params["stroke_w"].get<float>();
        get4("stroke_col", ts.stroke_col);
        if (params.contains("glow_enabled"))   ts.glow_enabled   = params["glow_enabled"].get<bool>();
        if (params.contains("glow_r"))         ts.glow_r         = params["glow_r"].get<float>();
        get4("glow_col", ts.glow_col);
        if (params.contains("bg_enabled"))     ts.bg_enabled     = params["bg_enabled"].get<bool>();
        get4("bg_col", ts.bg_col);
        if (params.contains("bg_pad_x"))       ts.bg_pad_x       = params["bg_pad_x"].get<float>();
        if (params.contains("bg_pad_y"))       ts.bg_pad_y       = params["bg_pad_y"].get<float>();
        if (params.contains("bg_corner"))      ts.bg_corner      = params["bg_corner"].get<float>();
        return json::object();
    }

    // ── Shape clip levers (ClipType::Shape) ──────────────────────────────────
    if (method == "add_shape") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        if (is_group_head(state.tracks[ti])) { err = "that track is a group folder row — it holds no clips; target a member track"; return {}; }
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float end   = snap_end_to_frame(params.value("end", start + 3.f), state.fps);
        std::string preset_s = params.value("preset", "circle");
        ShapePreset preset;
        if (!shape_preset_from_name(preset_s, preset)) {
            err = "unknown preset '" + preset_s + "' (circle/square/triangle/star/heart/polygon/hexagon/burst/arrow/lightning/diamond/cross)";
            return {};
        }
        std::vector<float> pparams;
        if (params.contains("params") && params["params"].is_array())
            for (auto& v : params["params"]) pparams.push_back(v.get<float>());

        Clip cl;
        cl.clip_type = ClipType::Shape;
        cl.start = start;
        cl.end   = end;
        cl.shape_path = shape_preset_bake(preset, pparams);
        // Default style: fill on, stroke off, no glow — the user turns on what
        // they want from the inspector. Presets that read better as outlines
        // (lightning, arrow) get stroke on + fill off.
        if (preset == ShapePreset::Lightning || preset == ShapePreset::Arrow ||
            preset == ShapePreset::Burst) {
            cl.shape_style.fill_on = false;
            cl.shape_style.stroke_on = true;
        }
        if (row_overlap_on_track(state, ti, cl.clip_type, cl.start, cl.end, -1, err))
            return {};
        state.tracks[ti].clips.push_back(cl);
        int new_ci = (int)state.tracks[ti].clips.size() - 1;
        clip_flash(state, ti, new_ci, /*reveal=*/true);
        json r; r["clip"] = new_ci; r["preset"] = preset_s;
        return r;
    }

    if (method == "set_shape_path") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        if (!params.contains("points") || !params["points"].is_array()) {
            err = "points must be an array of {x, y, w?} (x,y in 0..1 local space)";
            return {};
        }
        ShapePath path;
        path.closed = params.value("closed", false);
        for (auto& p : params["points"]) {
            ShapePoint pt;
            pt.x = p.value("x", 0.5f);
            pt.y = p.value("y", 0.5f);
            pt.width = p.value("w", 0.008f);
            path.pts.push_back(pt);
        }
        if (path.pts.size() < 2) { err = "need at least 2 points"; return {}; }
        cl.shape_path = std::move(path);
        return json::object();
    }

    if (method == "set_shape_style") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        ShapeStyle& s = cl.shape_style;
        auto get4 = [&](const char* key, float* dst) {
            if (params.contains(key) && params[key].is_array() && params[key].size() == 4)
                for (int i = 0; i < 4; ++i) dst[i] = params[key][i].get<float>();
        };
        if (params.contains("fill_on"))      s.fill_on      = params["fill_on"].get<bool>();
        if (params.contains("stroke_on"))    s.stroke_on    = params["stroke_on"].get<bool>();
        if (params.contains("stroke_width")) s.stroke_width = params["stroke_width"].get<float>();
        if (params.contains("grad_mode"))    s.grad_mode    = params["grad_mode"].get<int>();
        if (params.contains("grad_angle"))   s.grad_angle   = params["grad_angle"].get<float>();
        if (params.contains("glow_on"))      s.glow_on      = params["glow_on"].get<bool>();
        if (params.contains("glow_radius"))  s.glow_radius  = params["glow_radius"].get<float>();
        if (params.contains("glow_intensity")) s.glow_intensity = params["glow_intensity"].get<float>();
        get4("fill_col",   s.fill_col);
        get4("stroke_col", s.stroke_col);
        get4("grad_col2",  s.grad_col2);
        get4("glow_col",   s.glow_col);
        return json::object();
    }

    if (method == "set_shape_keyframes") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        if (!params.contains("keys") || !params["keys"].is_array()) {
            err = "keys must be an array of {t, points, closed?, interp?} (empty clears)";
            return {};
        }
        PathPropTrack pt;
        for (auto& k : params["keys"]) {
            if (!k.contains("t") || !k.contains("points")) {
                err = "each key needs t and points"; return {};
            }
            float t = k["t"].get<float>();
            if (t < 0.f || t > cl.end - cl.start + 1e-3f) {
                err = "key t outside clip duration (t is seconds relative to clip start)";
                return {};
            }
            PathKeyframe pk;
            pk.time = t;
            pk.path.closed = k.value("closed", cl.shape_path.closed);
            for (auto& p : k["points"]) {
                ShapePoint pt2;
                pt2.x = p.value("x", 0.5f);
                pt2.y = p.value("y", 0.5f);
                pt2.width = p.value("w", 0.008f);
                pk.path.pts.push_back(pt2);
            }
            pk.interp = interp_from_str(k.value("interp", "ease_both"));
            pt.keys.push_back(std::move(pk));
        }
        std::sort(pt.keys.begin(), pt.keys.end(),
                  [](const PathKeyframe& a, const PathKeyframe& b){ return a.time < b.time; });
        if (pt.empty()) cl.shape_path_keys.keys.clear();
        else            cl.shape_path_keys = std::move(pt);
        json r;
        r["key_count"] = (int)cl.shape_path_keys.keys.size();
        return r;
    }

    if (method == "set_shape_color_keyframes") {
        int ti = params.value("track", -1), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        Clip& cl = state.tracks[ti].clips[ci];
        if (cl.clip_type != ClipType::Shape) { err = "clip is not a shape"; return {}; }
        std::string prop = params.value("prop", "");
        if (!shape_style_color_slot(cl.shape_style, prop.c_str())) {
            err = "prop '" + prop + "' is not a keyframable shape colour "
                  "(fill_col/stroke_col/grad_col2/glow_col)";
            return {};
        }
        if (!params.contains("keys") || !params["keys"].is_array()) {
            err = "keys must be an array of {t, v:[r,g,b,a], interp?} (empty clears)";
            return {};
        }
        ColorPropTrack ct;
        for (auto& k : params["keys"]) {
            if (!k.contains("t") || !k.contains("v") || !k["v"].is_array() ||
                k["v"].size() != 4) {
                err = "each key needs t and v=[r,g,b,a]"; return {};
            }
            float t = k["t"].get<float>();
            if (t < 0.f || t > cl.end - cl.start + 1e-3f) {
                err = "key t outside clip duration (t is seconds relative to clip start)";
                return {};
            }
            float rgba[4];
            for (int i = 0; i < 4; ++i) rgba[i] = k["v"][i].get<float>();
            ct.set(t, rgba, interp_from_str(k.value("interp", "ease_both")));
        }
        if (ct.empty()) cl.shape_color_tracks.erase(prop);
        else            cl.shape_color_tracks[prop] = std::move(ct);
        json r;
        r["prop"] = prop;
        r["key_count"] = cl.shape_color_tracks.count(prop)
                       ? (int)cl.shape_color_tracks[prop].keys.size() : 0;
        return r;
    }

    if (method == "set_clip_fx") {
        int ti = track_by_name_or_index(state, params), ci = params.value("clip", -1);
        if (!check_clip(state, ti, ci, err)) return {};
        std::string fx_id = params.value("fx_id", "");
        if (fx_id.empty()) { err = "fx_id is required"; return {}; }
        Clip& brick = state.tracks[ti].clips[ci];
        // A MultiFX/AudioMultiFX brick (every auto-coupled brick is one) holds
        // its effects in fx_chain — parameterise the matching sub-clip there,
        // not the brick's own (unused) scalar fields.
        Clip* target = &brick;
        if (brick.clip_type == ClipType::MultiFX ||
            brick.clip_type == ClipType::AudioMultiFX) {
            FXType want = parse_fx_type(fx_id);
            target = nullptr;
            for (auto& se : brick.fx_chain)
                if (se.clip_type == ClipType::Effect && se.fx_type == want) target = &se;
            if (!target) {
                err = "effect '" + fx_id + "' is not in this brick's chain";
                return {};
            }
        }
        Clip& cl = *target;
        if (params.contains("amount"))
            fx_clip_set_param(cl, fx_id, "amount", params["amount"].get<float>());
        if (params.contains("params") && params["params"].is_object()) {
            for (auto& [pname, pval] : params["params"].items()) {
                if (!pval.is_number()) continue;
                if (!fx_clip_set_param(cl, fx_id, pname, pval.get<float>())) {
                    err = "unknown param '" + pname + "' for effect '" + fx_id + "'";
                    return {};
                }
            }
        }
        // Keep the Effect brick's type in sync with the fx being parameterised
        // so it renders (and projects) as that effect — the old hardcoded
        // FXType::Grade reset e.g. a pixelate brick to grade on every edit.
        if (cl.clip_type == ClipType::Effect)
            cl.fx_type = parse_fx_type(fx_id);
        return json::object();
    }

    if (method == "add_effect_brick") {
        int ti = track_by_name_or_index(state, params);
        if (ti < 0 || ti >= (int)state.tracks.size()) { err = "track index out of range"; return {}; }
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        std::string fx_s = params.value("fx_type", "grade");
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float end   = snap_end_to_frame(params.value("end", start + 2.f), state.fps);

        Clip cl;
        cl.clip_type = ClipType::Effect;
        cl.fx_type   = parse_fx_type(fx_s);
        cl.start     = start;
        cl.end       = end;

        // Audio FX bricks: enable the effect and take its params directly.
        if (fx_type_is_audio_fx(cl.fx_type)) {
            json ap = params.value("params", json::object());
            AudioFX& afx = cl.audio_fx;
            switch (cl.fx_type) {
                case FXType::AudioAutotune:
                    afx.autotune_on    = true;
                    afx.autotune_key   = ap.value("key",   afx.autotune_key);
                    afx.autotune_scale = ap.value("scale", afx.autotune_scale);
                    afx.autotune_speed = ap.value("speed_ms", afx.autotune_speed);
                    break;
                case FXType::AudioPitch:
                    afx.pitch_on        = true;
                    afx.pitch_semitones = ap.value("semitones", afx.pitch_semitones);
                    break;
                case FXType::AudioFormant:
                    afx.formant_on    = true;
                    afx.formant_shift = ap.value("shift", afx.formant_shift);
                    break;
                case FXType::AudioDelay:
                    afx.delay_on       = true;
                    afx.delay_time     = ap.value("time",     afx.delay_time);
                    afx.delay_feedback = ap.value("feedback", afx.delay_feedback);
                    afx.delay_mix      = ap.value("mix",      afx.delay_mix);
                    break;
                case FXType::AudioReverb:
                    afx.reverb_on   = true;
                    afx.reverb_room = ap.value("room", afx.reverb_room);
                    afx.reverb_damp = ap.value("damp", afx.reverb_damp);
                    afx.reverb_mix  = ap.value("mix",  afx.reverb_mix);
                    break;
                default: break;
            }
            afx.mix = ap.value("dry_wet", afx.mix);   // brick dry/wet (1=wet, 0=dry)
        } else if (params.contains("params") && params["params"].is_object()) {
            if (!apply_effect_params(cl, params["params"], fx_s, err)) return {};
        }

        if (fx_overlap_on_track(state, ti, start, end, -1, err)) return {};
        state.tracks[ti].clips.push_back(cl);
        int nci = ipc_autocouple_fx(state, ti, (int)state.tracks[ti].clips.size() - 1);
        json r; r["clip"] = nci;
        r["coupled"] = state.tracks[ti].clips[(size_t)nci].fx_coupled;
        return r;
    }

    if (method == "add_audio_multifx_brick") {
        // Audio chain brick: effects = [{fx_type: audio_*, params, rel_start?,
        // rel_end?}]. Auto-couples to the best-overlap audio content.
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float end   = snap_end_to_frame(params.value("end", start + 2.f), state.fps);

        Clip brick;
        brick.clip_type = ClipType::AudioMultiFX;
        brick.start     = start;
        brick.end       = end;
        if (params.contains("effects") && params["effects"].is_array()) {
            for (auto& e : params["effects"]) {
                std::string fxt = e.value("fx_type", "audio_autotune");
                Clip se;
                se.clip_type = ClipType::Effect;
                se.fx_type   = parse_fx_type(fxt);
                if (!fx_type_is_audio_fx(se.fx_type)) {
                    err = "'" + fxt + "' is not an audio effect — the Audio "
                          "Multi-FX brick takes audio effects only";
                    return {};
                }
                se.rel_start = e.value("rel_start", 0.f);
                se.rel_end   = e.value("rel_end",   0.f);
                json ap = e.value("params", json::object());
                AudioFX& afx = se.audio_fx;
                switch (se.fx_type) {
                    case FXType::AudioAutotune:
                        afx.autotune_on    = true;
                        afx.autotune_key   = ap.value("key",   afx.autotune_key);
                        afx.autotune_scale = ap.value("scale", afx.autotune_scale);
                        afx.autotune_speed = ap.value("speed_ms", afx.autotune_speed);
                        break;
                    case FXType::AudioPitch:
                        afx.pitch_on        = true;
                        afx.pitch_semitones = ap.value("semitones", afx.pitch_semitones);
                        break;
                    case FXType::AudioFormant:
                        afx.formant_on    = true;
                        afx.formant_shift = ap.value("shift", afx.formant_shift);
                        break;
                    case FXType::AudioDelay:
                        afx.delay_on       = true;
                        afx.delay_time     = ap.value("time",     afx.delay_time);
                        afx.delay_feedback = ap.value("feedback", afx.delay_feedback);
                        afx.delay_mix      = ap.value("mix",      afx.delay_mix);
                        break;
                    case FXType::AudioReverb:
                        afx.reverb_on   = true;
                        afx.reverb_room = ap.value("room", afx.reverb_room);
                        afx.reverb_damp = ap.value("damp", afx.reverb_damp);
                        afx.reverb_mix  = ap.value("mix",  afx.reverb_mix);
                        break;
                    default: break;
                }
                afx.mix = ap.value("dry_wet", afx.mix);   // brick dry/wet
                brick.fx_chain.push_back(se);
            }
        }
        brick.fx_chain_selected = brick.fx_chain.empty() ? -1 : 0;
        if (fx_overlap_on_track(state, ti, start, end, -1, err)) return {};
        state.tracks[ti].clips.push_back(brick);
        int nci = ipc_autocouple_fx(state, ti, (int)state.tracks[ti].clips.size() - 1);
        json r; r["clip"] = nci;
        r["coupled"] = state.tracks[ti].clips[(size_t)nci].fx_coupled;
        return r;
    }

    if (method == "add_multifx_brick") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        if (state.tracks[ti].locked) { err = "track is locked"; return {}; }
        float start = snap_to_frame(params.value("start", 0.f), state.fps);
        float end   = snap_end_to_frame(params.value("end", start + 2.f), state.fps);

        Clip brick;
        brick.clip_type = ClipType::MultiFX;
        brick.start     = start;
        brick.end       = end;

        if (params.contains("effects") && params["effects"].is_array()) {
            float dur = end - start;
            for (auto& e : params["effects"]) {
                Clip se;
                std::string fxt = e.value("fx_type", "grade");
                se.rel_start = e.value("rel_start", 0.f);
                se.rel_end   = e.value("rel_end",   0.f);
                if (se.rel_end > dur) se.rel_end = dur;

                if (fxt == "body_fx") {
                    se.clip_type = ClipType::BodyFX;
                    std::string bname = e.value("body_fx_type", "NeonOutline");
                    int n_body = body_fx_info_count();
                    const BodyFXInfo* infos = body_fx_info_list();
                    bool found = false;
                    for (int i = 0; i < n_body; ++i) {
                        if (infos[i].name == bname) {
                            se.body_fx_type = infos[i].type;
                            for (int pi = 0; pi < 4; ++pi)
                                se.body_fx_params[pi] = pi < infos[i].n_params ? infos[i].params[pi].default_val : 0.5f;
                            found = true; break;
                        }
                    }
                    if (!found) { err = "unknown body_fx_type: " + bname; return {}; }
                } else {
                    se.clip_type = ClipType::Effect;
                    se.fx_type   = parse_fx_type(fxt);
                    if (fx_type_is_audio_fx(se.fx_type)) {
                        err = "'" + fxt + "' is an audio effect — the Video Multi-FX "
                              "brick takes video effects only (audio gets its own "
                              "chain brick)";
                        return {};
                    }
                    if (e.contains("params") && e["params"].is_object()) {
                        if (!apply_effect_params(se, e["params"], fxt, err)) return {};
                    }
                }
                brick.fx_chain.push_back(se);
            }
        }

        if (fx_overlap_on_track(state, ti, start, end, -1, err)) return {};
        state.tracks[ti].clips.push_back(brick);
        int nci = ipc_autocouple_fx(state, ti, (int)state.tracks[ti].clips.size() - 1);
        json r; r["clip"] = nci;
        r["coupled"] = state.tracks[ti].clips[(size_t)nci].fx_coupled;
        return r;
    }

    if (method == "new_project") {
        // Destructive: wipes every track, audio, and transcript. Refuse when the
        // project has content unless explicitly forced — so a confused agent can't
        // nuke the user's work mid-task; it gets an actionable error and bails here
        // instead of starting over.
        bool has_content = !state.audio_path.empty();
        for (auto& t : state.tracks) if (!t.clips.empty()) { has_content = true; break; }
        if (has_content && !params.value("force", false)) {
            err = "Refused: new_project wipes the current project (tracks, audio, "
                  "transcript) — destructive. Only do this if the user explicitly asked "
                  "to start over (then pass force=true). Otherwise make targeted edits "
                  "(delete_clip / delete_track) or undo.";
            return {};
        }
        bool mr = state.models_ready;
        bool ms = state.models_skipped;
        // Preserve the bottom-strip panel state across the wipe — otherwise
        // state = AppState{} resets agent_panel_open/terminal_open and the agent
        // window collapses out from under the user.
        bool ap = state.agent_panel_open;
        bool tp = state.terminal_open;
        state = AppState{};
        state.models_ready     = mr;
        state.models_skipped   = ms;
        state.agent_panel_open = ap;
        state.terminal_open    = tp;
        state.splash_timer     = 0.f;
        state.in_studio        = true;   // an agent creating a project wants the
                                         // editor active, not the home launcher
        // Fresh history + baseline snapshot (same reasoning as load_project).
        history_clear();
        history_push(state, "New project");
        return json::object();
    }

    if (method == "rename_track") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        state.tracks[ti].name = params.value("name", state.tracks[ti].name);
        return json::object();
    }

    if (method == "set_format") {
        std::string fmt = params.value("format", "");
        if      (fmt == "vertical"   || fmt == "9:16") state.format = OutputFormat::Vertical;
        else if (fmt == "horizontal" || fmt == "16:9") state.format = OutputFormat::Horizontal;
        else if (fmt == "square"     || fmt == "1:1")  state.format = OutputFormat::Square;
        else { err = "unknown format: " + fmt + " (use vertical/9:16, horizontal/16:9, square/1:1)"; return {}; }
        history_push(state, "Set format: " + fmt);
        return json::object();
    }

    if (method == "set_fps") {
        int fps = params.value("fps", 0);
        if (fps < 1 || fps > 240) { err = "fps must be an integer 1..240"; return {}; }
        state.fps = fps;
        return {{"fps", fps}};
    }

    if (method == "trim_all_to") {
        double t = params.value("time", -1.0);
        if (t < 0.0) { err = "time is required"; return {}; }
        for (auto& tr : state.tracks) {
            std::vector<Clip> kept;
            for (auto& cl : tr.clips) {
                if (cl.start >= t) continue;          // delete clips starting at or after t
                if (cl.end > t) cl.end = (float)t;   // clamp clips that straddle t
                kept.push_back(cl);
            }
            tr.clips = std::move(kept);
        }
        history_push(state, action_label(method));
        json r; r["time"] = t; return r;
    }

    if (method == "make_section") {
        // Crop the whole timeline to [start, end] and shift it to begin at 0 —
        // the "extract a section" primitive. Clips fully outside the window are
        // dropped; straddlers are clamped; audio/video in_point advances by what
        // is trimmed off the left so the source still plays the right span. Every
        // kept clip shifts by -start, so all tracks move together and managed
        // lyrics stay aligned without re-running generate_typography. One undo.
        double start = params.value("start", -1.0);
        double end   = params.value("end",   -1.0);
        if (start < 0.0 || end <= start) {
            err = "make_section needs start >= 0 and end > start"; return {};
        }
        float s = (float)start, e = (float)end;
        for (auto& tr : state.tracks) {
            std::vector<Clip> kept;
            for (auto& cl : tr.clips) {
                float ns = std::max(cl.start, s);
                float ne = std::min(cl.end,   e);
                if (ne <= ns) continue;                 // fully outside the window
                float left_trim = ns - cl.start;        // trimmed off the left edge
                if (left_trim > 0.f &&
                    (cl.clip_type == ClipType::Audio || cl.clip_type == ClipType::Video))
                    cl.in_point += left_trim;
                cl.start = ns - s;                      // shift section start -> 0
                cl.end   = ne - s;
                kept.push_back(cl);
            }
            tr.clips = std::move(kept);
        }
        state.duration = e - s;
        state.playhead = std::max(0.f, std::min(state.playhead - s, e - s));
        audio_seek(state.playhead);
        history_push(state, action_label(method));
        json r; r["start"] = s; r["end"] = e; r["duration"] = e - s; return r;
    }

    if (method == "delete_clips_after") {
        int ti = track_by_name_or_index(state, params);
        if (!check_track(state, ti, err)) return {};
        double t = params.value("time", -1.0);
        if (t < 0.0) { err = "time is required"; return {}; }
        auto& clips = state.tracks[ti].clips;
        clips.erase(std::remove_if(clips.begin(), clips.end(),
            [t](const Clip& c){ return c.start >= (float)t; }), clips.end());
        history_push(state, action_label(method));
        return json::object();
    }

    err = "unknown method: " + method;
    return {};
}

// ── Per-client message processing ─────────────────────────────────────────────

static void process_client(Client& cl, AppState& state) {
    if (fd_is_busy(cl.fd)) return;  // waiting for async background op to send its response

    // Try to read more data
    char buf[4096];
    ssize_t n = read(cl.fd, buf, sizeof(buf));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        // Connection closed or error
        if (g_in_batch && g_batch_state == &state) {
            history_push(state, g_batch_label + " (stopped early)");
            g_in_batch     = false;
            g_auto_batched = false;
            g_batch_label.clear();
            g_batch_state  = nullptr;
        }
        close(cl.fd);
        cl.fd = -1;
        return;
    }
    if (n > 0) cl.rbuf.append(buf, (size_t)n);

    // Process complete lines
    size_t pos;
    while ((pos = cl.rbuf.find('\n')) != std::string::npos) {
        std::string line = cl.rbuf.substr(0, pos);
        cl.rbuf.erase(0, pos + 1);
        if (line.empty()) continue;

        std::string req_id;
        try {
            json req = json::parse(line);
            req_id = req.value("id", "");
            std::string method = req.value("method", "");
            json params = req.value("params", json::object());

            std::string err;
            // agent_status manages agent_active itself — wrapping it in
            // begin/done would clear the message it just set.
            bool manages_agent = (method == "agent_status");
            if (!manages_agent) agent_begin(state, method);
            json result = dispatch(state, method, params, err, cl.fd, req_id);
            bool is_async = result.is_object() && result.value("__async", false);
            if (!is_async) {
                // Close auto-batch and attach state diff
                if (g_auto_batched && g_in_batch) {
                    if (err.empty()) history_push(state, g_batch_label);
                    g_in_batch     = false;
                    g_auto_batched = false;
                    g_batch_label.clear();
                    g_batch_state  = nullptr;
                    if (err.empty()) {
                        // quiet: keep the handler's own payload (plus an ok
                        // ack) instead of replacing it with the full project
                        // dump — verbose mutation responses cost agents
                        // thousands of tokens per call, and the replacement
                        // also swallowed useful returns like add_clip's
                        // {"clip": n}.
                        // Tolerant parse: clients sometimes send "true" as a
                        // string; value() would throw a type error on that.
                        bool quiet = false;
                        if (params.contains("quiet")) {
                            const auto& q = params["quiet"];
                            quiet = q.is_boolean() ? q.get<bool>()
                                  : (q.is_string() && q.get<std::string>() == "true");
                        }
                        if (quiet) {
                            if (!result.is_object()) result = json::object();
                            result["ok"] = true;
                        } else {
                            result = state_to_json(state);
                        }
                    }
                }
                if (!err.empty()) {
                    send_err_id(cl.fd, req_id, err);
                } else {
                    send_ok_id(cl.fd, req_id, result);
                }
                if (!manages_agent) agent_done();
            }
        } catch (const json::exception& e) {
            json r; r["id"] = req_id; r["error"] = std::string("JSON parse error: ") + e.what();
            send_json(cl.fd, r);
        } catch (const std::exception& e) {
            json r; r["id"] = req_id; r["error"] = std::string("internal error: ") + e.what();
            send_json(cl.fd, r);
        }
    }
}

// ── Public API ────────────────────────────────────────────────────────────────

void ipc_server_start() {
    // Test rig escape hatches: a second instance for measurement/debugging
    // must not unlink+steal the live app's socket — disable entirely, or give
    // the rig its own socket path (raw-socket IPC works against it).
    if (getenv("PMS_NO_IPC")) {
        fprintf(stdout, "[ipc] disabled (PMS_NO_IPC)\n");
        return;
    }
    const char* sock_override = getenv("PMS_SOCK");
    g_sock_path = sock_override && *sock_override
                ? sock_override : "/tmp/pop-maker-studio.sock";

    // Remove stale socket
    ::unlink(g_sock_path.c_str());

    g_srv_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_srv_fd < 0) { perror("[ipc] socket"); return; }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, g_sock_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(g_srv_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[ipc] bind"); ::close(g_srv_fd); g_srv_fd = -1; return;
    }
    if (::listen(g_srv_fd, 8) < 0) {
        perror("[ipc] listen"); ::close(g_srv_fd); g_srv_fd = -1; return;
    }
    set_nonblock(g_srv_fd);

    fprintf(stdout, "[ipc] listening on %s\n", g_sock_path.c_str());
}

// Republish the saved (.pms v72) analysis request on project load: cached
// analysis publishes synchronously (first frame renders with it); a cache
// miss starts the background analysis with progress like analyze_audio.
void audio_analysis_republish(AppState& state) {
    const auto rq = state.audio_request;
    if (!rq.active) return;
    if (s_audio_analysis.running.load()) return;
    if (rq.from_json) {
        if (rq.json_path.empty() || !std::filesystem::exists(rq.json_path)) return;
        auto a = std::make_shared<AudioAnalysis>();
        std::string lerr;
        if (!audio_analysis_load_json(rq.json_path, *a, &lerr)) return;
        state.audio_analysis = std::move(a);
        state.beats.assign(state.audio_analysis->beats.begin(),
                           state.audio_analysis->beats.end());
        state.beat_bpm = state.audio_analysis->bpm;
        return;
    }
    if (rq.audio_path.empty() || !std::filesystem::exists(rq.audio_path)) return;
    AudioAnalysisOptions opt;
    opt.lyrics = rq.lyrics;
    opt.has_range = rq.has_range;
    opt.range_t0 = rq.range_t0;
    opt.range_t1 = rq.range_t1;
    opt.separate_stems = rq.separate;
    opt.stems_dir = rq.stems_dir;
    analysis_start(state, rq.audio_path, opt);
}

void ipc_server_poll(AppState& state) {
    // v2 analysis publish: the analyze_audio worker never writes AppState
    // itself; it queues the immutable result here and the UI thread swaps
    // the pointer (plus legacy beats/bpm fields) once per frame.
    {
        std::shared_ptr<const AudioAnalysis> pub;
        {
            std::lock_guard<std::mutex> lk(s_aa_pub_mu);
            pub = std::move(s_aa_pub);
            s_aa_pub.reset();
        }
        if (pub) {
            state.audio_analysis = std::move(pub);
            state.beats.assign(state.audio_analysis->beats.begin(), state.audio_analysis->beats.end());
            state.beat_bpm = state.audio_analysis->bpm;
        }
    }
    bench_tick(state);
    if (g_srv_fd < 0) return;

    // Accept new connections
    for (;;) {
        int fd = ::accept(g_srv_fd, nullptr, nullptr);
        if (fd < 0) break;
        set_nonblock(fd);
        g_clients.push_back({fd, {}});
    }

    // Process existing clients
    for (auto& cl : g_clients) {
        if (cl.fd >= 0) process_client(cl, state);
    }

    // Remove disconnected clients
    g_clients.erase(
        std::remove_if(g_clients.begin(), g_clients.end(),
                       [](const Client& c){ return c.fd < 0; }),
        g_clients.end());
}
// ── th/perf bench main-loop driver ────────────────────────────────────────────
void ipc_wait_for_request(int timeout_ms, int display_fd) {
    // +1 for the listen fd; cap clients so one pathological burst can't blow
    // the stack (extra fds just wait for the timeout instead of waking us).
    constexpr size_t kCap = 66;
    size_t ncli = g_clients.size();
    if (ncli > kCap - 2) ncli = kCap - 2;
    struct pollfd fds[kCap];
    size_t n = 0;
    if (g_srv_fd >= 0) {
        fds[n].fd = g_srv_fd; fds[n].events = POLLIN; fds[n].revents = 0; ++n;
    }
    if (display_fd >= 0) {
        fds[n].fd = display_fd; fds[n].events = POLLIN; fds[n].revents = 0; ++n;
    }
    for (size_t i = 0; i < ncli; ++i) {
        int fd = g_clients[i].fd;
        if (fd < 0) continue;
        fds[n].fd = fd; fds[n].events = POLLIN; fds[n].revents = 0; ++n;
    }
    if (n == 0) return;
    (void)::poll(fds, (nfds_t)n, timeout_ms);
}
static double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, (size_t)(p * v.size()))];
}
static void bench_finish(AppState& state) {
    double wall = now_s() - state.bench_t0;
    json r;
    r["frames"] = state.bench_frames;
    r["wall_s"] = wall;
    {
        auto v = s_bench_frames;
        std::sort(v.begin(), v.end());
        auto q = [&](double p) -> double {
            return v.empty() ? 0.0 : v[std::min(v.size() - 1, (size_t)(p * v.size()))];
        };
        r["ui_frame_ms"] = {{"p50", q(0.5)}, {"p95", q(0.95)},
                            {"p99", q(0.99)},
                            {"max", v.empty() ? 0.0 : v.back()},
                            {"n", (int)v.size()}};
    }
    if (s_bench_kind == 0) {
        r["seeks"] = (int)s_bench_lat.size();
        r["correct_frame_ms"] = {{"p50", pct(s_bench_lat, 0.5)},
                                 {"p95", pct(s_bench_lat, 0.95)},
                                 {"n", (int)s_bench_lat.size()}};
        state.pending_seek = -1.f;
        state.scrub_active = false;
    } else {
        // Dropped frames: expected vs presented at ~60 fps.
        // th/perf-finish: headless rigs often have no audio device, so the
        // audio clock never advances and the playhead (wall-clock fallback in
        // app.cpp) is the only valid progress signal. When neither advanced
        // (adv < 1 frame), the drop metric is INVALID, not zero — report
        // explicitly instead of a meaningless 0.06%.
        double adv = (double)state.playhead - (double)state.bench_play_t0;
        if (adv < 0.0) adv = 0.0;
        double expect = wall * 60.0;
        double shown = (double)state.bench_frames;
        r["playhead_advance_s"] = adv;
        r["expected_frames"] = expect;
        r["presented_frames"] = shown;
        if (adv < 1.0 / 60.0 && shown <= expect) {
            r["dropped_frames"] = nullptr;
            r["dropped_pct"] = nullptr;
            r["dropped_note"] = "audio clock did not advance headless (no audio device); "
                "playhead fallback also stalled — drop metric invalid, use ui_frame_ms + presented_frames";
        } else {
            double dropped = expect - shown;
            if (dropped < 0.0) dropped = 0.0;
            r["dropped_frames"] = dropped;
            r["dropped_pct"] = expect > 0.0 ? 100.0 * dropped / expect : 0.0;
        }
        if (state.playing) { state.playing = false; audio_pause(); }
    }
    state.bench_running = false;
    state.pending_seek = -1.f;
    s_bench_t0_wall = 0.0;  // disarm the no-present guard
    int fd = s_bench_fd;
    std::string id = s_bench_id;
    s_bench_fd = -1; s_bench_id.clear();
    s_bench_seeks.clear();
    send_ok_id(fd, id, r);
    agent_done();
    fd_mark_free(fd);
}
static void bench_tick(AppState& state) {
    double now = now_s();
    // Per-frame UI frame-time sample (main-loop cadence incl. vsync).
    if (s_bench_last_frame_t > 0.0 && state.bench_running) {
        double dt = (now - s_bench_last_frame_t) * 1000.0;
        if (dt > 0.0 && dt < 5000.0) s_bench_frames.push_back(dt);
    }
    s_bench_last_frame_t = now;
    if (!state.bench_running) return;
    state.bench_frames++;
    // th/perf-finish: present heartbeat for the no-present guard. The canvas
    // hook stamps last_shown_t after every presented frame; any advance means
    // the preview is drawing (vs the setup-screen-no-draw failure mode).
    if (state.last_shown_t > s_bench_last_present_t)
        s_bench_last_present_t = state.last_shown_t;
    // No-present guard: fail loudly instead of returning zeros when the
    // preview never presents (headless no-draw failure mode).
    if (s_bench_t0_wall > 0.0 && s_bench_last_present_t < s_bench_t0_wall &&
        (now - s_bench_t0_wall) > 1.0) {
        std::string detail = "preview canvas presented no frames within 1 s — "
            "is the app in the studio (draw_preview running)? Launch headless with "
            "`--open <project>` (which skips the model setup screen), a 1920x1080 "
            "Xvfb screen, and a clean imgui.ini (delete it or use a fresh HOME); "
            "see BENCHMARKS.md.";
        state.bench_running = false;
        state.pending_seek = -1.f;
        if (s_bench_kind == 0) state.scrub_active = false;
        else if (state.playing) { state.playing = false; audio_pause(); }
        s_bench_t0_wall = 0.0;
        int gfd = s_bench_fd;
        std::string gid = s_bench_id;
        s_bench_fd = -1; s_bench_id.clear();
        s_bench_seeks.clear();
        send_err_id(gfd, gid, detail);
        agent_done();
        fd_mark_free(gfd);
        return;
    }
    // Correct-frame tracking: the pending seek's target is "on screen" once
    // the presented playhead reaches it (draw used the new playhead).
    if (state.last_shown_playhead == state.last_seek_to && state.last_seek_t > 0.0 &&
        !s_bench_lat.empty() && s_bench_lat.back() < 0.0) {
        s_bench_lat.back() = (now - state.last_seek_t) * 1000.0;
    }
    if (s_bench_kind == 0) {
        double t = now - state.bench_t0;
        // Issue seeks at rate_hz; coalesce to one applied per UI frame.
        while (s_bench_remaining > 0 && t >= s_bench_next) {
            size_t idx = s_bench_seeks.size() - (size_t)s_bench_remaining;
            float target = s_bench_seeks[idx];
            state.pending_seek = target;  // applied pre-render (one per frame)
            state.scrub_active = true;
            state.last_seek_t = now;
            state.last_seek_to = target;
            s_bench_lat.push_back(-1.0);  // placeholder; filled when presented
            s_bench_remaining--;
            s_bench_next += s_bench_interval;
        }
        if (s_bench_remaining <= 0) {
            // Settle: wait until the last seek presents (or 2 s cap), then finish.
            bool last_shown = (!s_bench_lat.empty() && s_bench_lat.back() >= 0.0);
            if (last_shown || (now - state.last_seek_t) > 2.0) {
                // Drop unpresented placeholders (shouldn't happen past the cap).
                s_bench_lat.erase(
                    std::remove_if(s_bench_lat.begin(), s_bench_lat.end(),
                                   [](double v) { return v < 0.0; }),
                    s_bench_lat.end());
                bench_finish(state);
            }
        }
    } else {
        if ((now - state.bench_t0) >= s_bench_interval) bench_finish(state);
    }
}

void ipc_server_stop() {
    for (auto& cl : g_clients) if (cl.fd >= 0) { ::close(cl.fd); cl.fd = -1; }
    g_clients.clear();

    if (g_srv_fd >= 0) { ::close(g_srv_fd); g_srv_fd = -1; }
    if (!g_sock_path.empty()) ::unlink(g_sock_path.c_str());

    if (g_in_batch) { g_in_batch = false; g_auto_batched = false; g_batch_state = nullptr; }
}
