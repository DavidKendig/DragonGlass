cmake_minimum_required(VERSION 3.20)
project(ryuglass VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  wlroots-0.19 wayland-server xkbcommon pixman-1 freetype2 libpng libjpeg xcb xcb-icccm libdrm)
pkg_get_variable(WAYLAND_PROTOCOLS wayland-protocols pkgdatadir)
pkg_get_variable(WAYLAND_SCANNER wayland-scanner wayland_scanner)

# Server-side protocol headers that wlroots' public headers include.
set(PROTO_DIR ${CMAKE_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${PROTO_DIR})
set(PROTO_HEADERS)
foreach(spec
    "stable/xdg-shell/xdg-shell.xml|xdg-shell"
    "staging/cursor-shape/cursor-shape-v1.xml|cursor-shape-v1"
    "stable/tablet/tablet-v2.xml|tablet-v2")
  string(REPLACE "|" ";" parts ${spec})
  list(GET parts 0 xml)
  list(GET parts 1 name)
  add_custom_command(
    OUTPUT ${PROTO_DIR}/${name}-protocol.h
    COMMAND ${WAYLAND_SCANNER} server-header ${WAYLAND_PROTOCOLS}/${xml} ${PROTO_DIR}/${name}-protocol.h
    DEPENDS ${WAYLAND_PROTOCOLS}/${xml})
  list(APPEND PROTO_HEADERS ${PROTO_DIR}/${name}-protocol.h)
endforeach()

add_executable(ryuglass
  src/main.cpp src/server.cpp src/output.cpp src/view.cpp src/shell.cpp
  src/render.cpp src/text.cpp src/apps.cpp src/util.cpp src/lock.cpp src/wallpaper.cpp src/desktop.cpp ${PROTO_HEADERS})
target_include_directories(ryuglass PRIVATE ${PROTO_DIR})
target_compile_definitions(ryuglass PRIVATE WLR_USE_UNSTABLE _GNU_SOURCE)
# x86-64-v2 (SSE4.2) runs on every VirtualBox host CPU; -O3 lets GCC vectorise the blur loops.
target_compile_options(ryuglass PRIVATE -O3 -march=x86-64-v2 -mtune=generic -fno-plt
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_link_libraries(ryuglass PRIVATE PkgConfig::DEPS m)
target_link_options(ryuglass PRIVATE -Wl,-O1,--as-needed,-z,relro,-z,now -s)
install(TARGETS ryuglass DESTINATION bin)
