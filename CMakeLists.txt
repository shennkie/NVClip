cmake_minimum_required(VERSION 3.24)
project(NVClip VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(DEPS_DIR "${CMAKE_SOURCE_DIR}/deps" CACHE PATH "Path to binary dependencies")

if(NOT EXISTS "${DEPS_DIR}/ffmpeg/lib/avformat.lib" OR NOT EXISTS "${DEPS_DIR}/ffmpeg/include/libavformat/avformat.h")
    message(FATAL_ERROR "FFmpeg dependencies missing in ${DEPS_DIR}/ffmpeg. Run scripts/fetch_deps.ps1 first.")
endif()

if(NOT EXISTS "${DEPS_DIR}/mpv/include/mpv/client.h" OR NOT EXISTS "${DEPS_DIR}/mpv/bin/libmpv-2.dll")
    message(FATAL_ERROR "libmpv dependencies missing in ${DEPS_DIR}/mpv. Run scripts/fetch_deps.ps1 first.")
endif()

include(FetchContent)

# NVENC headers (NEVER download from nvidia.com)
FetchContent_Declare(
    nv_codec_headers
    GIT_REPOSITORY https://github.com/FFmpeg/nv-codec-headers.git
    GIT_TAG        n13.0.19.0
    GIT_SHALLOW    TRUE
)

# Dear ImGui (no CMakeLists.txt upstream; we build a static library explicitly below)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.9
    GIT_SHALLOW    TRUE
)

# nlohmann/json
set(JSON_BuildTests OFF CACHE INTERNAL "")
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.12.0
    GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(nv_codec_headers imgui nlohmann_json)

# Explicit ImGui static library target
add_library(imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
)

target_include_directories(imgui PUBLIC
    "${imgui_SOURCE_DIR}"
    "${imgui_SOURCE_DIR}/backends"
)

target_compile_definitions(imgui PUBLIC
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(imgui PRIVATE /utf-8 /W3)
endif()

target_link_libraries(imgui PUBLIC
    d3d11.lib
    dwmapi.lib
)

# Collect module source files
file(GLOB_RECURSE NVCLIP_MODULE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/src/hardware/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/video/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/audio/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/buffer/*.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/*.cpp"
)

add_library(nvclip_core STATIC ${NVCLIP_MODULE_SOURCES})

target_include_directories(nvclip_core PUBLIC
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src"
    "${nv_codec_headers_SOURCE_DIR}/include"
    "${DEPS_DIR}/ffmpeg/include"
    "${DEPS_DIR}/mpv/include"
)

target_compile_definitions(nvclip_core PUBLIC
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(nvclip_core PUBLIC
        /std:c++20
        /utf-8
        /permissive-
        /W3
        /EHsc
        /bigobj
    )
endif()

# Link FFmpeg MSVC import libs and standard Windows libraries.
# NOTE: Do NOT link nvml.lib, nvencodeapi.lib, or mpv.lib (NVENC and libmpv load dynamically at runtime).
target_link_libraries(nvclip_core PUBLIC
    imgui
    nlohmann_json::nlohmann_json
    "${DEPS_DIR}/ffmpeg/lib/avformat.lib"
    "${DEPS_DIR}/ffmpeg/lib/avcodec.lib"
    "${DEPS_DIR}/ffmpeg/lib/avutil.lib"
    "${DEPS_DIR}/ffmpeg/lib/swscale.lib"
    "${DEPS_DIR}/ffmpeg/lib/swresample.lib"
    windowsapp.lib
    d3d11.lib
    dxgi.lib
    dwmapi.lib
    ole32.lib
    mmdevapi.lib
    avrt.lib
    shell32.lib
    user32.lib
    gdi32.lib
    propsys.lib
    windowscodecs.lib
)

# Helper to copy FFmpeg DLLs and libmpv-2.dll beside executable targets
function(nvclip_copy_runtime_dlls target)
    file(GLOB _ffmpeg_dlls "${DEPS_DIR}/ffmpeg/bin/*.dll")
    foreach(_dll IN LISTS _ffmpeg_dlls)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_dll}"
                "$<TARGET_FILE_DIR:${target}>"
        )
    endforeach()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DEPS_DIR}/mpv/bin/libmpv-2.dll"
            "$<TARGET_FILE_DIR:${target}>"
    )
endfunction()

# Windows GUI executable (no console window)
add_executable(NVClip WIN32
    "${CMAKE_SOURCE_DIR}/src/main.cpp"
)

target_link_libraries(NVClip PRIVATE nvclip_core)
nvclip_copy_runtime_dlls(NVClip)

# CTest unit test target (console subsystem)
enable_testing()

file(GLOB_RECURSE NVCLIP_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/tests/*.cpp"
)

if(NVCLIP_TEST_SOURCES)
    add_executable(NVClip_tests ${NVCLIP_TEST_SOURCES})
    target_link_libraries(NVClip_tests PRIVATE nvclip_core)
    nvclip_copy_runtime_dlls(NVClip_tests)
    add_test(NAME NVClipUnitTests COMMAND NVClip_tests)
endif()
