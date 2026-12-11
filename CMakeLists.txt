cmake_minimum_required (VERSION 3.22)

project(6809sbc
  LANGUAGES CXX
  VERSION 0.3.0
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- Dependencies -----------------------------------------------------------
include(FetchContent)

# FTXUI terminal UI (pinned release tag)
FetchContent_Declare(ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  GIT_TAG        v7.0.3
  GIT_SHALLOW    TRUE
)

# MC6809 CPU emulator (pinned commit, v0.19)
FetchContent_Declare(mc6809
  GIT_REPOSITORY https://github.com/elmerucr/mc6809.git
  GIT_TAG        5bad24375961418d6591491929aea1f4dc8cb90f
  GIT_SHALLOW    TRUE
)

# ImGui (pinned v1.91.5)
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.91.5
  GIT_SHALLOW    TRUE
)

# SDL3 (pinned release-3.2.6)
FetchContent_Declare(SDL3
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG        release-3.2.6
  GIT_SHALLOW    TRUE
)

# SDL3 options (set before MakeAvailable)
set(SDL_VIDEO ON CACHE BOOL "" FORCE)
set(SDL_RENDER ON CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)

set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ftxui)

FetchContent_MakeAvailable(mc6809)

# mc6809 upstream ships no library target, so build the CPU sources here.
add_library(mc6809_core STATIC
  ${mc6809_SOURCE_DIR}/src/mc6809.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_addressing_modes.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_disassembler.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_instructions.cpp
)
target_include_directories(mc6809_core PUBLIC ${mc6809_SOURCE_DIR}/src)
target_compile_options(mc6809_core PRIVATE -O3)

# ImGui + SDL3 backend --------------------------------------------------------
FetchContent_MakeAvailable(imgui SDL3)

# Build ImGui core sources
add_library(imgui_core STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
)
target_include_directories(imgui_core PUBLIC ${imgui_SOURCE_DIR})
target_compile_options(imgui_core PRIVATE -O3)

# Build ImGui SDL3 + SDL_Renderer backend
add_library(imgui_backend STATIC
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp
)
target_include_directories(imgui_backend PUBLIC
  ${imgui_SOURCE_DIR}
  ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(imgui_backend PUBLIC imgui_core SDL3::SDL3)
target_compile_options(imgui_backend PRIVATE -O3)

# --- Emulator core (shared by CLI and TUI) -----------------------------------
add_library(sbc_core STATIC
  src/emulator.cpp
)
target_include_directories(sbc_core PUBLIC src)
target_link_libraries(sbc_core PUBLIC mc6809_core)

# --- CLI ----------------------------------------------------------------------
add_executable(6809sbc
  src/main.cpp
)
target_link_libraries(6809sbc PRIVATE sbc_core)

# --- TUI ----------------------------------------------------------------------
add_executable(6809sbc-tui
  src/main_tui.cpp
)
target_link_libraries(6809sbc-tui PRIVATE
  sbc_core
  PRIVATE ftxui::screen
  PRIVATE ftxui::dom
  PRIVATE ftxui::component
)

# --- GUI ----------------------------------------------------------------------
add_executable(6809sbc-gui
  src/main_gui.cpp
)
target_link_libraries(6809sbc-gui PRIVATE
  sbc_core
  imgui_backend
)