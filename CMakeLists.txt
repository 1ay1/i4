cmake_minimum_required(VERSION 3.29)
project(i4 VERSION 0.1.0 LANGUAGES CXX)

# i4 — an i3-style Wayland compositor, split into a session server (i4d) and
# a presenter (i4-head). See docs/ARCHITECTURE.md.
#
# Layers, bottom to top (enforced by cmake/layering.cmake):
#
#   base     vocabulary: ids, typed coordinate spaces, match, contracts
#   wm       the i3 brain: tree, commands, arrangement. Pure, portable.
#   link     server <-> head protocol                       (milestone 3)
#   manager  i3 as a window manager peer: i4_manager_v1
#   server   i4d: Wayland protocol + policy, on jaal        (milestone 2)
#   head     i4-head: output, input, rendering, on mayag    (milestone 2)
#   app      the binaries
#
# base, wm and link are PORTABLE: they build for every head platform, so they
# may not include an OS header. The lint checks that too.

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Headers, not C++ modules: GCC, Clang, MSVC and Emscripten all have to
# build the portable layers, and module support still differs across them.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(I4_BUILD_TESTS "Build the test suite" ${PROJECT_IS_TOP_LEVEL})
option(I4_WERROR      "Treat warnings as errors"  OFF)

# Warnings every i4 target compiles with. -Werror=switch is load-bearing: an
# enum that gains a case must break every switch that forgot it.
add_library(i4_warnings INTERFACE)
target_compile_options(i4_warnings INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wold-style-cast
    -Werror=switch -Werror=return-type
    $<$<BOOL:${I4_WERROR}>:-Werror>)

# -- base ---------------------------------------------------------------------
add_library(i4_base INTERFACE)
target_include_directories(i4_base INTERFACE ${PROJECT_SOURCE_DIR}/include)
add_library(i4::base ALIAS i4_base)

# -- wm -----------------------------------------------------------------------
add_library(i4_wm STATIC
    src/wm/tree.cpp
    src/wm/apply.cpp
    src/wm/arrange.cpp
    src/wm/bindings.cpp
    src/wm/parse.cpp
    src/wm/shape.cpp)
target_link_libraries(i4_wm PUBLIC i4::base PRIVATE i4_warnings)
add_library(i4::wm ALIAS i4_wm)

# -- link ---------------------------------------------------------------------
# The codec is header-only (it is all templates); the replica is not.
add_library(i4_link STATIC src/link/predict.cpp)
target_link_libraries(i4_link PUBLIC i4::wm PRIVATE i4_warnings)
add_library(i4::link ALIAS i4_link)

# -- manager: i3 as a peer. The brain is pure, so a head on any platform can
# hold it; the wire half (i4_manager) is with the session's tools below.
add_library(i4_brain STATIC src/manager/brain.cpp src/manager/manager.cpp src/manager/stack.cpp)
target_link_libraries(i4_brain PUBLIC i4::link PRIVATE i4_warnings)

# -- third party ------------------------------------------------------------------
# mayag brings jaal (the runtime). SYSTEM: i4's warning flags are for i4's
# code, not for a dependency's headers.
set(MAYAG_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MAYAG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/mayag EXCLUDE_FROM_ALL SYSTEM)

# The session (i4d) is a Wayland compositor: Linux only. On macOS / Windows /
# BSD only what a head needs builds: the portable layers, the transport, the
# remote decoders, and i4-head itself.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(I4_SESSION_DEFAULT ON)
else()
    set(I4_SESSION_DEFAULT OFF)
endif()
option(I4_WITH_SESSION "Build i4d (Linux)" ${I4_SESSION_DEFAULT})

find_package(PkgConfig REQUIRED)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
# Every link across a network is encrypted and authenticated (transport).
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
# Video for heads across a network: FFmpeg decodes on every head platform.
pkg_check_modules(AV REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)
if(I4_WITH_SESSION)
    pkg_check_modules(XKB REQUIRED IMPORTED_TARGET xkbcommon)
    # The session encodes on its GPU (EGL + GLES read client buffers).
    pkg_check_modules(GPU REQUIRED IMPORTED_TARGET egl glesv2)
    # -- wl: Wayland, both halves, no libwayland (from loom) ---------------------
    include(cmake/wl.cmake)
endif()

# -- transport ------------------------------------------------------------------
# Moving link messages between processes: a local SOCK_SEQPACKET channel with
# fds riding alongside, or TCP (tcp:HOST:PORT) to a head on another machine.
add_library(i4_transport STATIC src/transport/channel.cpp src/transport/datagram.cpp)
target_link_libraries(i4_transport PUBLIC i4::link jaal::jaal PRIVATE PkgConfig::SODIUM i4_warnings)

# -- remote: frames as bytes, for a head across a network (portable) ---------------
# What datagrams need is by itself: it needs no codec.
add_library(i4_lane STATIC src/remote/frames.cpp src/remote/lane.cpp)
target_include_directories(i4_lane PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(i4_lane PUBLIC i4::link PRIVATE i4_warnings)

add_library(i4_remote STATIC src/remote/tiles.cpp src/remote/video.cpp)
target_include_directories(i4_remote PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(i4_remote PUBLIC i4::link i4_lane PRIVATE PkgConfig::ZSTD PkgConfig::AV i4_warnings)

# -- server: i4d ------------------------------------------------------------------
# session*.cpp is the program (pure, tested headless); host*.cpp the shell.
add_library(i4_session STATIC src/server/session.cpp src/server/session_input.cpp src/server/session_manager.cpp
            src/server/desk.cpp src/server/builtin.cpp src/server/apps.cpp src/server/pace.cpp src/server/popup.cpp)
target_link_libraries(i4_session PUBLIC i4::link jaal::jaal PRIVATE i4_warnings)

if(I4_WITH_SESSION)
    # A Wayland connection's lanes over the network: TCP, and UDP beside it.
    add_library(i4_carrier STATIC src/transport/carrier.cpp)
    target_link_libraries(i4_carrier PUBLIC i4_transport i4_lane i4::wl_client PRIVATE i4_warnings)

    add_library(i4_server STATIC src/server/host.cpp src/server/host_protocol.cpp src/server/host_control.cpp
                src/server/host_input.cpp src/server/host_presenter.cpp src/server/host_manager.cpp
                src/server/keyboard.cpp src/server/syncobj.cpp src/server/encoder_load.cpp
                src/server/surroundings.cpp)
    target_link_libraries(i4_server PUBLIC i4_session i4_transport i4_carrier i4_remote i4::wl_server PkgConfig::XKB
                          PRIVATE i4_warnings ${CMAKE_DL_LIBS})

    # The GPU encoder, and the hundred libraries under it: opened by i4d only
    # when a head or a peer can come over a network (encoder.hpp).
    add_library(i4-encoder MODULE src/server/encoder.cpp)
    set_target_properties(i4-encoder PROPERTIES PREFIX "")
    target_link_libraries(i4-encoder PRIVATE i4::link i4_warnings PkgConfig::AV PkgConfig::GPU ${CMAKE_DL_LIBS})

    add_executable(i4d src/app/i4d.cpp)
    target_link_libraries(i4d PRIVATE i4_server i4_warnings)
    # i4_remote's video decoder is a head's: what only it needs is not i4d's.
    target_link_options(i4d PRIVATE LINKER:--as-needed)
    add_dependencies(i4d i4-encoder)

    # i4-conform: a real i4d, a simulated link, a head with no screen.
    add_executable(i4-conform src/app/conform.cpp src/app/conform_echo.cpp src/app/conform_net.cpp
                   src/app/conform_head.cpp src/app/conform_control.cpp src/app/conform_peer.cpp src/app/conform_input.cpp
                   src/app/conform_presenter.cpp src/app/conform_gpu.cpp src/app/conform_manager.cpp src/app/conform_wm.cpp
                   src/app/conform_race.cpp)
    target_link_libraries(i4-conform PRIVATE i4_carrier i4_remote i4::wl_client i4_warnings PkgConfig::GPU)
    add_dependencies(i4-conform i4d i4-watch)

    # i4-watch talks to a session on this machine (its link socket, and its
    # peers' socket as a Wayland client): it builds where a session does.
    add_executable(i4-watch src/app/watch.cpp)
    target_link_libraries(i4-watch PRIVATE i4_transport i4::wl_client i4_warnings)

    # -- manager: i3 as a peer, alone (i4-wm) or inside a head --------------------
    add_library(i4_manager STATIC src/manager/wire.cpp)
    target_link_libraries(i4_manager PUBLIC i4_brain i4::wl_client PRIVATE i4_warnings)

    add_executable(i4-wm src/app/wm.cpp)
    target_link_libraries(i4-wm PRIVATE i4_manager i4_carrier i4_warnings)
    add_dependencies(i4-conform i4-wm)
endif()

# -- head + preview ---------------------------------------------------------------
option(I4_WITH_HEAD "Build the mayag head and i4-preview" ON)
if(I4_WITH_HEAD)
    add_library(i4_head STATIC src/head/scene.cpp src/head/pixels.cpp src/head/launcher.cpp)
    target_link_libraries(i4_head PUBLIC i4::link mayag::mayag PRIVATE i4_warnings)

    add_executable(i4-preview src/app/preview.cpp)
    target_link_libraries(i4-preview PRIVATE i4_head i4_warnings)

    add_executable(i4-head src/app/head.cpp src/head/head.cpp src/head/desktop.cpp src/head/shell.cpp)
    target_link_libraries(i4-head PRIVATE i4_head i4_brain i4_transport i4_remote i4_warnings)
    # Over the four roles.
    if(TARGET i4_manager)
        target_sources(i4-head PRIVATE src/head/peer.cpp)
        target_compile_definitions(i4-head PRIVATE I4_HEAD_PEERS)
        target_link_libraries(i4-head PRIVATE i4_manager i4_carrier)
    endif()
    if(APPLE)
        target_link_libraries(i4-head PRIVATE "-framework CoreGraphics" "-framework CoreFoundation")
    endif()
endif()

if(I4_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
