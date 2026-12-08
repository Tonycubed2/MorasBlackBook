cmake_minimum_required(VERSION 3.21)

# Mora's Black Book - type what you want changed (MCM menus, F1 menu, player stats) and an AI does it.
project(MorasBlackBook VERSION 4.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(/utf-8)

find_package(DirectXTK CONFIG REQUIRED)
find_package(CommonLibSSE CONFIG REQUIRED)

# MinHook (BSD 2-clause, third_party/minhook): its own small C library, so the plugin's C++ settings do not touch it
add_library(mbb_minhook STATIC
    third_party/minhook/src/hook.c
    third_party/minhook/src/buffer.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(mbb_minhook PUBLIC third_party/minhook/include)

# ReSaver Plus's AI chat (copied from ReSaverHelper\rspp-src): the same engines, presets and model picker
set(RSPP_SOURCES
    rspp-src/gui/Ai.cpp
    rspp-src/gui/Net.cpp
    rspp-src/core/Json.cpp
    rspp-src/core/Text.cpp
)

add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/F1.cpp
    src/Mcm.cpp
    src/Stats.cpp
    src/AiSource.cpp
    src/Page.cpp
    src/Mods.cpp
    src/Console.cpp
    ${RSPP_SOURCES}
)

target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
set_source_files_properties(${RSPP_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_DEFINITIONS "RESAVERPP_VERSION=\"MorasBlackBook\"")

target_include_directories(${PROJECT_NAME} PRIVATE src src/aishim rspp-src)

target_compile_definitions(${PROJECT_NAME}
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        SKSE_SUPPORT_XBYAK
)

# HTTPS for the AI: winhttp; the API key kept with DPAPI: crypt32
target_link_libraries(${PROJECT_NAME}
    PRIVATE
        CommonLibSSE::CommonLibSSE
        mbb_minhook
        winhttp
        crypt32
        shell32
        ole32
        advapi32
        gdiplus
)

set_target_properties(${PROJECT_NAME} PROPERTIES
    OUTPUT_NAME "MorasBlackBook"
)

# the same C runtime as the plugin
get_target_property(_mbb_rt ${PROJECT_NAME} MSVC_RUNTIME_LIBRARY)
if(_mbb_rt)
    set_target_properties(mbb_minhook PROPERTIES MSVC_RUNTIME_LIBRARY "${_mbb_rt}")
endif()
