cmake_minimum_required(VERSION 3.24)
project(vodka_radio_mod LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Common compiler flags: strict warnings, Windows 10/11 UCRT APIs, zero network code.
add_library(vodka_radio_common INTERFACE)
target_compile_definitions(vodka_radio_common INTERFACE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)
target_compile_options(vodka_radio_common INTERFACE
    -Wall -Wextra -Wpedantic -Wno-unknown-pragmas
)

# Pure logic library (testable completely offline without WASAPI/HUD)
add_library(vodka_radio_core STATIC
    src/config.cpp
    src/metadata.cpp
    src/playlist.cpp
)
target_include_directories(vodka_radio_core PUBLIC src)
target_link_libraries(vodka_radio_core PUBLIC vodka_radio_common)

# Full Windows runtime library (Media Foundation local decoder, WASAPI shared output, XApu 3D radio hook, Custom VODKA station, GDI+ HUD, Engine)
add_library(vodka_radio_runtime STATIC
    src/audio_decoder.cpp
    src/wasapi_output.cpp
    src/custom_radio_station.cpp
    src/xapu_radio_hook.cpp
    src/radio_hud.cpp
    src/radio_engine.cpp
)
target_include_directories(vodka_radio_runtime PUBLIC src)
target_link_libraries(vodka_radio_runtime PUBLIC
    vodka_radio_core
    ole32
    uuid
    mmdevapi
    avrt
    mfplat
    mfreadwrite
    mfuuid
    propsys
    gdiplus
    gdi32
    user32
    shlwapi
)

# 1. Mod DLL for VODKA mods\ or LARP_MODS_DIR (zero extra runtime DLL dependencies)
add_library(vodka_radio_mod SHARED
    src/dll_main.cpp
)
set_target_properties(vodka_radio_mod PROPERTIES
    PREFIX ""
    OUTPUT_NAME "vodka_radio_mod"
)
target_link_libraries(vodka_radio_mod PRIVATE vodka_radio_runtime)
target_link_options(vodka_radio_mod PRIVATE
    -static-libgcc
    -static-libstdc++
    -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
)

# 2. Offline Unit Tests (no game launch required)
add_executable(vodka_radio_tests
    tests/test_main.cpp
)
target_link_libraries(vodka_radio_tests PRIVATE vodka_radio_runtime)
target_link_options(vodka_radio_tests PRIVATE
    -static-libgcc
    -static-libstdc++
    -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
)

# 3. Standalone Offline Desktop Preview (audio + hotkeys + GTA-style cover HUD, no game needed)
add_executable(vodka_radio_preview
    tools/preview_main.cpp
)
target_link_libraries(vodka_radio_preview PRIVATE vodka_radio_runtime)
target_link_options(vodka_radio_preview PRIVATE
    -static-libgcc
    -static-libstdc++
    -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
)
