// app.cpp — the desktop app frame: root window + screen dispatch. All core
// state machinery moved to src/app_state.cpp (engine) in the Phase 0 split.
#include "app.h"
#include "history.h"
#include "paths.h"
#include "audio.h"
#include "video.h"
#include "transcribe.h"
#include "render.h"
#include "fx_shader.h"
#include "body_fx.h"
#include "presets.h"
#include "runtime_fx.h"
#include "recorder.h"
#include "video_recorder.h"
#include "av_measure.h"
#include "ipc_server.h"
#include "agent_harness.h"
#include "globals.h"
#include "ui/commands.h"
#include "ui/kit/kit.h"
#include "ui/palette.h"
#include "ui/panel_terminal.h"
#include "ui/prefs.h"
#include "ui/project_actions.h"
#include "ui/screens.h"
#include "ui/settings.h"
#include "ui/shell.h"
#include "ui/studio_tick.h"
#include "ui/workspace_makeup.h"
#include "ui/studio_shared.h"   // last_playable_time
#include "engine_runtime.h"
#include <imgui.h>
#include <algorithm>
#include <chrono>
#include <cmath>


void app_init(AppState& state) {
    app_register_engine_hooks();
    kit::init();
    audio_init();
    render_init_fonts();
    fx_shader_init();
    body_fx_init();   // compile the body-FX shaders (RemoveBackground, etc.) — was
                      // never called, so every body-FX brick silently no-op'd (prog=0)
    state.user_presets = presets_load_user();
    std::string effects_dir = g_managed_dir + "/effects";
    runtime_fx_init(effects_dir);
    ipc_server_start();
    // Baseline snapshot: history_undo() can't step back past entry 0, so
    // without this the first edit of a session is never undoable.
    history_push(state, "Session start");
}

void app_frame(AppState& state) {
    ImGuiIO& io = ImGui::GetIO();
    // All engine worker pumps live in one heartbeat now (engine_runtime) —
    // shared with the C ABI's pms_tick. GL is current here.
    engine_tick(state, io.DeltaTime, /*gl_ready=*/true);

    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::SetNextWindowBgAlpha(1.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.f, 0.f});
    ImGui::Begin("##root", nullptr,
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize   |
        ImGuiWindowFlags_NoMove     |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse
    );
    ImGui::PopStyleVar();  // WindowPadding

    // Transport loop: cycle the loop brace region (or the whole timeline when no
    // region is set) seamlessly while playing. The record bricks own the audio
    // loop region when active, so defer to them.
    float loop_lo = 0.f, loop_hi = state.duration;
    loop_region(state, loop_lo, loop_hi);
    bool transport_loop = state.loop_play && loop_hi > loop_lo &&
                          !recorder_active() && !vrecorder_active();
    if (transport_loop && state.playing) {
        // Drive the audio engine's sample-accurate wrap so the master clock
        // (and the playhead derived from it) loops with no seam. Re-set each
        // frame so a region/duration change mid-loop is picked up immediately.
        audio_set_loop(loop_lo, loop_hi);
    } else if (audio_loop_active() && !recorder_active() && !vrecorder_active()) {
        // Loop turned off / playback stopped → drop our transport loop region
        // (never a recorder's — those clear it themselves on stop).
        audio_clear_loop();
    }

    // Keep state.duration covering all content. It's set ad-hoc on import /
    // typography and goes stale when a clip is dragged to a later start or a
    // second clip extends past it — which pinned the playhead at the old length
    // (couldn't scrub or play past ~30s) and made exports mismatch the real
    // content. Grow only, so deleting a clip never silently truncates the project.
    for (const auto& tr : state.tracks)
        for (const auto& c : tr.clips)
            if (c.end > state.duration) state.duration = c.end;

    // th/perf: apply one coalesced bench/drag seek per UI frame (latest wins).
    // bench_tick() (inside ipc_server_poll below) only ever *queues* into
    // pending_seek, so N seeks landing between frames collapse to one apply.
    if (state.pending_seek >= 0.f && !state.playing) {
        state.playhead = state.pending_seek;
        state.pending_seek = -1.f;
        state.scrub_changed = true;
        audio_seek(state.playhead);
    }
    // Update playhead BEFORE rendering so the video frame shown this cycle
    // matches the audio position this cycle, not last cycle's.
    if (state.playing) {
        float pos;
        static bool s_no_sound = false;   // the wall clock keeps time
        const AudioClock clock = audio_clock();
        if (clock == AudioClock::Running) {
            if (s_no_sound) audio_seek(state.playhead);   // the device came late: join in where we are
            s_no_sound = false;
            pos = audio_position() - audio_latency();
            if (pos < 0.f) pos = 0.f;
        } else if (clock == AudioClock::Starting) {
            pos = state.playhead;
            state.play_start_pos  = pos;
            state.play_start_wall = std::chrono::steady_clock::now();
        } else {
            s_no_sound = true;
            using namespace std::chrono;
            double elapsed = duration<double>(steady_clock::now() - state.play_start_wall).count();
            if (elapsed < 0.0) elapsed = 0.0;
            pos = state.play_start_pos + (float)elapsed;
        }
        if (transport_loop) {
            // The audio clock already wraps when sound is playing; this also
            // covers the silent (wall-clock) path, where pos grows unbounded.
            // Wrap at the region end → region start (playback before the region
            // plays in, then cycles — matches Ableton). Re-anchor the wall-clock
            // origin on wrap so drift can't accumulate.
            if (pos >= loop_hi) {
                pos = loop_lo + fmodf(pos - loop_lo, loop_hi - loop_lo);
                state.play_start_pos  = pos;
                state.play_start_wall = std::chrono::steady_clock::now();
                audio_seek(pos);
            }
            state.playhead = pos;
        } else {
            state.playhead = pos;
            // No end-of-project auto-stop while a loop region cycles (record
            // brick): the brick may extend past current content, and the wrap
            // keeps the playhead inside the loop anyway.
            if (!audio_loop_active() &&
                state.duration > 0.f && state.playhead >= state.duration) {
                // Park on the last real frame, not the exclusive end (which shows
                // nothing) — so playing to the end leaves the last frame on screen.
                state.playhead = last_playable_time(state);
                state.playing  = false;
                audio_pause();
                audio_seek(0.f);
            }
        }
    }
    // (export pickup / render tick / fx hot-reload run inside engine_tick)
    ipc_server_poll(state);

    if (!state.models_ready && !state.models_skipped) ui_setup(state);
    if (state.models_ready || state.models_skipped) {
        if (!state.in_studio && shell_workspace() == Workspace::Makeup) {
            commands_shortcuts(state);
            shell_draw(state);
            palette_draw(state);
        } else if (!state.in_studio) {
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_2) && !io.WantTextInput) shell_show(Workspace::Makeup);
            ui_home(state);
        } else {
            autosave_tick(state, io.DeltaTime);   // periodic crash-recovery write
            commands_shortcuts(state);
            studio_tick(state);
            shell_draw(state);
            palette_draw(state);
        }
    }
    if (state.splash_timer > 0.f) {
        ui_splash(state);
        state.splash_timer -= fminf(io.DeltaTime, 0.05f);
    }
    settings_draw(state);
    project_guard_draw(state);
    posters_tick(state);
    prefs_tick();
    ImGui::End();
}

void app_shutdown(AppState& state) {
    g_shutdown.store(true);
    recovery_clear();       // clean exit → no crash-recovery file to offer next launch
    agent_shutdown();
    ipc_server_stop();
    vrecorder_shutdown();   // kill the camera-capture child so it isn't orphaned
    workspace_makeup_shutdown();
    av_measure_shutdown();  // join any in-flight A/V-offset measurement
    runtime_fx_shutdown();
    audio_shutdown();
    video_close();
    transcribe_cancel();
    fx_shader_shutdown();
    terminal_panel_shutdown();
    kit::shutdown();
    prefs_flush();
    (void)state;
}

