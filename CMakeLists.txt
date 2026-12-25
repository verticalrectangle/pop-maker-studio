cmake_minimum_required(VERSION 3.20)
project(PopMakerStudio VERSION 0.1.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ── Dependencies ──────────────────────────────────────────────────────────────
find_package(PkgConfig REQUIRED)
find_package(whisper CONFIG QUIET)
# freetype backs ImGui's rasterizer on desktop; headless/iOS falls back to
# ImGui's built-in stb_truetype (the engine has no direct freetype use).
if(NOT PMS_HEADLESS)
    pkg_check_modules(FREETYPE REQUIRED freetype2)
endif()
if(NOT PMS_ENGINE_ONLY)
    if(APPLE)
        pkg_check_modules(GLFW REQUIRED glfw3)
    else()
        # System GLFW 3.5.1 (and upstream master) still carries an unfixed
        # Wayland crash: its wl_data_offer listener only handles the `offer`
        # event, so a drag from a source that sets actions (niri + any file
        # manager) delivers source_actions to a NULL listener slot and
        # libwayland aborts the process — dragging a file onto the app killed
        # it. Build the vendored copy with the upstream fix (glfw/glfw#2835 /
        # glfw/glfw#2886) on Linux instead of trusting the system package.
        set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
        set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
        add_subdirectory(vendor/glfw)
    endif()
    pkg_check_modules(VTERM REQUIRED vterm)
endif()
# ffmpeg / aubio / fftw / turbojpeg / OpenGL — desktop capabilities the
# headless (iOS) build stubs out (PMS_HEADLESS). Skip finding them there.
if(NOT PMS_HEADLESS)
    find_package(OpenGL REQUIRED)
    pkg_check_modules(AVCODEC  REQUIRED libavcodec)
    pkg_check_modules(AVFORMAT REQUIRED libavformat)
    pkg_check_modules(AVUTIL   REQUIRED libavutil)
    pkg_check_modules(SWRESAMPLE REQUIRED libswresample)
    pkg_check_modules(SWSCALE   REQUIRED libswscale)
    pkg_check_modules(AUBIO     REQUIRED aubio)
    pkg_check_modules(TURBOJPEG REQUIRED libturbojpeg)
    pkg_check_modules(FFTW      REQUIRED fftw3f)
endif()
# Native low-latency audio backend (perf mode); optional — the miniaudio
# duplex path is the fallback when PipeWire is absent.
if(NOT APPLE AND NOT PMS_HEADLESS)
    pkg_check_modules(PIPEWIRE libpipewire-0.3)
endif()

if(PMS_HEADLESS)
    add_compile_definitions(PMS_HEADLESS=1)
endif()

# pkg_check_modules splits keg -L paths into *_LIBRARY_DIRS; on Linux the
# libs sit in /usr/lib (default search) so this is a no-op, but Homebrew
# kegs (macOS) live off-path and the linker needs these. Empty vars are
# harmless. Applies to every target defined below.
link_directories(
    ${AVCODEC_LIBRARY_DIRS} ${AVFORMAT_LIBRARY_DIRS} ${AVUTIL_LIBRARY_DIRS}
    ${SWRESAMPLE_LIBRARY_DIRS} ${SWSCALE_LIBRARY_DIRS} ${FREETYPE_LIBRARY_DIRS}
    ${AUBIO_LIBRARY_DIRS} ${TURBOJPEG_LIBRARY_DIRS} ${FFTW_LIBRARY_DIRS}
    ${GLFW_LIBRARY_DIRS} ${VTERM_LIBRARY_DIRS} ${PIPEWIRE_LIBRARY_DIRS}
)

# ── ImGui ─────────────────────────────────────────────────────────────────────
set(IMGUI_DIR ${CMAKE_SOURCE_DIR}/vendor/imgui)
set(IMGUI_SOURCES
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)
if(NOT PMS_HEADLESS)
    list(APPEND IMGUI_SOURCES ${IMGUI_DIR}/misc/freetype/imgui_freetype.cpp)
endif()
# GLFW backend is app-only — the engine never touches windowing.
set(IMGUI_APP_SOURCES
    ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
)

# ── Sources ───────────────────────────────────────────────────────────────────
# ENGINE sources: portable core (timeline, serializer, FX, ML, audio, IPC
# dispatcher). Must not include "ui/..." headers or the GLFW backend — every
# app-side symbol they need is declared in src/engine_seams.h, and
# tools/check_engine_deps.sh enforces the boundary at build time. This is the
# set that becomes pms_engine.xcframework for iOS (docs/IOS_PORT_PLAN.md).
# PipeWire backend is Linux-desktop-only (excluded on Apple + headless/iOS).
# Headless (PMS_HEADLESS / iOS): every file in the list below still compiles.
# The ones that need ffmpeg/GL/fftw keep their public API and swap the
# capability for a stub branch (`#if PMS_HAS_*`, src/platform.h) because other
# engine sources call into them — gating a file out here would only move the
# undefined references. The script runtime is the exception (see below); its
# headless surface lives in script_clip.cpp.
if(NOT APPLE AND NOT PMS_HEADLESS)
    list(APPEND PMS_PLATFORM_ENGINE_SOURCES src/audio_pw.cpp)
endif()
# Metal RenderSurface — Apple only.
if(APPLE)
    list(APPEND PMS_PLATFORM_ENGINE_SOURCES src/metal_render.mm)
    set_source_files_properties(src/metal_render.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

option(PMS_ENGINE_ONLY "Build only pms-engine + engine-smoke (no desktop app; macOS Phase 2 bring-up)" OFF)
option(PMS_HEADLESS "Engine with no ffmpeg/GL/fftw/process-spawn — iOS-shaped stubs (Phase 2.3)" OFF)

set(PMS_ENGINE_SOURCES
    src/paths.cpp
    src/timeline_core.cpp
    src/media_bin.cpp
    src/ui_geom.cpp
    src/pipeline_core.cpp
    src/app_state.cpp
    src/project_meta.cpp
    src/typography_script.cpp
    src/text_anim.cpp
    src/text_renderer.cpp
    src/stb_impl.cpp
    src/pms_engine.cpp
    src/engine_runtime.cpp
    src/rmvpe_onnx.cpp
    src/runtime_fx.cpp
    src/ipc_server.cpp
    src/audio.cpp
    src/loudness.cpp
    src/face_track.cpp
    src/face_cache.cpp
    src/face_filters.cpp
    src/arkit_face.cpp
    src/arkit_eyes.cpp
    src/arkit_lips.cpp
    src/recorder.cpp
    src/video_recorder.cpp
    src/av_sync.cpp
    src/av_measure.cpp
    src/transcribe.cpp
    src/render.cpp
    src/history.cpp
    src/video.cpp
    src/proxy.cpp
    src/waveform.cpp
    src/beat_detect.cpp
    src/audio_dsp.cpp
    src/audio_analysis_run.cpp
    src/audio_analysis.cpp
    src/separate4.cpp
    src/blender_export.cpp
    src/bg_remove.cpp
    src/scene_detect.cpp
    src/vision_caption.cpp
    src/body_fx.cpp
    src/noise_reduce.cpp
    src/audio_fx.cpp
    src/hf_api.cpp
    src/pexels_api.cpp
    src/vc_job.cpp
    src/vc_onnx.cpp
    src/faiss_ivf.cpp
    src/pth_reader.cpp
    src/rvc_onnx.cpp
    src/hubert_onnx.cpp
    src/separate.cpp
    src/forced_align.cpp
    src/audio_whisper_coarse.cpp
    src/agent_harness.cpp
    src/project.cpp
    src/fx_shader.cpp
    src/presets.cpp
    src/overlay_renderer.cpp
    src/shape.cpp
    src/perf.cpp
    src/skin_segment.cpp
    src/skin_mask_cache.cpp
    src/script_clip.cpp
    src/script_face.cpp
)

# Script clips (docs/SCRIPT_API.md): QuickJS-ng runtime + Canvas 2D on Skia
# (Ganesh GL). Desktop GL builds only; the headless engine keeps the
# script_clip.cpp entry points, which render nothing there.
if(NOT PMS_HEADLESS)
    list(APPEND PMS_ENGINE_SOURCES
        src/script_runtime.cpp
        src/script_context2d.cpp
        src/script_gpu.cpp
        vendor/quickjs-ng/cutils.c
        vendor/quickjs-ng/libbf.c
        vendor/quickjs-ng/libregexp.c
        vendor/quickjs-ng/libunicode.c
        vendor/quickjs-ng/quickjs.c
    )
    set_source_files_properties(src/script_runtime.cpp src/script_context2d.cpp src/script_clip.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/vendor/quickjs-ng")
    # Vendored C sources: keep warnings quiet (upstream code, -Wall is on).
    set_source_files_properties(
        vendor/quickjs-ng/cutils.c vendor/quickjs-ng/libbf.c
        vendor/quickjs-ng/libregexp.c vendor/quickjs-ng/libunicode.c
        vendor/quickjs-ng/quickjs.c
        PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter;-Wno-unused-variable;-Wno-sign-compare;-Wno-maybe-uninitialized;-Wno-array-bounds;-Wno-stringop-overflow"
    )
endif()


# APP sources: desktop shell — windowing, panels, pickers, terminal.
set(PMS_APP_SOURCES
    src/main.cpp
    src/exit_log.cpp
    src/app.cpp
    src/filepicker.cpp
    src/terminal.cpp
    src/ui/screen_splash.cpp
    src/ui/screen_setup.cpp
    src/ui/screen_home.cpp
    src/ui/commands.cpp
    src/ui/fx_catalog.cpp
    src/ui/library.cpp
    src/ui/library_fx.cpp
    src/ui/library_media.cpp
    src/ui/palette.cpp
    src/ui/prefs.cpp
    src/ui/project_actions.cpp
    src/ui/settings.cpp
    src/ui/shell.cpp
    src/ui/studio_tick.cpp
    src/ui/transport.cpp
    src/ui/tutorial.cpp
    src/ui/workspace_makeup.cpp
    src/ui/makeup/controls.cpp
    src/ui/makeup/document.cpp
    src/ui/makeup/history.cpp
    src/ui/makeup/icons.cpp
    src/ui/makeup/levers.cpp
    src/ui/makeup/looks.cpp
    src/ui/makeup/render.cpp
    src/ui/makeup/session.cpp
    src/ui/makeup/sheets.cpp
    src/ui/makeup/stage.cpp
    src/ui/makeup/transport.cpp
    src/ui/makeup/view.cpp
    src/ui/studio_shared.cpp
    src/ui/canvas.cpp
    src/ui/timeline.cpp
    src/ui/timeline/audio.cpp
    src/ui/timeline/clips.cpp
    src/ui/timeline/drag.cpp
    src/ui/timeline/drops.cpp
    src/ui/timeline/effects.cpp
    src/ui/timeline/filmstrip.cpp
    src/ui/timeline/fx_lanes.cpp
    src/ui/timeline/interact.cpp
    src/ui/timeline/keyframes.cpp
    src/ui/timeline/layout.cpp
    src/ui/timeline/markers.cpp
    src/ui/timeline/menus.cpp
    src/ui/timeline/paint.cpp
    src/ui/timeline/ruler.cpp
    src/ui/timeline/snap.cpp
    src/ui/timeline/tracks.cpp
    src/ui/timeline/transitions.cpp
    src/ui/pipeline_ui.cpp
    src/ui/inspector.cpp
    src/ui/inspector_record.cpp
    src/ui/inspector_shape.cpp
    src/ui/inspector_text.cpp
    src/ui/inspector_tools.cpp
    src/ui/palette_picker.cpp
    src/ui/panel_clip.cpp
    src/ui/panel_animation.cpp
    src/ui/panel_audio_fx.cpp
    src/ui/panel_fx.cpp
    src/ui/text_styles.cpp
    src/ui/panel_media.cpp
    src/ui/export_ui.cpp
    src/ui/panel_terminal.cpp
    src/ui/panel_agent.cpp
    src/ui/kit/color.cpp
    src/ui/kit/containers.cpp
    src/ui/kit/controls.cpp
    src/ui/kit/gallery.cpp
    src/ui/kit/style.cpp
    src/ui/kit/thumbs.cpp
)

# The engine as a static library: the compile-time boundary the iOS port
# builds on. Links standalone once engine_seams.h empties out; until then the
# app's objects satisfy the seam symbols at executable link time.
# miniaudio's Apple backend pulls in CoreAudio/Foundation (Objective-C);
# audio.cpp must compile as Objective-C++ on Apple.
if(APPLE)
    set_source_files_properties(src/audio.cpp PROPERTIES COMPILE_FLAGS "-x objective-c++")
endif()
add_library(pms-engine STATIC ${PMS_ENGINE_SOURCES} ${PMS_PLATFORM_ENGINE_SOURCES} ${IMGUI_SOURCES})

# miniaudio's Apple backend needs the CoreAudio/AVFoundation stack. macOS
# auto-links some; iOS requires them explicit.
if(APPLE)
    target_link_libraries(pms-engine PUBLIC
        "-framework AVFoundation" "-framework AudioToolbox"
        "-framework CoreAudio" "-framework CoreFoundation"
        "-framework Metal" "-framework QuartzCore")
endif()

if(NOT PMS_ENGINE_ONLY)
add_executable(pop-maker-studio ${PMS_APP_SOURCES} ${IMGUI_APP_SOURCES})
target_link_libraries(pop-maker-studio PRIVATE pms-engine)
set_target_properties(pop-maker-studio PROPERTIES CXX_STANDARD 20)   # the UI kit takes designated initialisers
endif()
add_custom_target(check_engine_deps
    COMMAND ${CMAKE_SOURCE_DIR}/tools/check_engine_deps.sh
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Checking engine/app boundary (engine_seams.h rules)"
)
add_dependencies(pms-engine check_engine_deps)

# Phase 0 proof: the engine driven headless through the C ABI (no app, no
# socket, no window). CI-able: build + run = the boundary holds.
add_executable(engine-smoke tools/engine_smoke.cpp)
target_link_libraries(engine-smoke PRIVATE pms-engine)
target_include_directories(engine-smoke PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)
target_compile_definitions(engine-smoke PRIVATE PMS_FIXTURES="${CMAKE_SOURCE_DIR}/tools/fixtures")

# arkit-eyes-check: runs the eyelid measurement (src/arkit_eyes.cpp) over a
# recorded ARKit fixture without a GPU — overlays + per-frame metrics.
add_executable(arkit-eyes-check tools/arkit_eyes_check.cpp)
target_link_libraries(arkit-eyes-check PRIVATE pms-engine)
target_include_directories(arkit-eyes-check PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)

include(${CMAKE_SOURCE_DIR}/cmake/Makeup.cmake)
if(NOT PMS_HEADLESS)
    include(${CMAKE_SOURCE_DIR}/cmake/StudioLink.cmake)
endif()

# shape-smoke: verify the shape clip engine surface (ClipType::Shape) through
# the C ABI — preset bake, freehand path, style, morph keyframes, draw-on,
# save/load round-trip. No GL needed (tessellation is CPU).
add_executable(shape-smoke tools/shape_smoke.cpp)
target_link_libraries(shape-smoke PRIVATE pms-engine)
target_include_directories(shape-smoke PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)

# face-smoke: functional gate for the face-tracking stack (MAKEUP_PLAN Stage 1)
# — loads assets/test_face.png and runs the real YuNet → landmarks →
# blendshapes pipeline through face_track_run_sync. Requires models/face/*
# (tools/fetch_face_models.py).
add_executable(face-smoke tools/face_smoke.cpp)
target_link_libraries(face-smoke PRIVATE pms-engine)
target_include_directories(face-smoke PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)

# metal-render-test: numeric offscreen assertions for the Metal scene
# compositor + FX runner (the iOS render path) on a macOS host GPU. Drives the
# real C ABI (pms_create/pms_command/pms_submit_layer_frame/pms_render) and
# reads pixels back. Regression gate for FX-not-rendering class bugs; set
# PMS_SHADER_DIR to the transpiled Shaders/msl dir (default ~/dev/pms-ios/…).
if(APPLE)
    add_executable(metal-render-test tools/metal_render_test.mm)
    target_link_libraries(metal-render-test PRIVATE pms-engine
        "-framework Metal" "-framework CoreVideo" "-framework IOSurface"
        "-framework QuartzCore" "-framework Foundation")
    target_include_directories(metal-render-test PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)
    target_compile_options(metal-render-test PRIVATE -Wall -Wextra -Wno-unused-parameter)

    # arkit-native-replay: renders ARKit makeup looks through the real engine
    # onto real-face fixtures (recorded frames + geometry) or the synthetic
    # canonical head, writing PNGs and asserting placement/blink invariants.
    add_executable(arkit-native-replay tools/arkit_native_replay.mm)
    target_link_libraries(arkit-native-replay PRIVATE pms-engine
        "-framework Metal" "-framework CoreVideo" "-framework IOSurface"
        "-framework QuartzCore" "-framework Foundation")
    target_include_directories(arkit-native-replay PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)
endif()


if(PIPEWIRE_FOUND AND NOT PMS_HEADLESS)
if(NOT PMS_ENGINE_ONLY)
    target_compile_definitions(pop-maker-studio PRIVATE HAVE_PIPEWIRE)
endif()
    target_compile_definitions(pms-engine PRIVATE HAVE_PIPEWIRE)
endif()

if(PMS_ENGINE_ONLY)
    set(PMS_ALL_TARGETS pms-engine)
else()
    set(PMS_ALL_TARGETS pop-maker-studio pms-engine)
endif()
foreach(_pms_tgt ${PMS_ALL_TARGETS})
target_include_directories(${_pms_tgt} PRIVATE
    src
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
    ${IMGUI_DIR}/misc/freetype
    ${CMAKE_SOURCE_DIR}/vendor
    ${GLFW_INCLUDE_DIRS}
    ${AVCODEC_INCLUDE_DIRS}
    ${AVFORMAT_INCLUDE_DIRS}
    ${AVUTIL_INCLUDE_DIRS}
    ${SWRESAMPLE_INCLUDE_DIRS}
    ${SWSCALE_INCLUDE_DIRS}
    ${FREETYPE_INCLUDE_DIRS}
    ${AUBIO_INCLUDE_DIRS}
    ${VTERM_INCLUDE_DIRS}
    ${TURBOJPEG_INCLUDE_DIRS}
    ${FFTW_INCLUDE_DIRS}
    ${PIPEWIRE_INCLUDE_DIRS}
)
endforeach()

target_link_libraries(pms-engine PUBLIC
    onnxruntime
    $<IF:$<TARGET_EXISTS:whisper::whisper>,whisper::whisper,whisper>
    pthread
)
if(NOT PMS_HEADLESS)
    include(${CMAKE_SOURCE_DIR}/cmake/Skia.cmake)
    target_link_libraries(pms-engine PUBLIC pms_skia)
endif()
if(NOT PMS_HEADLESS)
    target_link_libraries(pms-engine PUBLIC
        ${FREETYPE_LIBRARIES}
        OpenGL::GL
        ${AVCODEC_LIBRARIES} ${AVFORMAT_LIBRARIES} ${AVUTIL_LIBRARIES}
        ${SWRESAMPLE_LIBRARIES} ${SWSCALE_LIBRARIES}
        ${AUBIO_LIBRARIES} ${TURBOJPEG_LIBRARIES} ${PIPEWIRE_LIBRARIES}
        ${FFTW_LIBRARIES}
        dl
    )
endif()

if(NOT PMS_ENGINE_ONLY)
target_link_libraries(pop-maker-studio PRIVATE
    OpenGL::GL
    $<IF:$<TARGET_EXISTS:glfw>,glfw,${GLFW_LIBRARIES}>
    ${AVCODEC_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${FREETYPE_LIBRARIES}
    ${AUBIO_LIBRARIES}
    ${VTERM_LIBRARIES}
    ${TURBOJPEG_LIBRARIES}
    ${PIPEWIRE_LIBRARIES}
    onnxruntime
    $<IF:$<TARGET_EXISTS:whisper::whisper>,whisper::whisper,whisper>
    ${FFTW_LIBRARIES}
    dl pthread
)
endif()

if(DEFINED ONNXRUNTIME_ROOT)
if(NOT PMS_ENGINE_ONLY)
    target_include_directories(pop-maker-studio PRIVATE ${ONNXRUNTIME_ROOT}/include)
endif()
if(NOT PMS_ENGINE_ONLY)
    target_link_directories(pop-maker-studio PRIVATE ${ONNXRUNTIME_ROOT}/lib)
endif()
    target_include_directories(pms-engine PRIVATE ${ONNXRUNTIME_ROOT}/include)
    # Homebrew's keg nests headers one level deeper (include/onnxruntime/*.h)
    if(EXISTS ${ONNXRUNTIME_ROOT}/include/onnxruntime/onnxruntime_cxx_api.h)
        target_include_directories(pms-engine PRIVATE ${ONNXRUNTIME_ROOT}/include/onnxruntime)
    endif()
    # PUBLIC: engine-smoke / the app link the static pms-engine and must
    # inherit the keg -L (Linux masked this — ORT in /usr/lib).
    target_link_directories(pms-engine PUBLIC ${ONNXRUNTIME_ROOT}/lib)
else()
if(NOT PMS_ENGINE_ONLY)
    target_include_directories(pop-maker-studio PRIVATE /usr/include/onnxruntime)
endif()
    target_include_directories(pms-engine PRIVATE /usr/include/onnxruntime)
endif()

if(NOT PMS_ENGINE_ONLY)
target_compile_definitions(pop-maker-studio PRIVATE IMGUI_ENABLE_FREETYPE)
endif()
if(NOT PMS_HEADLESS)
    target_compile_definitions(pms-engine PRIVATE IMGUI_ENABLE_FREETYPE)
endif()

foreach(_pms_tgt ${PMS_ALL_TARGETS})
target_compile_options(${_pms_tgt} PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    $<$<CONFIG:Release>:-O2>
)
endforeach()

# Embed Inter font as a compiled byte array
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/inter_font.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_font.sh
            ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf
            ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Bold.ttf
            ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Black.ttf
            ${CMAKE_BINARY_DIR}/inter_font.h
    DEPENDS
        ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Regular.ttf
        ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Bold.ttf
        ${CMAKE_SOURCE_DIR}/assets/fonts/Inter-Black.ttf
    COMMENT "Embedding Inter fonts"
)
add_custom_target(embed_font DEPENDS ${CMAKE_BINARY_DIR}/inter_font.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_font)
endif()
add_dependencies(pms-engine embed_font)

# Embed JetBrains Mono as a compiled byte array (used by the terminal panel)
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/mono_font.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_mono.sh
            ${CMAKE_SOURCE_DIR}/assets/fonts/JetBrainsMono-Regular.ttf
            ${CMAKE_BINARY_DIR}/mono_font.h
    DEPENDS
        ${CMAKE_SOURCE_DIR}/assets/fonts/JetBrainsMono-Regular.ttf
    COMMENT "Embedding JetBrains Mono font"
)
add_custom_target(embed_mono DEPENDS ${CMAKE_BINARY_DIR}/mono_font.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_mono)
endif()
# Script clips register it as the built-in "Mono" family (src/script_context2d.cpp).
add_dependencies(pms-engine embed_mono)

# Embed the desktop UI faces: Inter weights, tabular figures, icons.
file(GLOB UI_FONT_FILES ${CMAKE_SOURCE_DIR}/assets/fonts/ui/*.ttf)
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/ui_fonts.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_fonts_dir.sh
            ${CMAKE_SOURCE_DIR}/assets/fonts/ui
            ${CMAKE_BINARY_DIR}/ui_fonts.h
            --no-table
    DEPENDS ${UI_FONT_FILES} ${CMAKE_SOURCE_DIR}/scripts/embed_fonts_dir.sh
    COMMENT "Embedding UI fonts"
)
add_custom_target(embed_ui_fonts DEPENDS ${CMAKE_BINARY_DIR}/ui_fonts.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_ui_fonts)
endif()

# Embed all bundled display typefaces (typography presets) as one byte-array
# header with a master table. Add/remove a .ttf in assets/fonts/display and
# re-run CMake to pick it up.
file(GLOB DISPLAY_FONT_FILES ${CMAKE_SOURCE_DIR}/assets/fonts/display/*.ttf)
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/display_fonts.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_fonts_dir.sh
            ${CMAKE_SOURCE_DIR}/assets/fonts/display
            ${CMAKE_BINARY_DIR}/display_fonts.h
    DEPENDS ${DISPLAY_FONT_FILES}
    COMMENT "Embedding ${CMAKE_SOURCE_DIR}/assets/fonts/display display typefaces"
)
add_custom_target(embed_display DEPENDS ${CMAKE_BINARY_DIR}/display_fonts.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_display)
endif()

# Embed the Japanese subset font (kana + Jōyō kanji + fullwidth + Latin) so
# CJK text renders in the UI and on-canvas instead of blank. TrueType
# outlines only — stb_truetype can't rasterize CFF (Noto CJK), hence the
# subset M PLUS 1p in assets/fonts/cjk/. The codepoint table drives ImGui's
# glyph-range builder so the atlas bakes exactly the covered glyphs.
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/cjk_font.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_cjk.sh
            ${CMAKE_SOURCE_DIR}/assets/fonts/cjk/MPLUS1p-Subset.ttf
            ${CMAKE_SOURCE_DIR}/assets/fonts/cjk/cjk_chars.txt
            ${CMAKE_BINARY_DIR}/cjk_font.h
    DEPENDS
        ${CMAKE_SOURCE_DIR}/assets/fonts/cjk/MPLUS1p-Subset.ttf
        ${CMAKE_SOURCE_DIR}/assets/fonts/cjk/cjk_chars.txt
        ${CMAKE_SOURCE_DIR}/scripts/embed_cjk.sh
    COMMENT "Embedding CJK subset font"
)
add_custom_target(embed_cjk DEPENDS ${CMAKE_BINARY_DIR}/cjk_font.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_cjk)
endif()

if(NOT PMS_ENGINE_ONLY)
target_include_directories(pop-maker-studio PRIVATE ${CMAKE_BINARY_DIR})
endif()
target_include_directories(pms-engine PRIVATE ${CMAKE_BINARY_DIR})

# Embed portrait preview photo as raw RGB
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/portrait_preview.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_portrait.sh
            ${CMAKE_SOURCE_DIR}/assets/imgs/portrait.jpg
            ${CMAKE_BINARY_DIR}/portrait_preview.h
    DEPENDS ${CMAKE_SOURCE_DIR}/assets/imgs/portrait.jpg
            ${CMAKE_SOURCE_DIR}/scripts/embed_portrait.sh
    COMMENT "Embedding portrait preview image"
)
add_custom_target(embed_portrait DEPENDS ${CMAKE_BINARY_DIR}/portrait_preview.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_portrait)
endif()
add_dependencies(pms-engine embed_portrait)

# Embed the FX-preview motion source clip (CC BY 3.0 — see CREDITS) as a byte array
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/fx_motion_webm.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_fx_motion.sh
            ${CMAKE_SOURCE_DIR}/assets/fx_preview_skater.webm
            ${CMAKE_BINARY_DIR}/fx_motion_webm.h
    DEPENDS ${CMAKE_SOURCE_DIR}/assets/fx_preview_skater.webm
            ${CMAKE_SOURCE_DIR}/scripts/embed_fx_motion.sh
    COMMENT "Embedding FX-preview motion source"
)
add_custom_target(embed_fx_motion DEPENDS ${CMAKE_BINARY_DIR}/fx_motion_webm.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_fx_motion)
endif()
add_dependencies(pms-engine embed_fx_motion)

# Embed the beauty-FX preview backdrop (assets/imgs/face.jpg) as a 9:16
# source for the beauty effects
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/fx_face.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_fx_face.sh
            ${CMAKE_SOURCE_DIR}/assets/imgs/face.jpg
            ${CMAKE_BINARY_DIR}/fx_face.h
    DEPENDS ${CMAKE_SOURCE_DIR}/assets/imgs/face.jpg
            ${CMAKE_SOURCE_DIR}/scripts/embed_fx_face.sh
    COMMENT "Embedding beauty-FX preview source"
)
add_custom_target(embed_fx_face DEPENDS ${CMAKE_BINARY_DIR}/fx_face.h)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_fx_face)
endif()
add_dependencies(pms-engine embed_fx_face)

# Embed base face photo as raw RGB — source for the camera brick's face-filter
# preview thumbnails (live landmark-warp render). Swap assets/imgs/face.jpg.
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/face_preview.h
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/embed_face.sh
            ${CMAKE_SOURCE_DIR}/assets/imgs/face.jpg
            ${CMAKE_BINARY_DIR}/face_preview.h
    DEPENDS ${CMAKE_SOURCE_DIR}/assets/imgs/face.jpg
            ${CMAKE_SOURCE_DIR}/scripts/embed_face.sh
    COMMENT "Embedding face-filter preview photo"
)
add_custom_target(embed_face DEPENDS ${CMAKE_BINARY_DIR}/face_preview.h)
add_dependencies(pms-engine embed_face)
if(NOT PMS_ENGINE_ONLY)
add_dependencies(pop-maker-studio embed_face)
endif()

# Guard: the in-app agent harness compiles src/generated/agent_tools.h, generated
# from mcp_server/server.py by tools/gen_agent_tools.py. If server.py changed
# without regenerating, fail the build so the harness can't silently ship a stale
# toolset. Regenerate with:  python3 tools/gen_agent_tools.py
# (Degrades to a no-op when the python mcp deps aren't installed — see --check.)
find_program(PYTHON3_EXECUTABLE NAMES python3 python)
if(PYTHON3_EXECUTABLE)
    add_custom_target(check_agent_tools ALL
        COMMAND ${PYTHON3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/gen_agent_tools.py --check
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking agent_tools.h is in sync with mcp_server/server.py"
    )
if(NOT PMS_ENGINE_ONLY)
    add_dependencies(pop-maker-studio check_agent_tools)
endif()
endif()

if(NOT PMS_ENGINE_ONLY)
install(TARGETS pop-maker-studio DESTINATION bin)
endif()

# Copy bundled models to build dir so the binary can find them next to itself
if(NOT PMS_ENGINE_ONLY)
add_custom_command(TARGET pop-maker-studio POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:pop-maker-studio>/models
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/models $<TARGET_FILE_DIR:pop-maker-studio>/models
    COMMENT "Copying bundled models to build dir"
)
endif()

# ── export-hubert CLI tool ────────────────────────────────────────────────────
add_executable(export-hubert
    tools/export_hubert.cpp
    src/pth_reader.cpp
    src/hubert_onnx.cpp
)

target_include_directories(export-hubert PRIVATE
    src
    ${AVCODEC_INCLUDE_DIRS}
    ${AVFORMAT_INCLUDE_DIRS}
    ${AVUTIL_INCLUDE_DIRS}
)

target_link_libraries(export-hubert PRIVATE
    ${AVCODEC_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    dl pthread
)

target_compile_options(export-hubert PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    $<$<CONFIG:Release>:-O2>
)

# ── forced_align_probe: standalone harness to verify alignment changes ────────
# Runs forced_align() against the real wav2vec2 model on a cached stem, without
# the whole transcription pipeline. See tools/forced_align_probe.cpp.
add_executable(forced_align_probe
    tools/forced_align_probe.cpp
    src/forced_align.cpp
    src/paths.cpp
)
target_include_directories(forced_align_probe PRIVATE
    src
    ${CMAKE_SOURCE_DIR}/vendor
)
if(DEFINED ONNXRUNTIME_ROOT)
    target_include_directories(forced_align_probe PRIVATE ${ONNXRUNTIME_ROOT}/include)
    target_link_directories(forced_align_probe PRIVATE ${ONNXRUNTIME_ROOT}/lib)
else()
    target_include_directories(forced_align_probe PRIVATE /usr/include/onnxruntime)
endif()
target_link_libraries(forced_align_probe PRIVATE onnxruntime dl pthread)
target_compile_options(forced_align_probe PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)

# ── analysis-parity: offline driver for audio_analysis_run (th/audio acceptance)
add_executable(analysis-parity
    tools/analysis_parity.cpp
    src/audio_analysis_run.cpp
    src/audio_analysis.cpp
    src/audio_dsp.cpp
    src/audio_whisper_coarse.cpp
    src/paths.cpp
    src/separate4.cpp
)
target_include_directories(analysis-parity PRIVATE
    src
    ${CMAKE_SOURCE_DIR}/vendor
)
if(DEFINED ONNXRUNTIME_ROOT)
    target_include_directories(analysis-parity PRIVATE ${ONNXRUNTIME_ROOT}/include)
    target_link_directories(analysis-parity PRIVATE ${ONNXRUNTIME_ROOT}/lib)
else()
    target_include_directories(analysis-parity PRIVATE /usr/include/onnxruntime)
endif()
target_link_libraries(analysis-parity PRIVATE
    onnxruntime fftw3f
    $<IF:$<TARGET_EXISTS:whisper::whisper>,whisper::whisper,whisper>
    ${AVCODEC_LIBRARIES} ${AVFORMAT_LIBRARIES} ${AVUTIL_LIBRARIES} ${SWRESAMPLE_LIBRARIES}
    dl pthread
)
target_compile_options(analysis-parity PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)

# ── bg_remove_probe: standalone harness for brick-only background removal ─────
# Decodes the cached bg_masks.mjpeg + matching proxy.mjpeg and replays the
# RemoveBackground shader math (alpha = orig.a*mask + box + softness) on CPU —
# verifies the cutout end to end (mask load, mask↔frame index sync, box
# y-orientation, softness, degenerate masks) without GL or the live app.
# See tools/bg_remove_probe.cpp.
add_executable(bg_remove_probe tools/bg_remove_probe.cpp)
target_include_directories(bg_remove_probe PRIVATE ${CMAKE_SOURCE_DIR}/vendor)
target_link_libraries(bg_remove_probe PRIVATE m)
target_compile_options(bg_remove_probe PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)

# ── vc_cli: standalone voice conversion CLI (HuBERT pipeline) ──────────────────
add_executable(vc_cli
    tools/vc_cli.cpp
    src/vc_onnx.cpp
    src/rmvpe_onnx.cpp
    src/rvc_onnx.cpp
    src/pth_reader.cpp
    src/hubert_onnx.cpp
    src/faiss_ivf.cpp
    src/paths.cpp
)
target_include_directories(vc_cli PRIVATE
    src
    ${AVCODEC_INCLUDE_DIRS}
    ${AVFORMAT_INCLUDE_DIRS}
    ${AVUTIL_INCLUDE_DIRS}
)
if(DEFINED ONNXRUNTIME_ROOT)
    target_include_directories(vc_cli PRIVATE ${ONNXRUNTIME_ROOT}/include)
    target_link_directories(vc_cli PRIVATE ${ONNXRUNTIME_ROOT}/lib)
else()
    target_include_directories(vc_cli PRIVATE /usr/include/onnxruntime)
endif()
target_link_libraries(vc_cli PRIVATE
    ${AVCODEC_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    onnxruntime fftw3f dl pthread
)
target_compile_options(vc_cli PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
)

# ── separate4_cli: standalone 4-stem separator (htdemucs pipeline) ────────────
# Runs separate_stems4 against the real htdemucs.onnx on a cached excerpt —
# verifies STFT/overlap-add/iSTFT end to end without the app or audio analysis.
# See tools/separate4_parity.py (PyTorch apply_model reference comparison).
add_executable(separate4_cli
    tools/separate4_cli.cpp
    src/separate4.cpp
    src/paths.cpp
)
target_include_directories(separate4_cli PRIVATE
    src
    ${CMAKE_SOURCE_DIR}/vendor
)
if(DEFINED ONNXRUNTIME_ROOT)
    target_include_directories(separate4_cli PRIVATE ${ONNXRUNTIME_ROOT}/include)
    target_link_directories(separate4_cli PRIVATE ${ONNXRUNTIME_ROOT}/lib)
else()
    target_include_directories(separate4_cli PRIVATE /usr/include/onnxruntime)
endif()
target_link_libraries(separate4_cli PRIVATE onnxruntime fftw3f dl pthread)
target_compile_options(separate4_cli PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
)
