cmake_minimum_required(VERSION 3.16)
# The app's own version (esp_app_desc, shown at boot) is FW_VERSION from
# main/node.h, not "git describe", so CI and local builds of one release agree.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/main/node.h" _fw REGEX "^#define FW_VERSION")
string(REGEX MATCH "\"([^\"]+)\"" _ "${_fw}")
set(PROJECT_VER "${CMAKE_MATCH_1}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(c5node)
