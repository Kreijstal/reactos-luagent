cmake_minimum_required(VERSION 3.16)
project(reactos_luagent C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUAGENT_BUILD_TESTS "Build host-side test utilities" ON)
find_package(Python3 COMPONENTS Interpreter)

find_path(LIBUV_INCLUDE_DIR uv.h)
find_library(LIBUV_LIBRARY NAMES uv libuv)
find_path(LUA_INCLUDE_DIR lua.h
    PATH_SUFFIXES lua5.4 lua54 lua5.3 lua53 lua)
find_library(LUA_LIBRARY NAMES lua54 lua5.4 lua53 lua5.3 lua)
find_package(Threads REQUIRED)

if (NOT LIBUV_INCLUDE_DIR OR NOT LIBUV_LIBRARY)
    message(FATAL_ERROR "libuv not found")
endif ()

if (NOT LUA_INCLUDE_DIR OR NOT LUA_LIBRARY)
    message(FATAL_ERROR "Lua not found")
endif ()

add_executable(luagent
    src/main.c
    src/server.c
    src/session.c
    src/diag.c
    src/frame.c
    src/protocol.c
    src/transfer.c
    src/proc.c
    src/portfwd.c
    src/lua_engine.c
    src/bindings.c
    src/util.c
)

target_include_directories(luagent PRIVATE
    ${LIBUV_INCLUDE_DIR}
    ${LUA_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(luagent PRIVATE
    ${LIBUV_LIBRARY}
    ${LUA_LIBRARY}
    Threads::Threads
)

target_compile_definitions(luagent PRIVATE _XOPEN_SOURCE=700)

if (WIN32)
    target_link_libraries(luagent PRIVATE ws2_32 iphlpapi userenv dbghelp psapi)
    # Link as PE Subsystem 2 (WINDOWS_GUI) so the loader never allocates a
    # console window.  On the ReactOS test machine the agent is started from an
    # HKLM\...\Run value at logon, and a console-subsystem image put a terminal
    # on the screen -- which is one of only two channels we can observe the
    # machine through.  main() and argv are unaffected: mingw-w64 only pulls
    # its WinMain-forwarding crt0_w.o when the program does not define main(),
    # so argv[1] (the listen port) still arrives normally.
    #
    # A GUI-subsystem process has no stdout/stderr, so diag.c falls back to a
    # log file next to the exe when LUAGENT_LOG_FILE is unset -- see diag_init.
    set_target_properties(luagent PROPERTIES WIN32_EXECUTABLE ON)
endif ()

# main() makes the executable's directory current and loads lua/bootstrap.lua
# from there, so the build tree needs the scripts beside the binary too.
add_custom_command(TARGET luagent POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/lua $<TARGET_FILE_DIR:luagent>/lua
)

if (LUAGENT_BUILD_TESTS)
    enable_testing()
    add_executable(host_client tests/host_client/client.c)
    target_include_directories(host_client PRIVATE
        ${LIBUV_INCLUDE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(host_client PRIVATE ${LIBUV_LIBRARY})
    target_link_libraries(host_client PRIVATE Threads::Threads)
    target_compile_definitions(host_client PRIVATE _XOPEN_SOURCE=700)
    if (WIN32)
        target_link_libraries(host_client PRIVATE ws2_32)
    endif ()

    # Child process for the spawn tests, built for the agent's target.
    add_executable(luagent_test_child tests/child/child.c)

    # When cross-compiling, the tests launch the agent through the emulator
    # (wine); the Python harness prepends LUAGENT_SERVER_PREFIX to its argv.
    set(_luagent_test_env)
    if (CMAKE_CROSSCOMPILING AND CMAKE_CROSSCOMPILING_EMULATOR)
        list(JOIN CMAKE_CROSSCOMPILING_EMULATOR " " _luagent_prefix)
        list(APPEND _luagent_test_env "LUAGENT_SERVER_PREFIX=${_luagent_prefix}")
        if (LUAGENT_RUNTIME_DLL_DIR)
            list(APPEND _luagent_test_env "WINEPATH=${LUAGENT_RUNTIME_DLL_DIR}")
        endif ()
        list(APPEND _luagent_test_env "WINEDEBUG=-all")
    endif ()

    if (Python3_Interpreter_FOUND)
        add_test(NAME luagent_integration
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_integration.py
                $<TARGET_FILE:luagent>
                $<TARGET_FILE:luagent_test_child>
        )
        set_tests_properties(luagent_integration PROPERTIES
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            ENVIRONMENT "${_luagent_test_env}"
        )
        # client_daemon.py talks to its CLI over a Unix socket: that is a
        # property of the host running the test, not of the target.
        if (CMAKE_HOST_UNIX)
            add_test(NAME luagent_client_daemon
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_client_daemon.py
                    $<TARGET_FILE:luagent>
                    ${CMAKE_CURRENT_SOURCE_DIR}/tools/client_daemon.py
            )
            set_tests_properties(luagent_client_daemon PROPERTIES
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                ENVIRONMENT "${_luagent_test_env}"
            )
        endif ()
    endif ()
endif ()
