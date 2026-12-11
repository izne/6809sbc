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

# NanoGUI for cross-platform GUI (pinned commit from master)
FetchContent_Declare(nanogui
  GIT_REPOSITORY https://github.com/wjakob/nanogui.git
  GIT_TAG        e9ec8a1a9861cf578d9c6e85a6420080aa715c03
  GIT_SHALLOW    TRUE
)

set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ftxui)
FetchContent_MakeAvailable(nanogui)

# mc6809 upstream ships no library target, so build the CPU sources here.
add_library(mc6809_core STATIC
  ${mc6809_SOURCE_DIR}/src/mc6809.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_addressing_modes.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_disassembler.cpp
  ${mc6809_SOURCE_DIR}/src/mc6809_instructions.cpp
)
target_include_directories(mc6809_core PUBLIC ${mc6809_SOURCE_DIR}/src)
target_compile_options(mc6809_core PRIVATE -O3)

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
  nanogui
)
