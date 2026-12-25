# Recorded captures and Studio Link (docs/MAKEUP.md): the desktop end of the
# phone connection. The phone has its own client, so headless builds skip it.
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET openssl)

set(PMS_LINK_SOURCES
    src/makeup/capture.cpp
    src/makeup/link.cpp
    src/makeup/link_wire.cpp
    vendor/qrcodegen/qrcodegen.cpp
)
target_sources(pms-engine PRIVATE ${PMS_LINK_SOURCES})
target_include_directories(pms-engine PRIVATE vendor/qrcodegen)
target_link_libraries(pms-engine PUBLIC PkgConfig::OPENSSL)

# The tools below need none of the rest of the engine; compiling just these
# files keeps them quick to build, also under sanitizers.
add_library(studio-link-tools STATIC EXCLUDE_FROM_ALL
    ${PMS_LINK_SOURCES} src/arkit_eyes.cpp src/arkit_lips.cpp src/arkit_face.cpp src/paths.cpp)
target_include_directories(studio-link-tools PUBLIC src vendor vendor/qrcodegen ${TURBOJPEG_INCLUDE_DIRS})
if(DEFINED ONNXRUNTIME_ROOT)
    target_include_directories(studio-link-tools PUBLIC
        ${ONNXRUNTIME_ROOT}/include ${ONNXRUNTIME_ROOT}/include/onnxruntime)
    target_link_directories(studio-link-tools PUBLIC ${ONNXRUNTIME_ROOT}/lib)
else()
    target_include_directories(studio-link-tools PUBLIC /usr/include/onnxruntime)
endif()
target_link_libraries(studio-link-tools PUBLIC PkgConfig::OPENSSL ${TURBOJPEG_LIBRARIES} onnxruntime pthread)
target_compile_options(studio-link-tools PRIVATE -Wall -Wextra -Wno-unused-parameter)

# link-phone-sim: connects like the phone and streams a recorded capture.
# link-smoke: protocol, security and capture tests; `link-smoke serve` runs the
# desktop end without a window.
foreach(_tool link_phone_sim link_smoke)
    string(REPLACE "_" "-" _name ${_tool})
    add_executable(${_name} tools/${_tool}.cpp)
    target_link_libraries(${_name} PRIVATE studio-link-tools)
    target_compile_options(${_name} PRIVATE -Wall -Wextra -Wno-unused-parameter)
endforeach()
