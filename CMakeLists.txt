# ============================================================================
# CMakeLists.txt — esp32-ddnsupdater
# ============================================================================
#
# Main build file for the project. CMake + Zephyr use this to determine
# what to compile and how.
#
# KEY CONCEPTS:
# ─────────────
# 1. find_package(Zephyr ...) — Loads the entire Zephyr build system.
#    Makes the "app" target available for adding our sources.
#
# 2. target_sources(app PRIVATE ...) — Adds source files to the firmware.
#    PRIVATE means they are only visible within this target.
#
# 3. target_include_directories(app PRIVATE ...) — Adds header directories
#    so that #include "wifi.h" works from any .c file.
#
# ============================================================================

cmake_minimum_required(VERSION 3.20.0)

# ── Load Zephyr ───────────────────────────────────────────────────────────
# This MUST come before project(). Zephyr needs to set up the toolchain
# and all its macros before CMake processes the rest of the file.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

# ── Project name ──────────────────────────────────────────────────────────
project(esp32_ddnsupdater)

# ── Project sources ───────────────────────────────────────────────────────
target_sources(app PRIVATE
    src/main.c          # Entry point, init
    src/http.c          # Generic HTTP client
    src/wifi.c          # WiFi connection management
    src/ddns.c          # DDNS update logic
)

# ── Project headers ───────────────────────────────────────────────────────
# Allows .c files to use #include "wifi.h" without relative paths.
target_include_directories(app PRIVATE inc)
