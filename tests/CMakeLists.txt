# tests/ — behaviour, randomized invariants, and what must NOT compile.

function(i4_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE i4::link i4_warnings)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

i4_test(test_parse)
i4_test(test_wm)
i4_test(test_arrange)
i4_test(test_determinism)
i4_test(test_wire)
i4_test(test_replica)
i4_test(test_bindings)

add_executable(test_tiles test_tiles.cpp)
target_link_libraries(test_tiles PRIVATE i4_remote i4_warnings)
add_test(NAME test_tiles COMMAND test_tiles)

add_executable(test_damage test_damage.cpp)
target_link_libraries(test_damage PRIVATE i4_remote i4_warnings)
target_include_directories(test_damage PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_damage COMMAND test_damage)

add_executable(test_frames test_frames.cpp)
target_link_libraries(test_frames PRIVATE i4_lane i4_warnings)
add_test(NAME test_frames COMMAND test_frames)

add_executable(test_lane test_lane.cpp)
target_link_libraries(test_lane PRIVATE i4_lane i4_warnings)
add_test(NAME test_lane COMMAND test_lane)

add_executable(test_pace test_pace.cpp)
target_link_libraries(test_pace PRIVATE i4_session i4_warnings)
target_include_directories(test_pace PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_pace COMMAND test_pace)

add_executable(test_popup test_popup.cpp)
target_link_libraries(test_popup PRIVATE i4_session i4_warnings)
target_include_directories(test_popup PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_popup COMMAND test_popup)

add_executable(test_transport test_transport.cpp)
target_link_libraries(test_transport PRIVATE i4_transport i4_warnings)
target_include_directories(test_transport PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_transport COMMAND test_transport)
set_tests_properties(test_transport PROPERTIES TIMEOUT 30)

add_executable(test_session test_session.cpp)
target_link_libraries(test_session PRIVATE i4_session i4_warnings)
target_include_directories(test_session PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_session COMMAND test_session)

add_executable(test_manager test_manager.cpp)
target_link_libraries(test_manager PRIVATE i4_session i4_warnings)
target_include_directories(test_manager PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_manager COMMAND test_manager)

add_executable(test_brain test_brain.cpp)
target_link_libraries(test_brain PRIVATE i4_brain i4_warnings)
target_include_directories(test_brain PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_brain COMMAND test_brain)

add_executable(test_stack test_stack.cpp)
target_link_libraries(test_stack PRIVATE i4_brain i4_warnings)
target_include_directories(test_stack PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME test_stack COMMAND test_stack)

# Compile-fail: each file in fail/ must compile as written and must NOT
# compile with -DI4_FAIL. The positive control stops a typo or a missing
# include from passing as "it failed to compile, as intended".
file(GLOB fail_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/fail/*.cpp)
foreach(src IN LISTS fail_sources)
    get_filename_component(name ${src} NAME_WE)
    set(compile ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -I${PROJECT_SOURCE_DIR}/include ${src})
    add_test(NAME compiles_${name} COMMAND ${compile})
    add_test(NAME refuses_${name} COMMAND ${compile} -DI4_FAIL)
    set_tests_properties(refuses_${name} PROPERTIES WILL_FAIL TRUE)
endforeach()

add_test(NAME layering
         COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/cmake/layering.cmake)

# protocols/i4 is for any Wayland library: libwayland's own generated code
# for each file has to compile (wayland-scanner --strict does not check).
find_program(I4_WAYLAND_SCANNER wayland-scanner)
find_program(I4_CC NAMES cc gcc clang)
if(I4_WAYLAND_SCANNER AND I4_CC)
    add_test(NAME protocols_libwayland
             COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/libwayland
                     -DCC=${I4_CC} -P ${PROJECT_SOURCE_DIR}/cmake/libwayland.cmake)
endif()

if(TARGET i4-preview)
    add_test(NAME preview_headless COMMAND i4-preview --headless)

    add_executable(test_head test_head.cpp ${PROJECT_SOURCE_DIR}/src/head/head.cpp)
    target_link_libraries(test_head PRIVATE i4_head i4_brain i4_transport i4_warnings)
    target_include_directories(test_head PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME test_head COMMAND test_head)

    add_executable(test_desktop test_desktop.cpp ${PROJECT_SOURCE_DIR}/src/head/head.cpp
                   ${PROJECT_SOURCE_DIR}/src/head/desktop.cpp ${PROJECT_SOURCE_DIR}/src/head/shell.cpp)
    target_link_libraries(test_desktop PRIVATE i4_head i4_brain i4_transport i4_warnings)
    target_include_directories(test_desktop PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME test_desktop COMMAND test_desktop)

    add_executable(test_launcher test_launcher.cpp ${PROJECT_SOURCE_DIR}/src/head/head.cpp)
    target_link_libraries(test_launcher PRIVATE i4_head i4_brain i4_session i4_transport i4_warnings)
    target_include_directories(test_launcher PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME test_launcher COMMAND test_launcher)
endif()

if(TARGET i4-conform)
    # A real i4d, an app, a head with no screen, four links. It fails on a
    # frame whose `input` is wrong or a key nobody answers; the latency
    # budget itself is printed, and enforced with --check.
    add_test(NAME conform_latency COMMAND i4-conform --latency --keys 40 --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_latency PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME conform_latency_peers COMMAND i4-conform --latency --peers --keys 40 --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_latency_peers PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    # The same i4d, spoken to as a control peer: i4_control_v1 as its XML says.
    add_test(NAME conform_control COMMAND i4-conform --control --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_control PROPERTIES TIMEOUT 60)
    # And as an input peer, beside an application: i4_input_v1 as its XML says.
    add_test(NAME conform_input COMMAND i4-conform --input --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_input PROPERTIES TIMEOUT 60)
    # And as a presenter taking raw frames: i4_presenter_v1 as its XML says.
    add_test(NAME conform_presenter COMMAND i4-conform --presenter --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_presenter PROPERTIES TIMEOUT 60)
    # And as a window manager, a second one, and somebody typing: i4_manager_v1.
    add_test(NAME conform_manager COMMAND i4-conform --manager --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_manager PROPERTIES TIMEOUT 60)
    # And managed by i4-wm, killed and started again.
    add_test(NAME conform_wm COMMAND i4-conform --wm --i4d $<TARGET_FILE:i4d>)
    set_tests_properties(conform_wm PROPERTIES TIMEOUT 60)
    # All but control again over the sealed network link, where descriptors cannot travel.
    foreach(role input presenter manager wm)
        add_test(NAME conform_${role}_across COMMAND i4-conform --${role} --across --i4d $<TARGET_FILE:i4d>)
        set_tests_properties(conform_${role}_across PROPERTIES TIMEOUT 60)
    endforeach()
    # And with a third of the datagrams lost, both ways.
    foreach(role input manager wm)
        add_test(NAME conform_${role}_lossy COMMAND i4-conform --${role} --across --i4d $<TARGET_FILE:i4d>)
        set_tests_properties(conform_${role}_lossy PROPERTIES TIMEOUT 60 ENVIRONMENT I4_UDP_DROP=0.33)
    endforeach()
endif()

# i4-head itself, on a compositor nobody sees.
find_program(I4_SWAY sway)
find_program(I4_WTYPE wtype)
if(TARGET i4-head AND TARGET i4-wm AND I4_SWAY AND I4_WTYPE)
    add_test(NAME headless_head
             COMMAND sh -c "exec ${PROJECT_SOURCE_DIR}/tools/headless.sh -d $<TARGET_FILE_DIR:i4-head> -s 40 <${CMAKE_CURRENT_SOURCE_DIR}/headless/head.sh")
    set_tests_properties(headless_head PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    # i4-head --desktop, by mouse, here and over the network link.
    foreach(where here across)
        add_test(NAME headless_desktop_${where}
                 COMMAND sh -c "exec ${PROJECT_SOURCE_DIR}/tools/headless.sh $<$<STREQUAL:${where},across>:-n> -d $<TARGET_FILE_DIR:i4-head> -s 40 -- --desktop <${CMAKE_CURRENT_SOURCE_DIR}/headless/desktop.sh")
        set_tests_properties(headless_desktop_${where} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
    # The same head over the network link, and that losing a fifth of its datagrams.
    foreach(drop 0 0.2)
        add_test(NAME headless_head_across_${drop}
                 COMMAND sh -c "exec ${PROJECT_SOURCE_DIR}/tools/headless.sh -n -d $<TARGET_FILE_DIR:i4-head> -s 40 <${CMAKE_CURRENT_SOURCE_DIR}/headless/head.sh")
        set_tests_properties(headless_head_across_${drop} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE ENVIRONMENT I4_UDP_DROP=${drop})
    endforeach()
endif()

add_subdirectory(wl)
