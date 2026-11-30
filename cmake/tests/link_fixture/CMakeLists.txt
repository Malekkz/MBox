# A project with no compiled code, used to test ScadaLinkCheck.cmake.
# FIXTURE_LINK is what `middle` links besides `base`.
cmake_minimum_required(VERSION 3.21)
project(link_fixture LANGUAGES NONE)

list(APPEND CMAKE_MODULE_PATH "${SCADA_CMAKE_DIR}")
include(ScadaLinkCheck)

add_library(forbidden INTERFACE)
add_library(fixture::forbidden ALIAS forbidden)
add_library(base INTERFACE)
add_library(middle INTERFACE)
target_link_libraries(middle INTERFACE base ${FIXTURE_LINK})
add_library(top INTERFACE)
target_link_libraries(top INTERFACE middle)

scada_forbid_link(TARGET top FORBIDDEN fixture::forbidden)
