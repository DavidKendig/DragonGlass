cmake_minimum_required(VERSION 3.20)
project(ryu-picker VERSION 1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET wayland-client xkbcommon pixman-1 freetype2 libpng)
pkg_get_variable(WAYLAND_PROTOCOLS wayland-protocols pkgdatadir)
pkg_get_variable(WAYLAND_SCANNER wayland-scanner wayland_scanner)

set(PROTO_DIR ${CMAKE_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${PROTO_DIR})
set(PROTO_SRCS)
foreach(spec
    "stable/xdg-shell/xdg-shell.xml|xdg-shell"
    "unstable/xdg-decoration/xdg-decoration-unstable-v1.xml|xdg-decoration-unstable-v1"
    "staging/cursor-shape/cursor-shape-v1.xml|cursor-shape-v1"
    "stable/tablet/tablet-v2.xml|tablet-v2")
  string(REPLACE "|" ";" parts ${spec})
  list(GET parts 0 xml)
  list(GET parts 1 name)
  add_custom_command(
    OUTPUT ${PROTO_DIR}/${name}-client-protocol.h ${PROTO_DIR}/${name}-protocol.c
    COMMAND ${WAYLAND_SCANNER} client-header ${WAYLAND_PROTOCOLS}/${xml} ${PROTO_DIR}/${name}-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${WAYLAND_PROTOCOLS}/${xml} ${PROTO_DIR}/${name}-protocol.c
    DEPENDS ${WAYLAND_PROTOCOLS}/${xml})
  list(APPEND PROTO_SRCS ${PROTO_DIR}/${name}-client-protocol.h ${PROTO_DIR}/${name}-protocol.c)
endforeach()

# Shares the renderer and text engine with the RyūGlass compositor.
set(GLASS ${CMAKE_CURRENT_SOURCE_DIR}/../ryuglass/src)
add_executable(ryu-picker src/picker.cpp ${GLASS}/render.cpp ${GLASS}/text.cpp ${GLASS}/util.cpp ${PROTO_SRCS})
target_include_directories(ryu-picker PRIVATE ${PROTO_DIR} ${GLASS})
target_compile_definitions(ryu-picker PRIVATE _GNU_SOURCE)
target_compile_options(ryu-picker PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-O2 -march=x86-64-v2 -mtune=generic -Wall -Wno-unused-parameter -Wno-missing-field-initializers>)
target_link_libraries(ryu-picker PRIVATE PkgConfig::DEPS m)
target_link_options(ryu-picker PRIVATE -Wl,-O1,--as-needed -s)
install(TARGETS ryu-picker DESTINATION bin)
