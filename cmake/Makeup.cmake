# The makeup system (docs/MAKEUP.md): look documents, placement masks and frame
# geometry on every platform; the OpenGL backend and its tools on the desktop.
target_sources(pms-engine PRIVATE
    src/makeup/look.cpp
    src/makeup/library.cpp
    src/makeup/regions.cpp
    src/makeup/frame.cpp
    src/makeup/picture.cpp
)
if(NOT PMS_HEADLESS)
    set(_glsl ${CMAKE_SOURCE_DIR}/shaders/makeup)
    file(GLOB _glsl_files CONFIGURE_DEPENDS ${_glsl}/common.glsl ${_glsl}/*.vert ${_glsl}/*.frag)
    set(_makeup_gen ${CMAKE_BINARY_DIR}/makeup)
    file(MAKE_DIRECTORY ${_makeup_gen})
    add_custom_command(
        OUTPUT ${_makeup_gen}/makeup_shaders.h
        COMMAND ${CMAKE_COMMAND} -DDIR=${_glsl} -DOUT=${_makeup_gen}/makeup_shaders.h
                -P ${CMAKE_SOURCE_DIR}/cmake/EmbedMakeupShaders.cmake
        DEPENDS ${_glsl_files} ${CMAKE_SOURCE_DIR}/cmake/EmbedMakeupShaders.cmake
        COMMENT "Embedding makeup shaders"
        VERBATIM)
    target_sources(pms-engine PRIVATE src/makeup/gl_backend.cpp ${_makeup_gen}/makeup_shaders.h)
    target_include_directories(pms-engine PRIVATE ${_makeup_gen})
endif()

# Offscreen OpenGL on the real GPU, no window: Linux desktops.
if(NOT PMS_HEADLESS AND NOT APPLE)
    find_library(EGL_LIBRARY EGL REQUIRED)
    # makeup-replay: looks on recorded captures as PNGs, sheets and video.
    # makeup-smoke: document, library, mask and rendering tests.
    foreach(_tool makeup_replay makeup_smoke)
        string(REPLACE "_" "-" _name ${_tool})
        add_executable(${_name} tools/${_tool}.cpp)
        target_link_libraries(${_name} PRIVATE pms-engine ${EGL_LIBRARY})
        target_include_directories(${_name} PRIVATE src vendor)
        target_compile_definitions(${_name} PRIVATE PMS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    endforeach()
endif()
