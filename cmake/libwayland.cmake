# cmake/libwayland.cmake — can a stock Wayland library use protocols/i4?
#
# wayland-scanner --strict accepts XML whose generated C does not compile
# (an event argument named `data` collides with the listener's own `void
# *data`; a request argument named `client` or `resource` with the server's).
# So: generate the client header, the server header and the code for every
# file, and compile them.
#
#   cmake -DROOT=<source dir> -DOUT=<scratch dir> -DCC=<C compiler> -P cmake/libwayland.cmake

find_program(SCANNER wayland-scanner REQUIRED)
find_program(PKG_CONFIG pkg-config REQUIRED)
execute_process(COMMAND ${PKG_CONFIG} --cflags wayland-client wayland-server OUTPUT_VARIABLE cflags
                OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE failed)
if(failed)
    message(FATAL_ERROR "pkg-config finds no wayland-client and wayland-server")
endif()
separate_arguments(includes UNIX_COMMAND "${cflags}")

file(GLOB protocols ${ROOT}/protocols/i4/*.xml)
file(MAKE_DIRECTORY ${OUT})
foreach(xml IN LISTS protocols)
    get_filename_component(stem ${xml} NAME_WE)
    foreach(kind client-header server-header private-code)
        execute_process(COMMAND ${SCANNER} --strict ${kind} ${xml} ${OUT}/${stem}-${kind}.h RESULT_VARIABLE failed)
        if(failed)
            message(FATAL_ERROR "wayland-scanner ${kind} refuses ${xml}")
        endif()
    endforeach()
    file(WRITE ${OUT}/${stem}.c
         "#include <wayland-client.h>\n#include <wayland-server.h>\n#include \"${stem}-client-header.h\"\n"
         "#include \"${stem}-server-header.h\"\n#include \"${stem}-private-code.h\"\n")
    execute_process(COMMAND ${CC} -Wall -Wextra -Werror -fsyntax-only ${includes} ${OUT}/${stem}.c
                    RESULT_VARIABLE failed)
    if(failed)
        message(FATAL_ERROR "libwayland's generated code for ${xml} does not compile")
    endif()
endforeach()
