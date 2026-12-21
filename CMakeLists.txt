cmake_minimum_required(VERSION 3.24)
project(Source2ToRoblox VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
    message(FATAL_ERROR "Source2ToRoblox targets Windows (WinHTTP, Direct3D 11, Steam registry detection).")
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# ---------------------------------------------------------------------------
# Third-party dependencies (all fetched at configure time, statically linked)
# ---------------------------------------------------------------------------
FetchContent_Declare(lz4
    URL https://github.com/lz4/lz4/archive/refs/tags/v1.10.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(zstd
    URL https://github.com/facebook/zstd/archive/refs/tags/v1.5.7.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR build/cmake)
FetchContent_Declare(meshoptimizer
    URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v0.25.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9b.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7)
FetchContent_Declare(bcdec
    GIT_REPOSITORY https://github.com/iOrange/bcdec.git
    GIT_TAG 80859ed3b7afb1c527a2a99d70c61457bea72d0c)

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_USE_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(JSON_BuildTests OFF CACHE INTERNAL "")

FetchContent_MakeAvailable(zstd meshoptimizer json)
FetchContent_Populate(lz4)
FetchContent_Populate(imgui)
FetchContent_Populate(stb)
FetchContent_Populate(bcdec)

add_library(lz4_static STATIC ${lz4_SOURCE_DIR}/lib/lz4.c)
target_include_directories(lz4_static PUBLIC ${lz4_SOURCE_DIR}/lib)

add_library(imgui_static STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/imgui_demo.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
    ${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp)
target_include_directories(imgui_static PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${imgui_SOURCE_DIR}/misc/cpp)

add_library(stb_headers INTERFACE)
target_include_directories(stb_headers INTERFACE ${stb_SOURCE_DIR} ${bcdec_SOURCE_DIR})

# ---------------------------------------------------------------------------
# Core library: Source 2 parsing, conversion, Roblox output and Open Cloud
# ---------------------------------------------------------------------------
file(GLOB_RECURSE S2R_CORE_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/src/core/*.cpp
    ${CMAKE_SOURCE_DIR}/src/source2/*.cpp
    ${CMAKE_SOURCE_DIR}/src/roblox/*.cpp
    ${CMAKE_SOURCE_DIR}/src/convert/*.cpp)

add_library(s2r_core STATIC ${S2R_CORE_SOURCES})
target_include_directories(s2r_core PUBLIC ${CMAKE_SOURCE_DIR}/src)
# ONNX Runtime (MIT) for the CLIP blood / gore check: headers only; onnxruntime.dll is loaded at run time.
target_include_directories(s2r_core PRIVATE ${CMAKE_SOURCE_DIR}/third_party/onnxruntime/include)
target_link_libraries(s2r_core PUBLIC
    lz4_static libzstd_static meshoptimizer nlohmann_json::nlohmann_json stb_headers
    winhttp bcrypt advapi32 shell32 ole32 windowsapp user32)
target_compile_definitions(s2r_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(s2r_core PRIVATE /W4 /wd4100 /wd4127 /wd4244 /wd4267 /wd4305 /utf-8 /permissive- /MP)
endif()

# Lua scripts (Studio plugin, runtime scripts) are embedded into the binaries.
set(S2R_EMBEDS
    "plugin/S2R_Finalizer.lua|kStudioPlugin|EmbeddedPlugin.h"
    "scripts/S2R_Runtime.server.lua|kRuntimeScript|EmbeddedRuntime.h"
    "scripts/S2R_Soundscapes.client.lua|kSoundscapeScript|EmbeddedSoundscapes.h"
    "scripts/S2R_CloudFinalize.lua|kCloudFinalizeScript|EmbeddedCloudFinalize.h")
set(S2R_EMBED_HEADERS)
foreach(entry ${S2R_EMBEDS})
    string(REPLACE "|" ";" parts "${entry}")
    list(GET parts 0 src)
    list(GET parts 1 sym)
    list(GET parts 2 hdr)
    set(out ${CMAKE_BINARY_DIR}/generated/${hdr})
    add_custom_command(
        OUTPUT ${out}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_SOURCE_DIR}/${src} -DOUTPUT=${out} -DSYMBOL=${sym} -P ${CMAKE_SOURCE_DIR}/cmake/EmbedText.cmake
        DEPENDS ${CMAKE_SOURCE_DIR}/${src} ${CMAKE_SOURCE_DIR}/cmake/EmbedText.cmake
        COMMENT "Embedding ${src}")
    list(APPEND S2R_EMBED_HEADERS ${out})
endforeach()
add_custom_target(s2r_embed DEPENDS ${S2R_EMBED_HEADERS})
add_dependencies(s2r_core s2r_embed)
target_include_directories(s2r_core PUBLIC ${CMAKE_BINARY_DIR}/generated)

# ---------------------------------------------------------------------------
# Executables
# ---------------------------------------------------------------------------
# Shared application layer: game detection, settings (DPAPI), job queue.
add_library(s2r_app STATIC src/app/GameLibrary.cpp src/app/AppSettings.cpp src/app/JobQueue.cpp src/app/FlaggedStore.cpp)
target_link_libraries(s2r_app PUBLIC s2r_core crypt32 advapi32)
if(MSVC)
    target_compile_options(s2r_app PRIVATE /W4 /wd4100 /wd4244 /wd4267 /utf-8 /permissive-)
endif()

add_executable(Source2ToRoblox WIN32 src/app/main_gui.cpp src/app/app.rc)
target_link_libraries(Source2ToRoblox PRIVATE s2r_app imgui_static d3d11 dxgi d3dcompiler dwmapi)
if(MSVC)
    target_compile_options(Source2ToRoblox PRIVATE /utf-8 /permissive-)
endif()

add_executable(s2r-cli src/app/main_cli.cpp src/app/cli.rc)
target_link_libraries(s2r-cli PRIVATE s2r_app)
if(MSVC)
    target_compile_options(s2r-cli PRIVATE /utf-8 /permissive-)
endif()

# Cloud edition: the same converter, but it finishes places on Roblox (Open Cloud Luau Execution on a Team Create
# server) instead of needing the Studio plugin. Built from the same sources with S2R_CLOUD_EDITION.
add_executable(Source2ToRoblox-Cloud WIN32 src/app/main_gui.cpp src/app/app.rc)
target_link_libraries(Source2ToRoblox-Cloud PRIVATE s2r_app imgui_static d3d11 dxgi d3dcompiler dwmapi)
target_compile_definitions(Source2ToRoblox-Cloud PRIVATE S2R_CLOUD_EDITION=1)
add_executable(s2r-cloud-cli src/app/main_cli.cpp src/app/cli.rc)
target_link_libraries(s2r-cloud-cli PRIVATE s2r_app)
target_compile_definitions(s2r-cloud-cli PRIVATE S2R_CLOUD_EDITION=1)
if(MSVC)
    target_compile_options(Source2ToRoblox-Cloud PRIVATE /utf-8 /permissive-)
    target_compile_options(s2r-cloud-cli PRIVATE /utf-8 /permissive-)
endif()

# The blood / gore model runs next to the programs: onnxruntime.dll and models/clip-vit-b32-vision-int8.onnx.
set(S2R_ORT_DLL ${CMAKE_SOURCE_DIR}/third_party/onnxruntime/lib/onnxruntime.dll)
set(S2R_GORE_MODEL ${CMAKE_SOURCE_DIR}/models/clip-vit-b32/vision_model_int8.onnx)
if(EXISTS ${S2R_ORT_DLL} AND EXISTS ${S2R_GORE_MODEL})
    add_custom_target(s2r_gore_model ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:s2r-cli>/models
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${S2R_ORT_DLL} $<TARGET_FILE_DIR:s2r-cli>/
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${S2R_GORE_MODEL} $<TARGET_FILE_DIR:s2r-cli>/models/clip-vit-b32-vision-int8.onnx
        COMMENT "Copying ONNX Runtime and the CLIP gore model")
else()
    message(WARNING "ONNX Runtime or the CLIP model is missing: the blood / gore model check will be unavailable")
endif()
