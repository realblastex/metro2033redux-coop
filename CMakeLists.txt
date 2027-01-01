cmake_minimum_required(VERSION 3.20)
project(metro2033redux_coop VERSION 0.6.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
    add_compile_options(/utf-8)
endif()
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
# The C++ runtime goes into the DLL: with an older MSVCP140.dll than this compiler's on the player's PC every std::mutex would crash
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# MinHook (BSD-2-Clause, see third_party/minhook/LICENSE.txt)
add_library(minhook STATIC
    third_party/minhook/buffer.c third_party/minhook/hook.c
    third_party/minhook/trampoline.c third_party/minhook/hde/hde64.c)
target_include_directories(minhook PUBLIC third_party/minhook)

# Dear ImGui (MIT, see third_party/imgui/LICENSE.txt and VERSION.txt): draws the in-game menu
add_library(imgui STATIC
    third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp third_party/imgui/imgui_impl_dx11.cpp)
target_include_directories(imgui PUBLIC third_party/imgui)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS IMGUI_DISABLE_DEBUG_TOOLS
    IMGUI_DISABLE_WIN32_DEFAULT_CLIPBOARD_FUNCTIONS IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)

# The mod: players install it as dinput8.dll, the launcher loads it by its own name
add_library(metro_coop SHARED src/dllmain.cpp src/display.cpp src/engine.cpp src/lan.cpp src/logger.cpp src/presence.cpp src/steam.cpp src/ui.cpp)
target_link_libraries(metro_coop PRIVATE minhook imgui user32 ws2_32)
target_compile_definitions(metro_coop PRIVATE COOP_VERSION="${PROJECT_VERSION}")

# Self-check: cmake --build build --config Release --target lan_test, then run build\Release\lan_test.exe
add_executable(lan_test EXCLUDE_FROM_ALL tests/lan_test.cpp src/logger.cpp)
target_link_libraries(lan_test PRIVATE ws2_32)

# Steam for two or three copies on one PC, and the self-check of the lobby code: build it, then run build\Release\steam_test.exe
add_library(steam_mock SHARED EXCLUDE_FROM_ALL tests/steam_mock.cpp)
target_link_libraries(steam_mock PRIVATE ws2_32)
add_executable(steam_test EXCLUDE_FROM_ALL tests/steam_test.cpp src/logger.cpp)
target_link_libraries(steam_test PRIVATE minhook ws2_32)
add_dependencies(steam_test steam_mock)  # with an older one than the test expects, it hangs

# Self-check of what Discord and Epic Games get: build it, then run build\Release\presence_test.exe
add_executable(presence_test EXCLUDE_FROM_ALL tests/presence_test.cpp src/logger.cpp)

# Self-check of the pose that the other player's hands get: build it, then run build\Release\limbs_test.exe
add_executable(limbs_test EXCLUDE_FROM_ALL tests/limbs_test.cpp)

# For tests: starts a second copy of the game next to the first and loads the DLL; goes into <game dir>\metro_coop\
add_executable(MetroCoopLauncher WIN32 injector/launcher.cpp)
target_link_libraries(MetroCoopLauncher PRIVATE bcrypt)
