# The makeup system (docs/MAKEUP.md): look documents, placement masks and frame
# geometry on every platform; the OpenGL backend and its tools on the desktop,
# the Metal backend on Apple.
target_sources(pms-engine PRIVATE
    src/makeup/look.cpp
    src/makeup/shades.cpp
    src/makeup/library.cpp
    src/makeup/regions.cpp
    src/makeup/frame.cpp
    src/makeup/picture.cpp
)
set(_makeup_gen ${CMAKE_BINARY_DIR}/makeup)
file(MAKE_DIRECTORY ${_makeup_gen})
target_include_directories(pms-engine PRIVATE ${_makeup_gen})

set(_looks ${CMAKE_SOURCE_DIR}/models/face/arkit)
file(GLOB _look_files CONFIGURE_DEPENDS ${_looks}/*.json)
add_custom_command(
    OUTPUT ${_makeup_gen}/makeup_looks.h
    COMMAND ${CMAKE_COMMAND} -DDIR=${_looks} -DOUT=${_makeup_gen}/makeup_looks.h
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedLooks.cmake
    DEPENDS ${_look_files} ${CMAKE_SOURCE_DIR}/cmake/EmbedLooks.cmake
    COMMENT "Embedding built-in looks"
    VERBATIM)
target_sources(pms-engine PRIVATE ${_makeup_gen}/makeup_looks.h)

if(APPLE)
    # The Metal shaders are generated where glslang and spirv-cross are and
    # committed; a build never ships ones that are older than the GLSL.
    file(GLOB _glsl CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/shaders/makeup/*)
    list(SORT _glsl)
    list(APPEND _glsl ${CMAKE_SOURCE_DIR}/tools/transpile_makeup.py)
    set_property(DIRECTORY ${CMAKE_SOURCE_DIR} APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_glsl})
    set(_sums "")
    foreach(_f ${_glsl})
        file(SHA256 ${_f} _sum)
        string(APPEND _sums ${_sum})
    endforeach()
    string(SHA256 _sum "${_sums}")
    file(STRINGS ${CMAKE_SOURCE_DIR}/src/generated/makeup_msl.h _have REGEX "^// sources ")
    if(NOT _have STREQUAL "// sources ${_sum}")
        message(FATAL_ERROR "src/generated/makeup_msl.h is out of date: run tools/transpile_makeup.py")
    endif()
    target_sources(pms-engine PRIVATE src/makeup/metal_backend.mm)
    set_source_files_properties(src/makeup/metal_backend.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

if(NOT PMS_HEADLESS)
    set(_glsl ${CMAKE_SOURCE_DIR}/shaders/makeup)
    file(GLOB _glsl_files CONFIGURE_DEPENDS ${_glsl}/common.glsl ${_glsl}/*.vert ${_glsl}/*.frag)
    add_custom_command(
        OUTPUT ${_makeup_gen}/makeup_shaders.h
        COMMAND ${CMAKE_COMMAND} -DDIR=${_glsl} -DOUT=${_makeup_gen}/makeup_shaders.h
                -P ${CMAKE_SOURCE_DIR}/cmake/EmbedMakeupShaders.cmake
        DEPENDS ${_glsl_files} ${CMAKE_SOURCE_DIR}/cmake/EmbedMakeupShaders.cmake
        COMMENT "Embedding makeup shaders"
        VERBATIM)
    target_sources(pms-engine PRIVATE src/makeup/gl_backend.cpp ${_makeup_gen}/makeup_shaders.h)
endif()

# Offscreen OpenGL on the real GPU, no window: Linux desktops.
if(NOT PMS_HEADLESS AND NOT APPLE)
    find_library(EGL_LIBRARY EGL REQUIRED)
    # makeup-replay: looks on recorded captures as PNGs, sheets and video.
    # makeup-smoke: document, library, mask and rendering tests.
    # lip-check: how steadily and how well the lip border follows the wearer.
    foreach(_tool makeup_replay makeup_smoke lip_check)
        string(REPLACE "_" "-" _name ${_tool})
        add_executable(${_name} tools/${_tool}.cpp)
        target_link_libraries(${_name} PRIVATE pms-engine ${EGL_LIBRARY})
        target_include_directories(${_name} PRIVATE src vendor)
        target_compile_definitions(${_name} PRIVATE PMS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    endforeach()
endif()

# studio-smoke: the desktop studio's logic without its window.
if(NOT PMS_ENGINE_ONLY AND NOT PMS_HEADLESS)
    add_executable(studio-smoke tools/studio_smoke.cpp
        src/ui/makeup/document.cpp src/ui/makeup/history.cpp src/ui/makeup/view.cpp)
    target_link_libraries(studio-smoke PRIVATE pms-engine)
    target_include_directories(studio-smoke PRIVATE src ${CMAKE_SOURCE_DIR}/vendor)
    set_target_properties(studio-smoke PROPERTIES CXX_STANDARD 20)
endif()
