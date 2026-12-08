# Cross-compile to x86_64-w64-mingw32 (UCRT) using system clang + lld and
# headers/import-libs from a quasi-msys2 UCRT64 root.
#
# Usage:
#   cmake -S . -B build-wine -DCMAKE_TOOLCHAIN_FILE=cmake/clang-ucrt64.cmake
#   cmake --build build-wine
#
# Override paths via -DUCRT64_ROOT=... -DMINGW_SYSROOT=... -DGCC_LIB_DIR=... if
# they live elsewhere on your machine.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT DEFINED UCRT64_ROOT)
    set(UCRT64_ROOT "$ENV{HOME}/git/quasi-msys2/root/ucrt64")
endif()
if(NOT DEFINED MINGW_SYSROOT)
    set(MINGW_SYSROOT /usr/x86_64-w64-mingw32)
endif()
if(NOT DEFINED GCC_LIB_DIR)
    file(GLOB _gcc_dirs LIST_DIRECTORIES true /usr/lib/gcc/x86_64-w64-mingw32/*)
    list(GET _gcc_dirs 0 GCC_LIB_DIR)
endif()

set(CMAKE_C_COMPILER clang)
set(CMAKE_C_COMPILER_TARGET x86_64-w64-mingw32)

set(_xflags "--target=x86_64-w64-mingw32 --sysroot=${MINGW_SYSROOT} -isystem ${MINGW_SYSROOT}/include -isystem ${UCRT64_ROOT}/include")
set(_lflags "-L${UCRT64_ROOT}/lib -L${MINGW_SYSROOT}/lib -L${GCC_LIB_DIR} -fuse-ld=lld")
set(CMAKE_C_FLAGS_INIT "${_xflags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_xflags} ${_lflags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_xflags} ${_lflags}")

set(CMAKE_AR llvm-ar CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB llvm-ranlib CACHE FILEPATH "" FORCE)

set(CMAKE_FIND_ROOT_PATH ${UCRT64_ROOT} ${MINGW_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

set(LIBUV_INCLUDE_DIR "${UCRT64_ROOT}/include" CACHE PATH "")
set(LIBUV_LIBRARY "${UCRT64_ROOT}/lib/libuv.dll.a" CACHE FILEPATH "")
set(LUA_INCLUDE_DIR "${UCRT64_ROOT}/include" CACHE PATH "")
set(LUA_LIBRARY "${UCRT64_ROOT}/lib/liblua.dll.a" CACHE FILEPATH "")
