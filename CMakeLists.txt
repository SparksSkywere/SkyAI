cmake_minimum_required(VERSION 3.24)
project(SkyAI VERSION 0.8.0 LANGUAGES CXX C)

# Keep global C++ standard unset so dependencies (e.g. llama.cpp) use their own C++17 standard
# without C++20 char8_t string-literal breakage; SkyAI itself is compiled as C++20 below.
set(CMAKE_CXX_EXTENSIONS OFF)

# Force static libraries so SkyAI.exe is a lean, self-contained native binary
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# Option: CUDA acceleration (auto-detects nvcc; targets RTX 2060 SUPER Turing SM 7.5)
set(SKYAI_CUDA "AUTO" CACHE STRING "CUDA backend mode: AUTO, ON, or OFF")
set_property(CACHE SKYAI_CUDA PROPERTY STRINGS AUTO ON OFF)

option(SKYAI_VULKAN "Build the Vulkan GPU backend (NVIDIA/AMD/Intel GPUs)" ON)
option(SKYAI_OPENVINO "EXPERIMENTAL: build the OpenVINO backend (Intel CPU/GPU/NPU). Needs OpenVINO runtime." OFF)
option(SKYAI_HEXAGON "EXPERIMENTAL: build the Qualcomm Hexagon NPU backend. Needs the Hexagon SDK." OFF)

set(SKYAI_USE_CUDA OFF)
if(SKYAI_CUDA STREQUAL "ON")
    set(SKYAI_USE_CUDA ON)
elseif(SKYAI_CUDA STREQUAL "AUTO")
    include(CheckLanguage)
    check_language(CUDA)
    if(CMAKE_CUDA_COMPILER)
        set(SKYAI_USE_CUDA ON)
        message(STATUS "SkyAI: CUDA compiler detected (${CMAKE_CUDA_COMPILER}) -> enabling CUDA SM 7.5")
    else()
        message(STATUS "SkyAI: CUDA compiler (nvcc) not found -> building with CPU backend (install CUDA Toolkit and rebuild with -DSKYAI_CUDA=ON for GPU acceleration)")
    endif()
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# ---------------------------------------------------------------------------
# 1. llama.cpp (libllama + libggml ONLY — zero server, zero web UI, zero curl/OpenSSL)
# ---------------------------------------------------------------------------
set(LLAMA_BUILD_SERVER   OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS    OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON   OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_APP      OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_UI       OFF CACHE BOOL "" FORCE)
set(LLAMA_CONNECT        OFF CACHE BOOL "" FORCE)
set(LLAMA_OPENSSL        OFF CACHE BOOL "" FORCE)
set(LLAMA_CURL           OFF CACHE BOOL "" FORCE)
set(LLAMA_SUBPROCESS     OFF CACHE BOOL "" FORCE)
set(LLAMA_TOOLS_INSTALL  OFF CACHE BOOL "" FORCE)
set(LLAMA_TESTS_INSTALL  OFF CACHE BOOL "" FORCE)
set(GGML_NATIVE          OFF CACHE BOOL "" FORCE)

if(SKYAI_USE_CUDA)
    set(CMAKE_CUDA_ARCHITECTURES "75" CACHE STRING "Target Turing SM 7.5 (RTX 2060 SUPER)" FORCE)
    set(GGML_CUDA ON CACHE BOOL "" FORCE)
    set(GGML_CUDA_F16 ON CACHE BOOL "" FORCE)
else()
    set(GGML_CUDA OFF CACHE BOOL "" FORCE)
endif()

if(SKYAI_VULKAN)
    set(GGML_VULKAN ON CACHE BOOL "" FORCE)
else()
    set(GGML_VULKAN OFF CACHE BOOL "" FORCE)
endif()
set(GGML_OPENVINO ${SKYAI_OPENVINO} CACHE BOOL "" FORCE)
set(GGML_HEXAGON ${SKYAI_HEXAGON} CACHE BOOL "" FORCE)

FetchContent_Declare(
    llama_cpp
    GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
    GIT_TAG        2da0b02475e852c933bc6613ca86b9a2161440ee
    GIT_SHALLOW    TRUE
)

# ---------------------------------------------------------------------------
# 2. SDL3 (static window + input backend)
# ---------------------------------------------------------------------------
set(SDL_STATIC          ON  CACHE BOOL "" FORCE)
set(SDL_SHARED          OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY    OFF CACHE BOOL "" FORCE)
set(SDL_TESTS           OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES        OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL ON  CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.4.22
    GIT_SHALLOW    TRUE
)

# ---------------------------------------------------------------------------
# 3. Dear ImGui (docking branch, pinned commit)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        b8287e786bd5003f5c9f6e41949a2bf9f66ed819
    GIT_SHALLOW    TRUE
)

# ---------------------------------------------------------------------------
# 4. nlohmann/json (pinned release)
# ---------------------------------------------------------------------------
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.12.0
    GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(llama_cpp SDL3 imgui nlohmann_json)

# MSVC rejects array-reference lambda parameters when the argument comes from the
# conditional-operator shader macros in ggml-vulkan.cpp. Apply a tiny local fix
# to the fetched source (idempotent).
if(MSVC AND SKYAI_VULKAN)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND ${GIT_EXECUTABLE} apply --reverse --check ${CMAKE_CURRENT_SOURCE_DIR}/cmake/llama-vulkan-msvc.patch
                        WORKING_DIRECTORY ${llama_cpp_SOURCE_DIR} RESULT_VARIABLE _skyai_patch_applied
                        OUTPUT_QUIET ERROR_QUIET)
        if(NOT _skyai_patch_applied EQUAL 0)
            execute_process(COMMAND ${GIT_EXECUTABLE} apply ${CMAKE_CURRENT_SOURCE_DIR}/cmake/llama-vulkan-msvc.patch
                            WORKING_DIRECTORY ${llama_cpp_SOURCE_DIR} RESULT_VARIABLE _skyai_patch_rc)
            if(NOT _skyai_patch_rc EQUAL 0)
                message(WARNING "SkyAI: could not apply cmake/llama-vulkan-msvc.patch")
            endif()
        endif()
    endif()
endif()

# Build Dear ImGui static library
set(IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
)

if(WIN32)
    list(APPEND IMGUI_SOURCES ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
else()
    find_package(Vulkan REQUIRED)
    list(APPEND IMGUI_SOURCES ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
endif()

add_library(skyai_imgui STATIC ${IMGUI_SOURCES})
target_include_directories(skyai_imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(skyai_imgui PUBLIC SDL3::SDL3-static)
if(WIN32)
    target_link_libraries(skyai_imgui PUBLIC d3d11 dxgi)
else()
    target_link_libraries(skyai_imgui PUBLIC Vulkan::Vulkan)
endif()

# ---------------------------------------------------------------------------
# SkyAI Native Executable
# ---------------------------------------------------------------------------
# Windows: compile assets/skyai.rc (app icon + version info) into SkyAI.exe via rc.exe
if(WIN32)
    enable_language(RC)
endif()

add_executable(SkyAI
    src/main.cpp
    src/telemetry/telemetry.cpp
    src/security/gguf_inspector.cpp
    src/engine/llama_engine.cpp
    src/engine/context_manager.cpp
    src/storage/bot_store.cpp
    src/workspace/project_store.cpp
    src/tools/tool_engine.cpp
    src/models/model_download.cpp
    src/mcp/mcp_server.cpp
    src/ui/app_ui.cpp
    src/ui/flow_ui.cpp
    src/ui/training_ui.cpp
    src/flows/flow.cpp
    src/flows/flow_runner.cpp
    src/training/training_manager.cpp
)

if(WIN32)
    target_sources(SkyAI PRIVATE assets/skyai.rc)
    # rc.exe resolves "skyai.ico" relative to the .rc file's directory
    set_source_files_properties(assets/skyai.rc PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/skyai.ico")
endif()

target_compile_features(SkyAI PRIVATE cxx_std_20)
target_include_directories(SkyAI PRIVATE src)
target_link_libraries(SkyAI PRIVATE
    skyai_imgui
    llama
    nlohmann_json::nlohmann_json
)

target_compile_definitions(SkyAI PRIVATE
    SKYAI_VERSION="0.8.0"
    SKYAI_OFFLINE_ONLY=1
    $<$<BOOL:${SKYAI_USE_CUDA}>:SKYAI_HAS_CUDA=1>
    $<$<BOOL:${SKYAI_VULKAN}>:SKYAI_HAS_VULKAN=1>
    $<$<NOT:$<BOOL:${SKYAI_VULKAN}>>:SKYAI_HAS_VULKAN=0>
    $<$<NOT:$<BOOL:${SKYAI_USE_CUDA}>>:SKYAI_HAS_CUDA=0>
    $<$<PLATFORM_ID:Windows>:NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS>
)

if(MSVC)
    target_compile_options(SkyAI PRIVATE /W3 /utf-8 /EHsc)
    set_target_properties(SkyAI PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
    )
    target_link_libraries(SkyAI PRIVATE psapi)
else()
    target_compile_options(SkyAI PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(SkyAI PRIVATE dl pthread)
endif()
