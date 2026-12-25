#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <GLFW/glfw3.h>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <unistd.h>

#include <deque>
#include <string>
#include <chrono>
#include <utility>
#include <vector>
#include <filesystem>

#include "app.h"
#include "history.h"
#include "ui/studio_shared.h"
#include "ipc_server.h"
#include "perf.h"
#include "paths.h"
#include "exit_log.h"
#include "ui/screens.h"      // autosave_now
#include "video.h"
#include "fx_shader.h"
#include "render.h"
#include "generated/fx_type_list.h"
#include "globals.h"
#include "stb_image_write.h"
#include "portrait_preview.h"
#include "ui/canvas.h"
#include "ui/kit/kit.h"
#include "ui/prefs.h"
#include "ui/shell.h"
#include "ui/timeline.h"
#include "ui/workspace_makeup.h"
#include "ui/project_actions.h"
#include "ui/panel_media.h"  // bin_add for drain_bin_pending()
#include "proxy.h"           // proxy_is_generating / proxy_ready_epoch
#include "transcribe.h"      // transcribe_running
#include "recorder.h"        // recorder_active
#include "video_recorder.h"  // vrecorder_active / vrecorder_monitor_get
#include "audio.h"           // audio_loading
#include <cmath>             // fabsf (animated-BG check)
#ifdef __linux__
#include <dlfcn.h>
#define GLFW_EXPOSE_NATIVE_X11
#define GLFW_EXPOSE_NATIVE_WAYLAND
#include <GLFW/glfw3native.h>
#undef None      // X11 macros that collide with our enums
#undef Always
#endif
namespace fs = std::filesystem;

// Definitions of globals declared in globals.h
std::string g_dropped_file;
std::vector<std::string> g_drop_batch;

// Drop queues. Single-file drops follow the legacy g_dropped_file path so the
// existing readers (screen_studio, screen_upload, panel_terminal) handle
// hover-track placement as before. Multi-file drops bypass that entirely and
// go straight to the bin, because "place all 5 files at the playhead on one
// track" is essentially never what the user wants — it just stacks them.
static std::deque<std::string> g_dropped_queue;   // single-file: one path per frame
static std::deque<std::string> g_bin_pending;     // multi-file: drained into AppState.bin

static void glfw_drop_callback(GLFWwindow*, int count, const char** paths) {
    if (count <= 0 || !paths) return;
    // Record every dropped path for focus-aware consumers (the agent chat stages
    // these as chips when its input is focused). Independent of the legacy
    // single/multi routing below, which still drives default placement/binning.
    for (int i = 0; i < count; ++i)
        if (paths[i] && paths[i][0]) g_drop_batch.emplace_back(paths[i]);

    if (count == 1) {
        if (paths[0] && paths[0][0])
            g_dropped_queue.emplace_back(paths[0]);
        return;
    }
    for (int i = 0; i < count; ++i) {
        if (paths[i] && paths[i][0])
            g_bin_pending.emplace_back(paths[i]);
    }
}

static void drain_dropped_queue() {
    if (!g_dropped_file.empty() || g_dropped_queue.empty()) return;
    g_dropped_file = std::move(g_dropped_queue.front());
    g_dropped_queue.pop_front();
}

// Drain the multi-file pending list into the project bin. Needs AppState
// access, so this lives in main.cpp where state is in scope and is called
// from the main loop right after drain_dropped_queue.
static void drain_bin_pending(AppState& state) {
    while (!g_bin_pending.empty()) {
        const std::string& p = g_bin_pending.front();
        // A dropped folder expands to the media files inside it (shallow), so the
        // bin never holds a bare directory path masquerading as a media item.
        if (path_is_dir(p)) {
            for (auto& f : dir_media_files(p)) bin_add(state, f);
        } else {
            bin_add(state, p);
        }
        g_bin_pending.pop_front();
    }
}

static void glfw_error_callback(int err, const char* desc) {
    fprintf(stderr, "GLFW error %d: %s\n", err, desc);
}

// Check for the whisper ggml model in the bundled models/ directory.
bool models_detect() {
    fs::path mp = fs::path(app_models_dir()) / "ggml-large-v3-turbo-q5_0.bin";
    return fs::exists(mp);
}

// ── Interface scale ──────────────────────────────────────────────────────────
// The whole UI is laid out in its own units: framebuffer pixels divided by the
// display scale and the user's interface size. Wayland and macOS already report
// window sizes in scaled units; X11 reports pixels, so its scale is applied here.
static float s_cli_scale = 0.f;           // --ui-scale, this run only
static float s_units = 1.f;               // window coordinates per UI unit
static double s_last_input = 0.0;

static double wall_now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void update_scale(GLFWwindow* window) {
    float display = 1.f;
#ifdef __linux__
    if (glfwGetPlatform() == GLFW_PLATFORM_X11) glfwGetWindowContentScale(window, &display, nullptr);
#endif
    s_units = display * (s_cli_scale > 0.f ? s_cli_scale : prefs().ui_scale);
}

static void apply_scale(GLFWwindow* window) {
    int ww, wh, fw, fh;
    glfwGetWindowSize(window, &ww, &wh);
    glfwGetFramebufferSize(window, &fw, &fh);
    if (ww <= 0 || wh <= 0) return;
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {(float)ww / s_units, (float)wh / s_units};
    io.DisplayFramebufferScale = {(float)fw / io.DisplaySize.x, (float)fh / io.DisplaySize.y};
}

// A quick Ctrl+S can press S and release Ctrl within one frame. ImGui would see
// a bare S, so a modifier released after an unread key press, and everything
// behind it, waits for the next frame.
struct KeyEvent { int key, scancode, action, mods; };
static std::vector<KeyEvent> s_deferred_keys;
static bool s_unread_press = false;

static void on_key(GLFWwindow* w, int k, int sc, int a, int m) {
    s_last_input = wall_now();
    const bool modifier = k >= GLFW_KEY_LEFT_SHIFT && k <= GLFW_KEY_RIGHT_SUPER;
    if (!s_deferred_keys.empty() || (modifier && a == GLFW_RELEASE && s_unread_press)) {
        s_deferred_keys.push_back({k, sc, a, m});
        return;
    }
    if (!modifier && a == GLFW_PRESS) s_unread_press = true;
    ImGui_ImplGlfw_KeyCallback(w, k, sc, a, m);
}
static void replay_deferred_keys(GLFWwindow* w) {   // right after NewFrame()
    s_unread_press = false;
    for (const KeyEvent& e : std::exchange(s_deferred_keys, {})) on_key(w, e.key, e.scancode, e.action, e.mods);
}

static void install_input_callbacks(GLFWwindow* window) {
    glfwSetWindowFocusCallback(window, [](GLFWwindow* w, int f) { s_last_input = wall_now(); ImGui_ImplGlfw_WindowFocusCallback(w, f); });
    glfwSetCursorEnterCallback(window, [](GLFWwindow* w, int e) { s_last_input = wall_now(); ImGui_ImplGlfw_CursorEnterCallback(w, e); });
    glfwSetCursorPosCallback(window, [](GLFWwindow* w, double x, double y) {
        s_last_input = wall_now();
        ImGui_ImplGlfw_CursorPosCallback(w, x / s_units, y / s_units);
    });
    glfwSetMouseButtonCallback(window, [](GLFWwindow* w, int b, int a, int m) { s_last_input = wall_now(); ImGui_ImplGlfw_MouseButtonCallback(w, b, a, m); });
    glfwSetScrollCallback(window, [](GLFWwindow* w, double x, double y) { s_last_input = wall_now(); ImGui_ImplGlfw_ScrollCallback(w, x, y); });
    glfwSetKeyCallback(window, on_key);
    glfwSetCharCallback(window, [](GLFWwindow* w, unsigned c) { s_last_input = wall_now(); ImGui_ImplGlfw_CharCallback(w, c); });
    glfwSetWindowRefreshCallback(window, [](GLFWwindow*) { s_last_input = wall_now(); });
    glfwSetWindowSizeCallback(window, [](GLFWwindow*, int, int) { s_last_input = wall_now(); });
    glfwSetMonitorCallback(ImGui_ImplGlfw_MonitorCallback);
}

// File descriptor of the window system connection: polled while idle so input
// is handled at once instead of on the next timeout. -1 when unknown.
static int display_connection() {
#ifdef __linux__
    static int fd = [] {
        if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
            void* lib = dlopen("libwayland-client.so.0", RTLD_LAZY);
            auto get = lib ? (int (*)(void*))dlsym(lib, "wl_display_get_fd") : nullptr;
            return get ? get(glfwGetWaylandDisplay()) : -1;
        }
        if (glfwGetPlatform() != GLFW_PLATFORM_X11) return -1;
        void* lib = dlopen("libX11.so.6", RTLD_LAZY);
        auto get = lib ? (int (*)(void*))dlsym(lib, "XConnectionNumber") : nullptr;
        return get ? get(glfwGetX11Display()) : -1;
    }();
    return fd;
#else
    return -1;
#endif
}

// Xlib ends the process from inside the handler, or right after it returns.
static int on_x_connection_lost(void*) {
    exit_log_line("lost the connection to the X server");
    exit_log_finish();
    _exit(1);
}
static void watch_x_connection() {
#ifdef __linux__
    if (glfwGetPlatform() != GLFW_PLATFORM_X11) return;
    void* lib = dlopen("libX11.so.6", RTLD_LAZY);
    if (auto set = lib ? (void* (*)(int (*)(void*)))dlsym(lib, "XSetIOErrorHandler") : nullptr) set(on_x_connection_lost);
#endif
}
// Wayland reports it instead: GLFW then asks every window to close, over and over.
static bool wayland_connection_lost() {
#ifdef __linux__
    if (glfwGetPlatform() != GLFW_PLATFORM_WAYLAND) return false;
    static auto error = [] {
        void* lib = dlopen("libwayland-client.so.0", RTLD_LAZY);
        return lib ? (int (*)(void*))dlsym(lib, "wl_display_get_error") : nullptr;
    }();
    return error && error(glfwGetWaylandDisplay()) != 0;
#else
    return false;
#endif
}

// Dump FX preview PNGs for every registered effect and exit.
static void dump_fx_previews(const char* out_dir) {
    namespace fs = std::filesystem;
    fs::create_directories(out_dir);

    glfwSetErrorCallback([](int, const char* d){ fprintf(stderr, "GLFW: %s\n", d); });
    if (!glfwInit()) { fprintf(stderr, "glfwInit failed\n"); return; }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

    GLFWwindow* win = glfwCreateWindow(256, 256, "fx_dump", nullptr, nullptr);
    if (!win) { glfwTerminate(); fprintf(stderr, "window failed\n"); return; }
    glfwMakeContextCurrent(win);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplGlfw_InitForOpenGL(win, false);
    ImGui_ImplOpenGL3_Init("#version 330");

    render_init_fonts();
    fx_shader_init();

    // FX preview thumbnails match the portrait_preview source dimensions.
    // (Hardcoding 108x192 here overflowed the readback buffers — the source is
    // actually 270x480 — and segfaulted the whole dump.)
    const int W = portrait_preview_w, H = portrait_preview_h;

    // Tight pack/unpack: a 270px RGB row = 810 bytes isn't 4-aligned, so the
    // default alignment of 4 pads each row — overrunning the W*H*3 readback
    // buffers (heap corruption) and shearing every upload. Force 1-byte both ways.
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // Existing hand-written effects
    static const struct { FXType ft; const char* name; } kBuiltin[] = {
        { FXType::Glitch,    "glitch"     },
        { FXType::ZoomPunch, "zoom_punch" },
        { FXType::LightLeak, "light_leak" },
        { FXType::VHS,       "vhs"        },
        { FXType::Datamosh,  "datamosh"   },
        { FXType::ChromaKey, "chroma_key" },
        { FXType::ChromaMelt, "chroma_melt" },
        { FXType::ChromaEcho, "chroma_echo" },
        { FXType::ChromaFrame, "chroma_frame" },
    };
    for (auto& b : kBuiltin) {
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        uintptr_t tex = video_fx_preview_texture(b.ft, 0.5f);
        ImGui::Render();
        std::vector<uint8_t> px((size_t)W * H * 3);
        glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, px.data());
        // glGetTexImage returns data in upload order (top-down here), so no flip.
        std::vector<uint8_t>& flipped = px;
        std::string path = std::string(out_dir) + "/" + b.name + ".png";
        stbi_write_png(path.c_str(), W, H, 3, flipped.data(), W*3);
        printf("  %s\n", path.c_str());
    }

    // Upload portrait source to a GL texture for generated effect rendering
    GLuint src_tex = 0;
    glGenTextures(1, &src_tex);
    glBindTexture(GL_TEXTURE_2D, src_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // portrait_preview_rgb is RGB; upload as RGBA (GL_RGB internal format)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, W, H, 0,
                 GL_RGB, GL_UNSIGNED_BYTE, portrait_preview_rgb);
    glBindTexture(GL_TEXTURE_2D, 0);

    // Registry names for output filenames (same order as k_gen_fx_types)
    static const char* kGenNames[] = {
#include "generated/fx_gen_names.h"
    };

    // Generated effects — go through the real preview path so the dump reflects
    // per-effect sources (face for Skin Smooth/Glow Up) and the faked Ken Burns.
    for (int i = 0; i < k_gen_fx_count; ++i) {
        uintptr_t tex = video_fx_preview_texture(k_gen_fx_types[i], 0.5f);
        std::vector<uint8_t> px((size_t)W * H * 3);
        glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, px.data());
        std::vector<uint8_t>& flipped = px;   // upload order is top-down — no flip
        std::string name = (i < (int)(sizeof(kGenNames)/sizeof(kGenNames[0]))) ? kGenNames[i] : std::to_string(i);
        std::string path = std::string(out_dir) + "/" + name + ".png";
        stbi_write_png(path.c_str(), W, H, 3, flipped.data(), W*3);
        printf("  %s\n", path.c_str());
    }

    glDeleteTextures(1, &src_tex);

    fx_shader_shutdown();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    printf("done\n");
}

int main(int argc, char** argv) {
    // --dump-fx-previews <dir>: render all FX previews to PNGs and exit
    for (int i = 1; i < argc - 1; ++i) {
        if (std::string(argv[i]) == "--dump-fx-previews") {
            dump_fx_previews(argv[i+1]);
            return 0;
        }
    }

    // Set managed dir
    if (const char* home = getenv("HOME"))
        g_managed_dir = (fs::path(home) / ".local" / "share" / "pop-maker-studio").string();
    exit_log_start(g_managed_dir);

    // Keep the regeneratable media cache from growing without bound. Pruning at
    // startup means nothing is in use yet, so we never yank a proxy/conform out
    // from under an open project.
    cache_prune();

    // --offscreen: no window and no display server, on the real graphics card.
    // For tests and measurements driven over IPC.
    bool offscreen = false;
    for (int i = 1; i < argc; ++i) offscreen |= std::string(argv[i]) == "--offscreen";
    if (offscreen) glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);

    glfwSetErrorCallback(glfw_error_callback);
    if (!glfwInit()) { exit_log_line("no display to open a window on"); exit_log_finish(); return 1; }
    if (offscreen) glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);

    bool gallery = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--gallery") gallery = true;
        if (std::string(argv[i]) == "--ui-scale" && i + 1 < argc) s_cli_scale = fminf(3.f, fmaxf(0.5f, (float)atof(argv[i + 1])));
    }
    const bool sized = prefs().window_w > 0 && prefs().window_h > 0;
    glfwWindowHint(GLFW_MAXIMIZED, prefs().window_maximized ? GLFW_TRUE : GLFW_FALSE);
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, sized ? GLFW_FALSE : GLFW_TRUE);
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "pop-maker-studio");
    glfwWindowHintString(GLFW_X11_CLASS_NAME, "pop-maker-studio");
    GLFWwindow* window = glfwCreateWindow(sized ? prefs().window_w : 1440, sized ? prefs().window_h : 900, "Pop Maker Studio", nullptr, nullptr);
    if (!window) { exit_log_line("could not open a window"); exit_log_finish(); glfwTerminate(); return 1; }
    watch_x_connection();

    glfwSetWindowSizeLimits(window, 960, 600, GLFW_DONT_CARE, GLFW_DONT_CARE);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    glfwSetDropCallback(window, glfw_drop_callback);

    // If ffmpeg dies mid-export (vaapi hiccup, encoder error, user kill, ...)
    // our next write() to its stdin pipe would send SIGPIPE and the default
    // handler silently terminates this process — losing the in-flight render
    // and leaving the user with a truncated mp4. Ignore SIGPIPE so write()
    // returns EPIPE and the render loop can log + clean up properly.
    signal(SIGPIPE, SIG_IGN);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    // NavEnableKeyboard intentionally off: it reroutes arrow keys to whichever
    // widget the nav cursor drifts onto (typically a slider), which then eats
    // the arrows we want for playhead seeking.
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;   // layout is remembered by prefs.cpp

    // Input goes through our own callbacks, which convert to UI units first.
    ImGui_ImplGlfw_InitForOpenGL(window, false);
    ImGui_ImplOpenGL3_Init("#version 330");
    install_input_callbacks(window);
    if (offscreen) ImGui_ImplGlfw_CursorEnterCallback(window, GLFW_TRUE);   // the pointer is whatever IPC says, not a real one

    AppState state;
    app_init(state);
    workspace_makeup_init();
    state.models_ready = models_detect();

    // --new: skip the home/launcher and drop straight into a blank project.
    // --open <path>: load a project immediately (same path as a Home click).
    // Both are test-rig / automation entry points (headless IPC runs): they also
    // bypass the first-run model-download screen, which would otherwise hold the
    // app out of the studio — no preview draw, so snapshots/render_still/bench
    // requests never get serviced when the Whisper model isn't installed.
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--new") {
            state.in_studio = true;
            state.models_skipped = true;
            break;
        }
    }
    for (int i = 1; i < argc - 1; ++i) {
        if (std::string(argv[i]) == "--open") {
            state.models_skipped = true;
            open_project_path(state, argv[i + 1]);
            break;
        }
    }

    // Vsync is on during normal interactive use (smooth UI, low CPU). While an
    // export is running we let the main loop free-run so render_tick_gl isn't
    // capped at the display refresh — otherwise the export's wall-clock speed
    // is gated by the monitor (e.g. 60 Hz), and changing the libx264 preset
    // has no observable effect because ffmpeg is starved on stdin.
    bool vsync_on = true;
    std::string cur_title;
    while (!glfwWindowShouldClose(window) || state.quit_prompt) {
        // Nobody is there to answer a question: keep unsaved work for the next start.
        if (exit_log_requested()) { autosave_now(state); break; }
        // Close intercepted: with unsaved edits in the editor, arm the
        // save-confirm modal instead of dying — the modal either saves and
        // confirms, discards and confirms, or cancels (quit_prompt drops and
        // we keep running).
        if (glfwWindowShouldClose(window)) {
            if (wayland_connection_lost()) {
                autosave_now(state);
                exit_log_line("lost the connection to the Wayland compositor");
                exit_log_finish();
                _exit(1);
            }
            if (state.in_studio && project_dirty(state) && !state.quit_confirmed) {
                glfwSetWindowShouldClose(window, GLFW_FALSE);
                state.quit_prompt = true;
            } else break;
        }
        if (state.quit_confirmed) break;

        glfwPollEvents();
        // Redraw only while something can change on screen. Otherwise sleep until
        // input or an IPC request arrives; background jobs without a flag below
        // show up on the 250 ms timeout.
        bool busy = state.playing || state.bench_running || state.scrub_active ||
            state.pending_seek >= 0.f || state.render.running ||
            state.export_request || !state.slot_open_queue.empty() ||
            state.proxy_scan_needed || state.agent_active ||
            state.beats_running || state.envelope_running ||
            state.extract_running ||
            state.snapshot_running || state.noise_reduce_running ||
            state.setup_running || state.model_dl_running ||
            state.snapshot_request || !state.thumb_request.empty() ||
            state.pipeline.stage != PipelineStage::Idle ||
            state.splash_timer > 0.f || state.quit_prompt || gallery ||
            kit::animating() || kit::thumbs_busy() || posters_busy() || timeline_busy() ||
            wall_now() - s_last_input < 0.7 ||   // hover delays, fades, scrolling
            recorder_active() || vrecorder_active() ||
            vrecorder_monitor_get() || proxy_is_generating() ||
            transcribe_running() || audio_loading() ||
            scene_analysis_progress(nullptr, nullptr, nullptr, nullptr) ||
            ImGui::IsMouseDown(0) || ImGui::IsMouseDown(1) ||
            ImGui::IsMouseDown(2) || canvas_shape_pen_active() ||
            state.crop_edit_track >= 0 || s_scrub_until > 0.0 ||
            (shell_workspace() == Workspace::Makeup && workspace_makeup_busy());
        // Playhead motion (drags, transport, bench seeks) plus a 0.5 s settle
        // window so async decodes can land after each seek.
        static float s_last_playhead = 0.f;
        static double s_last_change = -10.0;
        double now_wall = wall_now();
        if (state.playhead != s_last_playhead) {
            s_last_playhead = state.playhead;
            s_last_change = now_wall;
            busy = true;
        }
        if (now_wall - s_last_change < 0.5) busy = true;
        // A proxy finishing swaps Native -> Proxy under the preview; notice.
        static uint64_t s_last_proxy_epoch = 0;
        uint64_t cur_epoch = proxy_ready_epoch();
        if (cur_epoch != s_last_proxy_epoch) {
            s_last_proxy_epoch = cur_epoch;
            busy = true;
        }
        if (!busy) {
            // Per-clip beat analysis and in-flight ML cutouts / conversions
            // repaint on completion.
            for (auto& tr : state.tracks)
                for (auto& cl : tr.clips)
                    if (cl.beats_analyzing) { busy = true; break; }
            // In-flight ML cutouts / conversions repaint on completion.
            for (auto& tr : state.tracks) {
                for (auto& cl : tr.clips) {
                    if (cl.bg_remove_status == BgRemoveStatus::Processing ||
                        cl.bg_remove_status == BgRemoveStatus::WaitingForProxy ||
                        cl.vc_status == VcStatus::Processing) { busy = true; break; }
                    // Animated BG presets move at a fixed playhead; live
                    // camera bricks show a live feed while monitoring.
                    bool active = state.playhead >= cl.start && state.playhead < cl.end;
                    if (active && cl.clip_type == ClipType::Background &&
                        fabsf(cl.bg_speed) > 1e-3f) { busy = true; break; }
                    if (active && cl.clip_type == ClipType::VideoRecord &&
                        (vrecorder_monitor_get() || vrecorder_active())) { busy = true; break; }
                }
                if (busy) break;
            }
        }
        if (!busy) {
            ipc_wait_for_request(250, display_connection());
            glfwPollEvents();
        }
        // PMS_FRAME_DEBUG=1: log frames that stall the UI (>100 ms) — used to
        // hunt the "project open freezes for a bit" reports.
        static const bool s_fdbg = getenv("PMS_FRAME_DEBUG") != nullptr;
        static std::chrono::steady_clock::time_point s_f_prev = std::chrono::steady_clock::now();
        if (s_fdbg) {
            auto now = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(now - s_f_prev).count();
            s_f_prev = now;
            static int s_fno = 0;
            ++s_fno;
            if (ms > 100.0)
                fprintf(stderr, "[frame] #%d took %.0f ms (in_studio=%d, slot_q=%d)\n",
                        s_fno, ms, (int)state.in_studio, (int)state.slot_open_queue.size());
        }
        if (shell_workspace() == Workspace::Makeup) {
            for (const auto& p : g_drop_batch) workspace_makeup_drop(p);
            g_drop_batch.clear();
            g_dropped_queue.clear();
            g_bin_pending.clear();
        }
        drain_dropped_queue();   // single-file drops: feed one path per frame
        drain_bin_pending(state); // multi-file drops: dump all into the bin

        bool want_vsync = !state.render.running;
        if (want_vsync != vsync_on) {
            glfwSwapInterval(want_vsync ? 1 : 0);
            vsync_on = want_vsync;
        }

        // Title bar: project name + dirty dot. "name — Pop Maker Studio",
        // updated only when it actually changes (X11 title sets aren't free).
        {
            std::string want = "Pop Maker Studio";
            if (state.in_studio) {
                want = project_name(state) + (project_dirty(state) ? " •" : "") + " — Pop Maker Studio";
            }
            if (want != cur_title) {
                cur_title = want;
                glfwSetWindowTitle(window, cur_title.c_str());
            }
        }

        update_scale(window);
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        apply_scale(window);
        ipc_debug_input_tick();  // synthetic mouse steps land after the backend's
        ImGui::NewFrame();
        replay_deferred_keys(window);

        kit::begin_frame();
        if (gallery) kit::gallery();
        else         app_frame(state);
        kit::end_frame();
        // One-frame lifetime: whoever wanted this drop (agent chat staging) has
        // had its chance during app_frame; default placement/binning ran above.
        g_drop_batch.clear();

        ImGui::Render();
        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        // "source: canvas" snapshot — grab the preview rect from the back
        // buffer now that the full frame is drawn (no-op unless armed).
        canvas_capture_after_render(state);

        // th/perf-finish: swap timer + per-frame sample. frame_sample feeds
        // get_perf_stats' ui_frame_ms ring every presented frame (not just
        // during benches); S_SWAP covers the vsync-wait-inclusive present.
        if (offscreen) glFinish();   // nothing waits for a display: count the drawing itself
        auto t0swap = std::chrono::steady_clock::now();
        static auto s_prev_present = std::chrono::steady_clock::now();
        glfwSwapBuffers(window);
        auto t1swap = std::chrono::steady_clock::now();
        perf::record(perf::S_SWAP, std::chrono::duration<double, std::milli>(
            t1swap - t0swap).count());
        perf::frame_sample(std::chrono::duration<double, std::milli>(
            t1swap - s_prev_present).count());
        s_prev_present = t1swap;
    }

    prefs().window_maximized = glfwGetWindowAttrib(window, GLFW_MAXIMIZED) == GLFW_TRUE;
    if (!prefs().window_maximized) glfwGetWindowSize(window, &prefs().window_w, &prefs().window_h);
    app_shutdown(state, exit_log_requested() != nullptr);
    exit_log_finish();

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    _exit(0); // skip C++ static destructors — detached threads are already signalled via g_shutdown
}
