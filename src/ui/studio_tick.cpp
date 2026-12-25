// studio_tick.cpp — per-frame upkeep of the open project that has no pixels of
// its own: file drops, preview decoders and proxies, finished background jobs,
// and the clip list handed to the audio engine.
#include "studio_tick.h"
#include "shell.h"
#include "studio_shared.h"
#include "canvas.h"
#include "timeline.h"
#include "panel_agent.h"
#include "panel_media.h"
#include "panel_terminal.h"
#include "pipeline.h"
#include "../audio.h"
#include "../bg_remove.h"
#include "../globals.h"
#include "../history.h"
#include "../noise_reduce.h"
#include "../proxy.h"
#include "../recorder.h"
#include "../transcribe.h"
#include "../vc_job.h"
#include "../video.h"
#include "../video_recorder.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>

namespace fs = std::filesystem;

// "Hear effects" sync: keep the live monitor chain matched to the record
// brick's audio FX (the recording target, else the selected Record brick,
// else the first one). Rebuilds only when the effective chain changes.
static void monitor_chain_sync(AppState& state) {
    static uint64_t s_last_chain_hash = 0;
    if (!audio_capture_active() || !audio_monitor_fx_get()) {
        if (s_last_chain_hash) { audio_monitor_chain_set({}); s_last_chain_hash = 0; }
        return;
    }
    // Both record bricks monitor through this chain — Audio Record and Video
    // Record (its mic) share the same "Hear effects" path and the same coupled
    // audio-FX. Treat either as a candidate, else a Video Rec brick's effects
    // are never heard while monitoring.
    auto is_rec = [](ClipType t) {
        return t == ClipType::Record || t == ClipType::VideoRecord;
    };
    int bti = -1, bci = -1;
    for (int ti = 0; ti < (int)state.tracks.size() && bti < 0; ++ti)
        for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci)
            if (is_rec(state.tracks[ti].clips[ci].clip_type) &&
                (recorder_is_target(ti, ci) || vrecorder_is_target(ti, ci)))
                { bti = ti; bci = ci; break; }
    if (bti < 0 && state.selected_track >= 0 &&
        state.selected_track < (int)state.tracks.size() &&
        state.selected_clip >= 0 &&
        state.selected_clip < (int)state.tracks[state.selected_track].clips.size() &&
        is_rec(state.tracks[state.selected_track].clips[state.selected_clip].clip_type)) {
        bti = state.selected_track; bci = state.selected_clip;
    }
    if (bti < 0)
        for (int ti = 0; ti < (int)state.tracks.size() && bti < 0; ++ti)
            for (int ci = 0; ci < (int)state.tracks[ti].clips.size(); ++ci)
                if (is_rec(state.tracks[ti].clips[ci].clip_type))
                    { bti = ti; bci = ci; break; }

    // The monitor is fed from the SAME windows the take/export use, gated on the
    // live playhead: each coupled FX activates over its own span with the same
    // edge crossfades as playback — whether you're recording, playing, or just
    // scrubbing. So "what you monitor is what the take becomes", and to dial in
    // / preview an effect you park the playhead inside its brick (a brick that
    // spans the whole take is "always on"). The segments don't change as the
    // playhead moves, so this rebuilds only when a brick is edited; the audio
    // thread does the per-sample span gating.
    std::vector<AudioFXSegment> win_segs;
    float brick_start = 0.f;
    uint64_t h = 1469598103934665603ull;
    if (bti >= 0) {
        const Clip& rbrick = state.tracks[bti].clips[bci];
        brick_start = rbrick.start;
        auto segs = collect_audio_fx_segments(state, bti, rbrick);
        for (auto& sg : segs) {
            if (!sg.fx.any_active()) continue;
            win_segs.push_back(sg);
            h = (h ^ audio_fx_hash(sg.fx)) * 1099511628211ull;
            // Window bounds feed the hash so moving/resizing a brick rebuilds.
            h = (h ^ (uint64_t)(sg.t0 * 1000.f)
                   ^ ((uint64_t)(sg.t1 * 1000.f) << 21)) * 1099511628211ull;
        }
    }
    if (h != s_last_chain_hash) {
        audio_monitor_chain_set_seg(win_segs, brick_start);
        s_last_chain_hash = h;
    }
}

// Natural ("01, 02, 10" not "01, 10, 2") filename order for multi-file drops, so
// numbered b-roll sequences in the right order. Case-insensitive; compares digit
// runs by numeric value with leading zeros ignored.
static bool natural_less(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        bool da = isdigit((unsigned char)a[i]), db = isdigit((unsigned char)b[j]);
        if (da && db) {
            size_t i2 = i, j2 = j;
            while (i2 < a.size() && isdigit((unsigned char)a[i2])) ++i2;
            while (j2 < b.size() && isdigit((unsigned char)b[j2])) ++j2;
            size_t ia = i; while (ia + 1 < i2 && a[ia] == '0') ++ia;
            size_t ja = j; while (ja + 1 < j2 && b[ja] == '0') ++ja;
            size_t la = i2 - ia, lb = j2 - ja;
            if (la != lb) return la < lb;                       // longer number = larger
            int c = a.compare(ia, la, b, ja, lb);
            if (c != 0) return c < 0;
            i = i2; j = j2;
        } else {
            char ca = (char)tolower((unsigned char)a[i]);
            char cb = (char)tolower((unsigned char)b[j]);
            if (ca != cb) return ca < cb;
            ++i; ++j;
        }
    }
    return (a.size() - i) < (b.size() - j);
}

void studio_tick(AppState& state) {
    // Stop scrub audio once the blip window expires.
    if (s_scrub_until > 0.0 && ImGui::GetTime() >= s_scrub_until && !state.playing) {
        audio_pause();
        s_scrub_until = 0.0;
    }

    // Keep state.duration in sync with actual clip content every frame.
    if (!state.tracks.empty()) {
        float pe = project_end(state);
        if (pe > 0.01f) state.duration = pe;
    }

    // Handle OS drop — SRT, audio, or video.
    // If the terminal is focused, all drops belong to it so the studio
    // handler stands down. The terminal panel will inject the path at the
    // shell prompt later this frame.
    extern std::string g_dropped_file;
    extern std::vector<std::string> g_drop_batch;
    bool term_claims_drop  = state.terminal_open && terminal_is_focused();
    bool agent_claims_drop = state.agent_panel_open && agent_input_is_focused();
    bool editor_owns_drop  = !term_claims_drop && !agent_claims_drop;
    // A "batch" drop is multiple files, or a single folder. Those go to the Bin
    // (and sequence over a track) rather than single-clip placement below.
    bool is_batch_drop = g_drop_batch.size() > 1 ||
                         (g_drop_batch.size() == 1 && path_is_dir(g_drop_batch[0]));
    if (!g_dropped_file.empty() && editor_owns_drop && !is_batch_drop) {
        const std::string& dp = g_dropped_file;
        fs::path fp(dp);
        std::string ext = fp.extension().string();
        for (auto& c : ext) c = (char)tolower((unsigned char)c);

        if (ext == ".srt") {
            // Parse SRT and place clips on hovered track or a new track.
            auto clips = parse_srt(dp);
            if (!clips.empty()) {
                int target = -1;
                if (s_tl_hover_track >= 0 && s_tl_hover_track < (int)state.tracks.size()) {
                    target = s_tl_hover_track;
                    Track& tr = state.tracks[target];
                    tr.clips.insert(tr.clips.end(), clips.begin(), clips.end());
                } else {
                    Track t;
                    t.name = fp.stem().string();
                    t.clips = clips;
                    state.tracks.insert(state.tracks.begin(), std::move(t));
                    target = 0;
                }
                s_drop_flash_track = target;
                s_drop_flash_t     = 0.6f;
                history_push(state, "Import subtitles " + fp.filename().string());
            }
        } else if (is_image_path(dp)) {
            // Dropped image: 5-second clip at playhead on an empty track
            // (new track at top only when none is free), same as Browse
            recent_media_push(dp, MediaKind::Image);
            bin_add(state, dp);
            Clip cl;
            cl.clip_type = ClipType::Video;
            cl.text      = dp;
            cl.source_id = dp;
            cl.start     = state.playhead;
            cl.end       = cl.start + 5.f;
            int target = find_empty_track(state);
            if (target < 0) {
                Track nt; nt.name = fp.stem().string();
                state.tracks.insert(state.tracks.begin(), std::move(nt));
                target = 0;
            }
            state.tracks[target].clips.push_back(cl);
            state.selected_track = target;
            state.selected_clip  = (int)state.tracks[target].clips.size() - 1;
            proxy_start(dp);
            int slot = slot_for_video(state, clip_slot_key(dp, cl.start), dp);
            if (slot >= 0) video_open_still(slot, proxy_still_path(dp));
            state.video_loaded = true;
            s_drop_flash_track = target;
            s_drop_flash_t     = 0.6f;
            history_push(state, "Import image: " + fp.filename().string());
        } else if (is_audio_file(dp)) {
            bool is_vid = (ext==".mp4"||ext==".mov"||ext==".mkv"||ext==".avi"||ext==".webm");
            ClipType drop_ct = is_vid ? ClipType::Video : ClipType::Audio;
            bin_add(state, dp);

            if (s_tl_hover_track >= 0 && s_tl_hover_track < (int)state.tracks.size()) {
                add_clip_to_track(state, s_tl_hover_track, dp, drop_ct, /*reveal=*/false);
                if (state.audio_path.empty()) {
                    state.audio_path = dp;
                    audio_load(dp);
                    if (state.duration <= 0.f) state.duration = audio_duration();
                }
                s_drop_flash_track = s_tl_hover_track;
            } else {
                import_file(state, dp);
                s_drop_flash_track = (int)state.tracks.size() - 1;
            }
            s_drop_flash_t = 0.6f;
        }
        g_dropped_file.clear();
    }

    // ── Multi-file / folder drop on the editor ────────────────────────────────
    // Every dropped media file lands in the Bin (folders expand to their media).
    // When the cursor is over a timeline track, also lay the visual media
    // end-to-end on that track from the playhead — a quick sequence — in natural
    // filename order. Off-track, it's Bin-only (the "gather assets" path).
    if (is_batch_drop && editor_owns_drop) {
        std::vector<std::string> media;
        bool had_dir = false;
        for (auto& p : g_drop_batch) {
            if (path_is_dir(p)) {
                had_dir = true;
                for (auto& f : dir_media_files(p)) media.push_back(f);
            } else if (is_media_path(p)) {
                media.push_back(p);
            }
        }
        std::sort(media.begin(), media.end(), natural_less);
        for (auto& m : media) bin_add(state, m);   // ensure binned (covers single-folder)

        bool over_track = s_tl_hover_track >= 0 &&
                          s_tl_hover_track < (int)state.tracks.size();
        if (over_track) {
            int target = s_tl_hover_track;
            float cursor = state.playhead;
            int placed = 0;
            for (auto& m : media) {
                if (kind_for_path(m) == MediaKind::Audio) continue;  // audio stays in the Bin
                float dur = video_probe_duration(m);                 // images → 0 → default
                if (dur <= 0.f) dur = is_image_path(m) ? 5.f : 4.f;
                Clip cl;
                cl.clip_type = ClipType::Video;
                cl.text = m; cl.source_id = m;
                cl.start = cursor; cl.end = cursor + dur;
                state.tracks[target].clips.push_back(cl);
                proxy_start(m);
                int slot = slot_for_video(state, clip_slot_key(m, cl.start), m);
                if (slot >= 0) video_open_still(slot, proxy_still_path(m));
                cursor += dur; ++placed;
            }
            if (placed > 0) {
                state.video_loaded = true;
                s_drop_flash_track = target;
                s_drop_flash_t     = 0.6f;
                history_push(state, "Add " + std::to_string(placed) + " clips to " + state.tracks[target].name);
            }
        }
        // A dropped directory dumps its media into the Bin — surface it by
        // switching the panel to the Bin tab so the user sees what landed.
        if (had_dir) shell_open_library(PanelView::LibBin);

        g_dropped_file.clear(); // a single-folder drop set this; we handled it
        g_drop_batch.clear();   // consumed; don't let it linger to the agent path
    }

    // Per-slot video open/upgrade — handles four states:
    //   1. Already on the Proxy tier        → nothing to do (steady state)
    //   2. Proxy ready, slot is Still/Native → upgrade to Proxy (fastest scrub)
    //   3. No proxy yet, slot unopened       → open Native (libav direct decode)
    //                                          for instant preview, fall back to
    //                                          Still placeholder if libav can't
    //                                          open the file
    // Images never get an MJPEG proxy — skip them to avoid per-frame ffprobe spawns.
    for (int slot = 0; slot < MAX_VIDEO_SLOTS; ++slot) {
        const std::string& key = state.proxy_paths[slot];
        if (key.empty()) continue;
        if (video_source(slot) == PreviewSource::Proxy) continue;  // terminal state

        std::string src = source_from_key(key);
        if (is_animated_image(src)) {
            // GIF: decode to full-res RGBA frames once (lossless + alpha) and show
            // the frame at the playhead — no lossy mp4 conform / intermediate that
            // softened them and dropped transparency.
            if (!video_is_gif(slot)) video_open_gif(slot, src);
            continue;
        }
        if (is_image_path(src) && !is_animated_image(src)) {
            // Still images never get an MJPEG proxy — keep them out of the
            // generic native/proxy logic below (per-frame libav opens).
            // Animated images (.gif) fall through to the proxy path so they
            // play instead of freezing on frame 0.
            // Still is their terminal state; repair both Closed slots (the add-time open
            // races the background still generator for brand-new files) and
            // slots stuck in Native (libav opens a PNG as a one-frame video,
            // then every decode past t=0 fails and the clip renders blank).
            if (video_source(slot) != PreviewSource::Still) {
                // A still image is already an image — open the ORIGINAL at full
                // quality (PNG keeps its alpha), no lossy/downscaled JPEG still.
                video_open_still(slot, src);
                if (video_source(slot) != PreviewSource::Still) {
                    // Only formats stb_image can't read (HEIC/WEBP/TIFF) get here
                    // — fall back to the converted still proxy.
                    std::string still = proxy_still_path(src);
                    if (fs::exists(still)) {
                        video_open_still(slot, still);
                    } else {
                        // Still missing entirely (generation failed once, or the
                        // file was deleted). proxy_start regenerates it for images
                        // in a background thread, but has no in-flight dedup —
                        // kick it once per source, not per frame.
                        static std::set<std::string> s_still_kicked;
                        if (s_still_kicked.insert(src).second) proxy_start(src);
                    }
                }
            }
            continue;
        }
        if (proxy_is_ready(src)) {
            ProxyInfo pi;
            if (!proxy_load(src, pi)) continue;
            video_open_intermediate(slot, pi);
            // Retry bg_remove for any clips that were waiting on this proxy
            for (int ti2 = 0; ti2 < (int)state.tracks.size(); ++ti2)
                for (int ci2 = 0; ci2 < (int)state.tracks[ti2].clips.size(); ++ci2) {
                    Clip& vc = state.tracks[ti2].clips[ci2];
                    if (vc.clip_type == ClipType::Video &&
                        vc.text == src &&
                        vc.bg_remove_status == BgRemoveStatus::WaitingForProxy)
                        bg_remove_start(state, ti2, ci2);
                }
            if (slot == 0) {
                state.proxy_ready = true;
                float pd = (float)video_info(0).duration;
                if (pd > 0.f) {
                    for (auto& tr : state.tracks)
                        for (auto& cl : tr.clips)
                            if (cl.clip_type == ClipType::Video && cl.text == src && cl.end < pd
                                && fabsf(cl.end - cl.start - 5.f) < 0.1f)
                                cl.end = pd;
                }
            }
        } else if (!video_is_open(slot)) {
            // Proxy not ready yet — open native (instant) and fall back to
            // still if libav can't read the file.
            if (!video_open_native(slot, src))
                video_open_still(slot, proxy_still_path(src));
        }
    }

    // GC slots whose clips have been deleted or moved.
    gc_video_slots(state);

    // Proxy queue: if nothing is generating, start the next pending clip.
    // Iterating every frame is cheap — proxy_is_ready is just two fs::exists calls.
    if (!proxy_is_generating()) {
        for (auto& tr : state.tracks) {
            bool started = false;
            for (auto& cl : tr.clips) {
                if (!clip_is_videolike_type(cl.clip_type)) continue;
                // Still images get no proxy; animated images (.gif) do.
                if (cl.text.empty() ||
                    (is_image_path(cl.text) && !is_animated_image(cl.text))) continue;
                if (!proxy_is_ready(cl.text)) {
                    // Corrupt/unreadable sources can never build a preview —
                    // skip instead of re-queueing them every frame (that
                    // looped ffmpeg against dead files endlessly).
                    if (!proxy_failure(cl.text).empty()) continue;
                    proxy_start(cl.text);
                    started = true;
                    break;
                }
            }
            if (started) break;
        }
    }

    // IPC may have added new video clips — refresh slots through the queue
    // (drains a few per frame with the progress banner when large). The old
    // synchronous reopen_video_slots here froze the UI for seconds when the
    // flag covered a whole project's worth of sources.
    if (state.proxy_scan_needed) {
        state.proxy_scan_needed = false;
        queue_video_slot_opens(state);
    }

    // Poll background removal and voice conversion jobs.
    bg_remove_poll(state);
    vc_poll(state);
    // Revert clips whose voice-convert FX was removed (brick deleted, chain
    // entry pulled, decoupled). Runs after vc_poll so a job that lands this
    // frame is reverted the same frame if its brick is already gone — no flash.
    vc_reconcile(state);

    // Poll noise reduction — on completion, set denoised WAV as playback source.
    {
        bool was_running = state.noise_reduce_running;
        noise_reduce_poll(state);
        if (was_running && !state.noise_reduce_running && !state.noise_reduce_output.empty()) {
            state.audio_path = state.noise_reduce_output;
            audio_load(state.audio_path);
        }
    }

    // Audio just finished loading while playing — start from current playhead
    {
        static bool s_was_loading = false;
        bool loading = audio_loading();
        if (s_was_loading && !loading && state.playing) {
            state.play_start_pos  = state.playhead;
            state.play_start_wall = std::chrono::steady_clock::now();
            audio_seek(state.playhead);
            audio_play();
        }
        s_was_loading = loading;
    }

    // Extract audio done → add Audio track directly below the source video track
    if (state.extract_done) {
        state.extract_done = false;
        if (!state.extract_wav_path.empty() && fs::exists(state.extract_wav_path)) {
            Track at;
            at.name = "Audio";
            AudioMeta meta;
            float dur = audio_probe(state.extract_wav_path, meta) ? meta.duration_secs : state.duration;
            Clip ac; ac.clip_type = ClipType::Audio;
            ac.start = 0.f; ac.end = dur; ac.text = state.extract_wav_path;
            at.clips.push_back(ac);
            // Insert directly below the source video track; fall back to bottom
            int insert_pos = (int)state.tracks.size();
            if (state.extract_source_track >= 0 &&
                state.extract_source_track < (int)state.tracks.size())
                insert_pos = state.extract_source_track + 1;
            audio_source_ensure(state.extract_wav_path);
            state.tracks.insert(state.tracks.begin() + insert_pos, std::move(at));
            state.extract_source_track = -1;
            history_push(state, "Extract audio from video");
        }
        state.extract_wav_path.clear();
    }

    // Pipeline done → apply grouping + save all SRTs + push history
    static PipelineStage last_stage = PipelineStage::Idle;
    if (last_stage != PipelineStage::Done &&
        state.pipeline.stage == PipelineStage::Done) {

        // Pipeline completion is data-only: load the transcript / save SRTs / add
        // the vocals track for SeparateOnly runs. It NEVER mutates the timeline
        // with lyric clips on its own — callers (UI buttons, MCP) decide what
        // to do next via state.pipeline_on_done.
        PipelineMode m = state.last_pipeline_mode;
        if (m == PipelineMode::TranscribeOnly) {
            state.lyrics_edits.clear();
            load_words_cache(state);
            // SRTs are no longer written here — subtitles render in-app on managed
            // tracks; an .srt is produced only on explicit export (export_ui).
        } else if (m == PipelineMode::Both) {
            state.lyrics_edits.clear();
            load_words_cache(state);
        } else if (m == PipelineMode::SeparateOnly &&
                   !state.vocals_path.empty() && fs::exists(state.vocals_path)) {
            bool already_present = false;
            for (auto& t : state.tracks)
                for (auto& c : t.clips)
                    if (c.text == state.vocals_path) { already_present = true; break; }
            if (!already_present) {
                Track vt; vt.name = "Vocals";
                AudioMeta vm;
                float vdur = audio_probe(state.vocals_path, vm) ? vm.duration_secs : state.duration;
                Clip vc; vc.clip_type = ClipType::Audio;
                vc.start = 0.f; vc.end = vdur; vc.text = state.vocals_path;
                vt.clips.push_back(vc);
                audio_source_ensure(state.vocals_path);
                state.tracks.push_back(std::move(vt));
            }
        }

        std::string stem = state.audio_path.empty() ? "audio"
            : fs::path(state.audio_path).stem().string();
        history_push(state, state.last_pipeline_mode == PipelineMode::SeparateOnly ? "Separate the vocals of " + stem : "Find the words of " + stem);
        run_beat_detect(state);
        run_envelope_extract(state);

        // Run the caller-supplied completion action exactly once, then clear it.
        // UI buttons set this to apply_subtitle_mode or a typography lay;
        // MCP trigger_pipeline leaves it null so the timeline stays clean.
        if (state.pipeline_on_done) {
            auto cb = std::move(state.pipeline_on_done);
            state.pipeline_on_done = {};
            cb(state);
        }
    }
    last_stage = state.pipeline.stage;

    // Loop recorder: drain mic, slice takes on the loop-cycle clock.
    // (recorder_tick / vrecorder_tick run in engine_tick)
    monitor_chain_sync(state);

    // Push clip snapshots to audio system every frame.
    // The callback reads these to position audio correctly — no separate volume hack needed.
    {
        std::vector<AudioClipDesc> vdescs, adescs;
        for (auto& tr : state.tracks) {
            if (tr.muted) continue;
            int tr_idx = (int)(&tr - state.tracks.data());
            for (auto& cl : tr.clips) {
                // Record brick: the selected take plays like an audio clip.
                // Takes record at speed 1, but in_point is honored so the left
                // handle trims the take (reveals/hides content) like every other
                // brick instead of sliding the take under a fixed edge — and it
                // matches collect_audio_fx_segments, which maps FX windows
                // through in_point. Muted while that brick is recording so the
                // previous pass doesn't bleed under the new one.
                if (cl.clip_type == ClipType::Record) {
                    int ci = (int)(&cl - tr.clips.data());
                    if (cl.muted || cl.rec_take_sel < 0 ||
                        cl.rec_take_sel >= (int)cl.rec_takes.size() ||
                        recorder_is_target(tr_idx, ci)) continue;
                    AudioClipDesc d;
                    d.track    = tr_idx;
                    d.tl_start = cl.start;    d.tl_end   = cl.end;
                    d.in_point = cl.in_point; d.speed    = 1.f;
                    d.volume   = cl.volume;   d.pan      = cl.pan;
                    d.fade_in  = cl.fade_in;  d.fade_out = cl.fade_out;
                    // Keyframed volume/pan animate in the live mix too (same as
                    // audio/video clips below — audio.cpp reads vol_keys/pan_keys).
                    if (auto it = cl.ktracks.find("volume"); it != cl.ktracks.end())
                        d.vol_keys = it->second;
                    if (auto it = cl.ktracks.find("pan"); it != cl.ktracks.end())
                        d.pan_keys = it->second;
                    d.path     = cl.rec_takes[cl.rec_take_sel];
                    // Converted voice substitutes the take, same as Audio clips
                    if (cl.vc_status == VcStatus::Ready && !cl.vc_out_path.empty())
                        d.path = cl.vc_out_path;
                    // Takes get audio FX bricks on the same track (autotune
                    // over takes), windowed to each brick's range.
                    {
                        std::vector<AudioFXSegment> segs;
                        if (cl.audio_fx.any_active()) {
                            AudioFX own = cl.audio_fx;
                            own.voice_convert_on = false;
                            // Window in source time (take speed 1), offset by
                            // in_point so the brick's own chain tracks a left
                            // trim — mirrors export_fx_segments().
                            if (own.any_active())
                                segs.push_back({cl.in_point,
                                                cl.in_point + (cl.end - cl.start), own});
                        } else {
                            segs = collect_audio_fx_segments(state, tr_idx, cl);
                        }
                        if (!segs.empty()) {
                            d.fx_segs = std::move(segs);
                            d.fx_hash = audio_fx_segments_hash(d.fx_segs);
                        }
                    }
                    adescs.push_back(d);
                    audio_source_ensure(d.path);
                    continue;
                }
                if (cl.text.empty() || cl.muted) continue;
                AudioClipDesc d;
                d.track    = tr_idx;
                d.tl_start = cl.start;    d.tl_end   = cl.end;
                d.in_point = cl.in_point; d.speed    = cl.speed;
                d.volume   = cl.volume;   d.pan      = cl.pan;
                d.fade_in  = cl.fade_in;  d.fade_out = cl.fade_out;
                if (auto it = cl.ktracks.find("volume"); it != cl.ktracks.end())
                    d.vol_keys = it->second;
                if (auto it = cl.ktracks.find("pan"); it != cl.ktracks.end())
                    d.pan_keys = it->second;
                // Use converted audio when voice conversion is ready
                if (cl.clip_type == ClipType::Audio
                    && cl.vc_status == VcStatus::Ready
                    && !cl.vc_out_path.empty()) {
                    d.path = cl.vc_out_path;
                } else {
                    d.path = cl.text;
                }
                {
                    // The clip's own AudioFX chain covers its whole range;
                    // otherwise audio FX bricks apply windowed to each
                    // brick's overlap with the clip.
                    std::vector<AudioFXSegment> segs;
                    if (cl.audio_fx.any_active()) {
                        AudioFX own = cl.audio_fx;
                        if (cl.vc_status == VcStatus::Ready) own.voice_convert_on = false;
                        if (own.any_active()) {
                            float spd = fmaxf(0.01f, cl.speed);
                            segs.push_back({cl.in_point,
                                            cl.in_point + (cl.end - cl.start) * spd,
                                            own});
                        }
                    } else {
                        segs = collect_audio_fx_segments(
                            state, (int)(&tr - state.tracks.data()), cl);
                    }
                    if (!segs.empty()) {
                        d.fx_segs = std::move(segs);
                        d.fx_hash = audio_fx_segments_hash(d.fx_segs);
                    }
                }
                if (clip_is_videolike_type(cl.clip_type) && !is_image_path(cl.text)) {
                    // Video clips and camera A/V takes (.mkv with mic audio) play
                    // their audio in the live mix; photo (.jpg) takes are silent.
                    vdescs.push_back(d);
                    audio_source_ensure(cl.text);
                } else if (cl.clip_type == ClipType::Audio) {
                    adescs.push_back(d);
                    audio_source_ensure(d.path);  // loads vc_out_path when Ready, cl.text otherwise
                }
            }
        }
        video_audio_clips_update(vdescs);
        audio_clips_update(adescs);
        audio_bus_bricks_update(collect_bus_bricks(state));
    }
}
